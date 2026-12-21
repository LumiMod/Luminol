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
MODE_CPU3_DIAG = 14  # Read-only CPU3 /proc/stat + /proc/interrupts + SDIO0 regs + dmesg
MODE_CPU3_UDP_RX = 15  # Pure UDP PC -> CPU3 Linux sink
MODE_CPU3_UDP_TX = 16  # Pure UDP CPU3 Linux -> PC blast
MODE_CPU3_BUDP_RX = 17  # Reliable Bulk-UDP + Sparse Bitmap SACK PC -> CPU3
MODE_CPU3_BUDP_TX = 18  # Reliable Bulk-UDP + Sparse Bitmap SACK CPU3 -> PC
S5_BUDP_PAY_SZ = 1464
S5_BENCH_UDP_PKT_SZ = S5_BUDP_PAY_SZ + 8
S5_BUDP_SACK_MAGIC = 0x4B434153  # "SACK"
S5_BUDP_WIN = 256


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


def connect_cam(host: str, port: int, timeout: float, tos: int = 0) -> socket.socket:
    sock = socket.create_connection((host, port), timeout=timeout)
    sock.settimeout(timeout)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 262144)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 262144)
        if tos > 0:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, tos)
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


def run_udp_upload(
    host: str,
    port: int,
    total_bytes: int,
    timeout: float,
    udp_port: int = 2225,
    rate_mbps: float = 0.0,
    tos: int = 0,
) -> float:
    pkt_sz = 1472
    total_pkts = (total_bytes + pkt_sz - 1) // pkt_sz
    payload = bytearray(b"L" * pkt_sz)
    with connect_cam(host, port, timeout) as ctrl:
        ctrl.sendall(struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_CPU3_UDP_RX, 0, udp_port, total_bytes))
        ack = recv_exact(ctrl, 8)
        if len(ack) != 8:
            raise OSError("camera UDP_RX setup failed")
        magic, bound_port = struct.unpack("<II", ack)
        if magic != S5_BENCH_RSP_MAGIC:
            raise OSError(f"unexpected UDP_RX magic 0x{magic:08x}")
        us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            us.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
            if tos > 0:
                try:
                    us.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, tos)
                except OSError:
                    pass
            t0 = time.perf_counter()
            sent_bytes = 0
            target_bps = rate_mbps * 1_000_000.0 / 8.0 if rate_mbps > 0 else 0.0
            for seq in range(total_pkts):
                struct.pack_into("<I", payload, 0, seq)
                sz = min(pkt_sz, total_bytes - sent_bytes)
                us.sendto(memoryview(payload)[:sz], (host, bound_port))
                sent_bytes += sz
                if target_bps > 0 and (seq & 15) == 15:
                    want_t = sent_bytes / target_bps
                    dt_now = time.perf_counter() - t0
                    if want_t > dt_now + 0.001:
                        time.sleep(want_t - dt_now)
            tx_dt = max(time.perf_counter() - t0, 1e-6)
            time.sleep(0.05)  # brief tail drain before TCP END
        finally:
            us.close()
        ctrl.sendall(b"END!")
        rsp = recv_exact(ctrl, 16)
    if len(rsp) == 16:
        magic, cam_bytes, cam_ms, cam_pkts = struct.unpack("<IIII", rsp)
        if magic == S5_BENCH_RSP_MAGIC:
            cam_s = max(cam_ms / 1000.0, 1e-3)
            rx_mibs = cam_bytes / (1024.0 * 1024.0) / cam_s
            rx_mbps = (cam_bytes * 8.0) / (cam_s * 1_000_000.0)
            tx_mibs = sent_bytes / (1024.0 * 1024.0) / tx_dt
            loss = max(0.0, (total_pkts - cam_pkts) * 100.0 / max(total_pkts, 1))
            print(
                f"[UDP UP]    PC sent {tx_mibs:6.2f} MiB/s ({total_pkts:,} pkts) -> "
                f"Camera RX {rx_mibs:6.2f} MiB/s ({rx_mbps:5.1f} Mbps, {cam_pkts:,} pkts, loss={loss:.1f}%)"
            )
            return rx_mibs
    raise OSError("missing UDP_RX summary from camera")


def run_udp_download(host: str, port: int, total_bytes: int, timeout: float) -> float:
    us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        us.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
        us.bind(("0.0.0.0", 0))
        local_port = us.getsockname()[1]
        us.settimeout(0.02)
        with connect_cam(host, port, timeout) as ctrl:
            ctrl.sendall(struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_CPU3_UDP_TX, 0, local_port, total_bytes))
            ctrl.setblocking(False)
            rx_bytes = 0
            rx_pkts = 0
            t0 = None
            t_last = None
            ctrl_buf = bytearray()
            t_start = time.perf_counter()
            done_time = None
            while True:
                # Drain UDP packets
                try:
                    for _ in range(128):
                        data, _ = us.recvfrom(2048)
                        now = time.perf_counter()
                        if t0 is None:
                            t0 = now
                        t_last = now
                        rx_bytes += len(data)
                        rx_pkts += 1
                except (TimeoutError, BlockingIOError, OSError):
                    pass
                # Check TCP control response
                if len(ctrl_buf) < 16:
                    try:
                        chunk = ctrl.recv(16 - len(ctrl_buf))
                        if chunk:
                            ctrl_buf.extend(chunk)
                            if len(ctrl_buf) >= 16 and done_time is None:
                                done_time = time.perf_counter()
                        elif chunk == b"" and done_time is None:
                            done_time = time.perf_counter()
                    except BlockingIOError:
                        pass
                if done_time is not None and (time.perf_counter() - done_time) > 0.12:
                    break
                if (time.perf_counter() - t_start) > timeout:
                    break
        if len(ctrl_buf) == 16:
            magic, cam_bytes, cam_ms, cam_pkts = struct.unpack("<IIII", bytes(ctrl_buf))
            if magic == S5_BENCH_RSP_MAGIC:
                cam_s = max(cam_ms / 1000.0, 1e-3)
                tx_mibs = cam_bytes / (1024.0 * 1024.0) / cam_s
                rx_dt = max((t_last - t0) if (t0 is not None and t_last is not None and t_last > t0) else cam_s, 1e-3)
                rx_mibs = rx_bytes / (1024.0 * 1024.0) / rx_dt
                rx_mbps = (rx_bytes * 8.0) / (rx_dt * 1_000_000.0)
                loss = max(0.0, (cam_pkts - rx_pkts) * 100.0 / max(cam_pkts, 1))
                print(
                    f"[UDP DOWN]  Camera TX {tx_mibs:6.2f} MiB/s ({cam_pkts:,} pkts) -> "
                    f"PC RX {rx_mibs:6.2f} MiB/s ({rx_mbps:5.1f} Mbps, {rx_pkts:,} pkts, loss={loss:.1f}%)"
                )
                return rx_mibs
        raise OSError("missing UDP_TX summary from camera")
    finally:
        us.close()


def run_budp_upload(
    host: str,
    port: int,
    total_bytes: int,
    timeout: float,
    udp_port: int = 2225,
    tos: int = 0,
) -> float:
    """Reliable Bulk-UDP + Sparse Bitmap SACK PC -> Camera (100% lossless)."""
    total_pkts = (total_bytes + S5_BUDP_PAY_SZ - 1) // S5_BUDP_PAY_SZ
    pkt_buf = bytearray(b"B" * (8 + S5_BUDP_PAY_SZ))
    with connect_cam(host, port, timeout) as ctrl:
        ctrl.sendall(struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_CPU3_BUDP_RX, 0, udp_port, total_bytes))
        ack = recv_exact(ctrl, 8)
        if len(ack) != 8:
            raise OSError("camera BUDP_RX setup failed")
        magic, bound_port = struct.unpack("<II", ack)
        if magic != S5_BENCH_RSP_MAGIC:
            raise OSError(f"unexpected BUDP_RX magic 0x{magic:08x}")
        us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            us.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
            us.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 512 * 1024)
            if tos > 0:
                try:
                    us.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, tos)
                except OSError:
                    pass
            us.setblocking(False)
            base = 0
            nxt = 0
            mask = [0] * 8
            tx_t = [0.0] * S5_BUDP_WIN
            rtx_cnt = 0
            t0 = time.perf_counter()
            last_sack = t0
            pace_mbps = 72.0  # Adaptive token-bucket pacing: ramps 72 -> 120 Mbps on 0-rtx, backs off on loss
            last_tok_t = t0
            tokens = 12.0 * S5_BENCH_UDP_PKT_SZ
            max_burst = 16.0 * S5_BENCH_UDP_PKT_SZ
            last_step_t = t0
            last_step_rtx = 0
            last_step_nxt = 0
            while base < total_pkts:
                if (time.perf_counter() - t0) > timeout:
                    raise TimeoutError(f"BUDP UP timeout at base={base}/{total_pkts}")
                # Drain SACKs
                got_sack = False
                for _ in range(32):
                    try:
                        sdata, _ = us.recvfrom(64)
                    except (BlockingIOError, OSError):
                        break
                    if len(sdata) >= 40:
                        vals = struct.unpack("<10I", sdata[:40])
                        if vals[0] == S5_BUDP_SACK_MAGIC and vals[1] >= base:
                            base = vals[1]
                            mask = list(vals[2:10])
                            if nxt < base:
                                nxt = base
                            got_sack = True
                            last_sack = time.perf_counter()
                if base >= total_pkts:
                    break
                now = time.perf_counter()
                tokens = min(max_burst, tokens + (now - last_tok_t) * (pace_mbps * 1_000_000.0 / 8.0))
                last_tok_t = now
                if (now - last_step_t) >= 0.15:
                    if rtx_cnt > last_step_rtx:
                        pace_mbps = max(56.0, pace_mbps * 0.90)
                    elif nxt >= last_step_nxt + 64:
                        pace_mbps = min(120.0, pace_mbps + 8.0)
                    last_step_t = now
                    last_step_rtx = rtx_cnt
                    last_step_nxt = nxt
                rto_due = (now - last_sack) >= 0.040
                if got_sack or rto_due:
                    hi = min(nxt, base + S5_BUDP_WIN)
                    lim = hi
                    min_age = 0.040
                    if not rto_due:
                        max_seen = base
                        for d in range(hi - base):
                            if mask[d >> 5] & (1 << (d & 31)):
                                max_seen = base + d
                        lim = max(base, max_seen - 16)
                        min_age = 0.025
                    else:
                        last_sack = now
                    rtx_b = 0
                    for seq in range(base, lim):
                        d = seq - base
                        if (mask[d >> 5] & (1 << (d & 31))) == 0:
                            if (now - tx_t[seq & (S5_BUDP_WIN - 1)]) < min_age:
                                continue
                            dlen = min(S5_BUDP_PAY_SZ, total_bytes - seq * S5_BUDP_PAY_SZ)
                            struct.pack_into("<II", pkt_buf, 0, seq, dlen)
                            try:
                                us.sendto(memoryview(pkt_buf)[: 8 + dlen], (host, bound_port))
                            except BlockingIOError:
                                break
                            tx_t[seq & (S5_BUDP_WIN - 1)] = now
                            tokens = max(0.0, tokens - (8 + dlen))
                            rtx_cnt += 1
                            rtx_b += 1
                            if rtx_b >= 24:
                                break
                # Blast paced fresh packets inside sliding window
                sent_b = 0
                while nxt < total_pkts and nxt < base + S5_BUDP_WIN and sent_b < 24:
                    dlen = min(S5_BUDP_PAY_SZ, total_bytes - nxt * S5_BUDP_PAY_SZ)
                    plen = 8 + dlen
                    if tokens < plen:
                        break
                    struct.pack_into("<II", pkt_buf, 0, nxt, dlen)
                    try:
                        us.sendto(memoryview(pkt_buf)[:plen], (host, bound_port))
                    except BlockingIOError:
                        break
                    tx_t[nxt & (S5_BUDP_WIN - 1)] = now
                    tokens -= plen
                    nxt += 1
                    sent_b += 1
                if sent_b == 0:
                    time.sleep(0.0005)
            wall_dt = max(time.perf_counter() - t0, 1e-6)
        finally:
            us.close()
        rsp = recv_exact(ctrl, 16)
    if len(rsp) == 16:
        magic, cam_bytes, cam_ms, cam_pkts = struct.unpack("<IIII", rsp)
        if magic == S5_BENCH_RSP_MAGIC:
            cam_s = max(cam_ms / 1000.0, 1e-3)
            mibs = cam_bytes / (1024.0 * 1024.0) / wall_dt
            mbps = (cam_bytes * 8.0) / (wall_dt * 1_000_000.0)
            print(
                f"[BUDP UP]   100% lossless ({cam_pkts:,}/{total_pkts:,} pkts, rtx={rtx_cnt:,}, pace={pace_mbps:.0f}M) "
                f"wall={mibs:6.2f} MiB/s ({mbps:5.1f} Mbps, cam={cam_bytes/(1024*1024)/cam_s:.2f} MiB/s)"
            )
            return mibs
    raise OSError("missing BUDP_RX summary from camera")


def run_budp_download(host: str, port: int, total_bytes: int, timeout: float) -> float:
    """Reliable Bulk-UDP + Sparse Bitmap SACK Camera -> PC (100% lossless, AC_VI)."""
    total_pkts = (total_bytes + S5_BUDP_PAY_SZ - 1) // S5_BUDP_PAY_SZ
    us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        us.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
        us.bind(("0.0.0.0", 0))
        local_port = us.getsockname()[1]
        us.setblocking(False)
        with connect_cam(host, port, timeout) as ctrl:
            ctrl.sendall(struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_CPU3_BUDP_TX, 0, local_port, total_bytes))
            ctrl.setblocking(False)
            base = 0
            mask = [0] * 8
            rx_bytes = 0
            rx_unique = 0
            peer_addr = None
            since_sack = 0
            t_start = time.perf_counter()
            t0 = None
            last_sack = t_start
            ctrl_buf = bytearray()

            def emit_sack(cnt: int = 1) -> None:
                nonlocal since_sack, last_sack
                if peer_addr is None:
                    return
                pkt = struct.pack("<10I", S5_BUDP_SACK_MAGIC, base, *mask)
                for _ in range(cnt):
                    try:
                        us.sendto(pkt, peer_addr)
                    except BlockingIOError:
                        break
                since_sack = 0
                last_sack = time.perf_counter()

            while True:
                if (time.perf_counter() - t_start) > timeout:
                    raise TimeoutError(f"BUDP DOWN timeout at base={base}/{total_pkts}")
                got_any = False
                for _ in range(128):
                    try:
                        data, addr = us.recvfrom(2048)
                    except (BlockingIOError, OSError):
                        break
                    if len(data) < 8:
                        continue
                    got_any = True
                    if t0 is None:
                        t0 = time.perf_counter()
                    if peer_addr is None:
                        peer_addr = addr
                    seq, dlen = struct.unpack_from("<II", data, 0)
                    if dlen > len(data) - 8:
                        dlen = len(data) - 8
                    if base <= seq < base + S5_BUDP_WIN and seq < total_pkts:
                        d = seq - base
                        w, b = d >> 5, 1 << (d & 31)
                        if (mask[w] & b) == 0:
                            mask[w] |= b
                            rx_bytes += dlen
                            rx_unique += 1
                        while base < total_pkts and (mask[0] & 1):
                            for k in range(7):
                                mask[k] = (mask[k] >> 1) | ((mask[k + 1] & 1) << 31)
                            mask[7] >>= 1
                            base += 1
                    since_sack += 1
                    if base >= total_pkts:
                        emit_sack(3)
                        break
                    if since_sack >= 64 or (time.perf_counter() - last_sack) >= 0.006:
                        emit_sack(1)
                if base < total_pkts and peer_addr is not None and (time.perf_counter() - last_sack) >= 0.010:
                    emit_sack(1)
                if len(ctrl_buf) < 16:
                    try:
                        ch = ctrl.recv(16 - len(ctrl_buf))
                        if ch:
                            ctrl_buf.extend(ch)
                        elif ch == b"":
                            if base >= total_pkts:
                                break
                            raise OSError(f"BUDP DOWN control socket closed early at base={base}/{total_pkts}")
                    except BlockingIOError:
                        pass
                if base >= total_pkts and len(ctrl_buf) >= 16:
                    break
                if not got_any:
                    time.sleep(0.001)
            wall_dt = max(time.perf_counter() - (t0 or t_start), 1e-6)
        if len(ctrl_buf) < 16:
            raise OSError(f"BUDP DOWN truncated control response ({len(ctrl_buf)}/16 B)")
        magic, cam_bytes, cam_ms, rtx_cnt = struct.unpack("<IIII", bytes(ctrl_buf[:16]))
        if magic == S5_BENCH_RSP_MAGIC:
            mibs = rx_bytes / (1024.0 * 1024.0) / wall_dt
            mbps = (rx_bytes * 8.0) / (wall_dt * 1_000_000.0)
            cam_mibs = cam_bytes / (1024.0 * 1024.0) / max(cam_ms / 1000.0, 1e-3)
            print(
                f"[BUDP DOWN] 100% lossless ({rx_unique:,}/{total_pkts:,} pkts, rtx={rtx_cnt:,}) "
                f"PC RX={mibs:6.2f} MiB/s ({mbps:5.1f} Mbps, cam={cam_mibs:.2f} MiB/s)"
            )
            return mibs
        raise OSError("bad BUDP_TX summary magic")
    finally:
        us.close()


def fetch_cpu3_diag(host: str, port: int, timeout: float) -> str:
    """Fetch read-only CPU3 Linux diagnostic snapshot (SDIO regs, /proc/stat, interrupts, dmesg)."""
    with connect_cam(host, port, timeout) as s:
        hdr = struct.pack("<IBBHI", S5_BENCH_REQ_MAGIC, MODE_CPU3_DIAG, 0, 0, 0)
        s.sendall(hdr)
        rsp_hdr = recv_exact(s, 8)
        if len(rsp_hdr) != 8:
            raise RuntimeError(f"Short CPU3 diag header ({len(rsp_hdr)} B)")
        magic, plen = struct.unpack("<II", rsp_hdr)
        if magic != S5_BENCH_RSP_MAGIC:
            raise RuntimeError(f"Bad CPU3 diag magic 0x{magic:08x}")
        payload = recv_exact(s, plen)
        return payload.decode("utf-8", errors="replace")


def parse_diag_sections(text: str) -> dict[str, str]:
    secs: dict[str, list[str]] = {}
    cur = ""
    for line in text.splitlines():
        if line.startswith("[") and line.endswith("]") and len(line) > 2:
            cur = line[1:-1]
            secs.setdefault(cur, [])
        elif cur:
            secs[cur].append(line)
    return {k: "\n".join(v) for k, v in secs.items()}


def parse_proc_stat_cpu(stat_txt: str) -> list[int]:
    for line in stat_txt.splitlines():
        if line.startswith("cpu "):
            return [int(x) for x in line.split()[1:8]]
    return []


def parse_pvsdio_irqs(intr_txt: str) -> dict[str, int]:
    res: dict[str, int] = {}
    for line in intr_txt.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0].endswith(":"):
            try:
                cnt = int(parts[1])
            except ValueError:
                continue
            label = " ".join(parts[2:])
            res[f"{parts[0]} {label}"] = cnt
    return res


def parse_wlan0_dev(dev_txt: str) -> dict[str, int]:
    for line in dev_txt.splitlines():
        if "wlan0:" in line:
            vals = [int(x) for x in line.split("wlan0:", 1)[1].split()]
            if len(vals) >= 12:
                return {
                    "rx_bytes": vals[0], "rx_pkts": vals[1], "rx_errs": vals[2], "rx_drop": vals[3],
                    "tx_bytes": vals[8], "tx_pkts": vals[9], "tx_errs": vals[10], "tx_drop": vals[11],
                }
    return {}


def parse_mono_ms(meta_txt: str) -> int:
    for tok in meta_txt.split():
        if tok.startswith("mono_ms="):
            return int(tok.split("=", 1)[1])
    return 0


def parse_proc_threads(txt: str) -> dict[str, tuple[str, int, int]]:
    out: dict[str, tuple[str, int, int]] = {}
    for ln in txt.splitlines():
        p = ln.split()
        if len(p) >= 4 and p[0].isdigit() and p[2].isdigit() and p[3].isdigit():
            out[p[0]] = (p[1], int(p[2]), int(p[3]))
    return out


def parse_tcp_snmp(txt: str) -> dict[str, int]:
    lines = [ln for ln in txt.splitlines() if ln.startswith("Tcp:")]
    if len(lines) >= 2:
        keys = lines[0].split()[1:]
        vals = lines[1].split()[1:]
        if len(keys) == len(vals):
            return {k: int(v) for k, v in zip(keys, vals) if v.lstrip("-").isdigit()}
    return {}


def parse_softnet(txt: str) -> tuple[int, int, int]:
    for ln in txt.splitlines():
        p = ln.split()
        if len(p) >= 3:
            try:
                return int(p[0], 16), int(p[1], 16), int(p[2], 16)
            except ValueError:
                pass
    return (0, 0, 0)


def print_profile_delta(label: str, before_txt: str, after_txt: str) -> None:
    b = parse_diag_sections(before_txt)
    a = parse_diag_sections(after_txt)
    dt_ms = max(parse_mono_ms(a.get("META", "")) - parse_mono_ms(b.get("META", "")), 1)
    dt_s = dt_ms / 1000.0
    cb = parse_proc_stat_cpu(b.get("PROC_STAT", ""))
    ca = parse_proc_stat_cpu(a.get("PROC_STAT", ""))
    tot_jiff = 1
    print(f"--- [CPU3 Profile: {label}] (dt={dt_s:.2f}s) ---")
    if len(cb) >= 7 and len(ca) >= 7:
        d = [ca[i] - cb[i] for i in range(7)]
        tot_jiff = max(sum(d), 1)
        user, nice, sys_t, idle, iow, irq, sirq = [x * 100.0 / tot_jiff for x in d]
        busy = 100.0 - idle - iow
        print(
            f"  CPU3 load : busy={busy:5.1f}%  (user={user:4.1f}%  sys={sys_t:4.1f}%  "
            f"irq={irq:4.1f}%  softirq={sirq:4.1f}%  idle={idle:4.1f}%)"
        )
    tb = parse_proc_threads(b.get("PROC_THREADS", ""))
    ta = parse_proc_threads(a.get("PROC_THREADS", ""))
    tdeltas: list[tuple[str, int, int]] = []
    for pid, (comm, ua, sa) in ta.items():
        _, ub, sb = tb.get(pid, (comm, 0, 0))
        du, ds = max(ua - ub, 0), max(sa - sb, 0)
        if du + ds > 0:
            tdeltas.append((f"{comm}({pid})", du, ds))
    tdeltas.sort(key=lambda x: -(x[1] + x[2]))
    if tdeltas:
        top_t = ", ".join(
            f"{nm}={(du+ds)*100.0/tot_jiff:.1f}%(u:{du}/s:{ds})" for nm, du, ds in tdeltas[:6]
        )
        print(f"  Threads   : {top_t}")
    ib = parse_pvsdio_irqs(b.get("PROC_INTERRUPTS", ""))
    ia = parse_pvsdio_irqs(a.get("PROC_INTERRUPTS", ""))
    irq_deltas = sorted(
        ((k, ia[k] - ib.get(k, 0)) for k in ia if ia[k] - ib.get(k, 0) > 0),
        key=lambda kv: -kv[1],
    )
    if irq_deltas:
        top = ", ".join(f"{k}=+{v} ({v/dt_s:.0f}/s)" for k, v in irq_deltas[:4])
        print(f"  Top IRQs  : {top}")
    nb = parse_wlan0_dev(b.get("PROC_NET_DEV", ""))
    na = parse_wlan0_dev(a.get("PROC_NET_DEV", ""))
    if nb and na:
        drx_p = na["rx_pkts"] - nb["rx_pkts"]
        dtx_p = na["tx_pkts"] - nb["tx_pkts"]
        drx_e = (na["rx_errs"] - nb["rx_errs"]) + (na["rx_drop"] - nb["rx_drop"])
        dtx_e = (na["tx_errs"] - nb["tx_errs"]) + (na["tx_drop"] - nb["tx_drop"])
        print(
            f"  wlan0     : rx_pkts=+{drx_p} ({drx_p/dt_s:.0f}/s, err/drop={drx_e})  "
            f"tx_pkts=+{dtx_p} ({dtx_p/dt_s:.0f}/s, err/drop={dtx_e})"
        )
    sb_tcp = parse_tcp_snmp(b.get("PROC_NET_SNMP", ""))
    sa_tcp = parse_tcp_snmp(a.get("PROC_NET_SNMP", ""))
    snb = parse_softnet(b.get("SOFTNET_STAT", ""))
    sna = parse_softnet(a.get("SOFTNET_STAT", ""))
    if sb_tcp and sa_tcp:
        din = sa_tcp.get("InSegs", 0) - sb_tcp.get("InSegs", 0)
        dout = sa_tcp.get("OutSegs", 0) - sb_tcp.get("OutSegs", 0)
        dret = sa_tcp.get("RetransSegs", 0) - sb_tcp.get("RetransSegs", 0)
        derr = sa_tcp.get("InErrs", 0) - sb_tcp.get("InErrs", 0)
        print(
            f"  TCP/Net   : InSegs=+{din}  OutSegs=+{dout}  Retrans=+{dret}  InErrs=+{derr}  "
            f"softnet(proc=+{sna[0]-snb[0]}, drop=+{sna[1]-snb[1]}, sqz=+{sna[2]-snb[2]})"
        )
    db_lines = b.get("DMESG_SDIO", "").splitlines()
    da_lines = a.get("DMESG_SDIO", "").splitlines()
    if len(da_lines) > len(db_lines):
        new_lns = da_lines[len(db_lines):]
        print(f"  New dmesg : +{len(new_lns)} lines (showing up to 12):")
        for ln in new_lns[:12]:
            print("    " + ln)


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
    ap.add_argument("--udp", action="store_true", help="Run pure CPU3 Linux UDP benchmark (measures raw Wi-Fi/SDIO ceiling without TCP ACKs)")
    ap.add_argument("--bulk-udp", action="store_true", help="Run reliable Bulk-UDP + Sparse Bitmap SACK benchmark (100%% lossless)")
    ap.add_argument("--suite", action="store_true", help="Run complete one-shot extreme benchmark matrix (requires --ssh-auto)")
    ap.add_argument("--tos", type=lambda x: int(x, 0), default=0, help="PC TX socket IP_TOS (e.g. 0xA0 for WMM AC_VI, 0xC0 for AC_VO)")
    ap.add_argument("--udp-mbps", type=float, default=0.0, help="Optional PC->Camera UDP pacing rate in Mbps (0=unpaced blast)")
    ap.add_argument("--compare", action="store_true", help="Run both RTOS end-to-end and pure CPU3 Linux back-to-back")
    ap.add_argument("--profile", action="store_true", help="Capture read-only CPU3 /proc/stat, /proc/interrupts, SDIO0 regs & dmesg around transfer")
    ap.add_argument("--repeat", type=int, default=1, help="Number of benchmark iterations (default: 1)")
    ap.add_argument("--timeout", type=float, default=30.0, help="Socket timeout in seconds (default: 30)")
    ap.add_argument("--ssh-auto", action="store_true", help="Auto-start/stop camera bench server via SSH Wire v2.0 (:2222)")
    ap.add_argument("--ssh-port", type=int, default=2222, help="SSH Wire v2.0 port for --ssh-auto (default: 2222)")
    ap.add_argument("--ssh-pass", default="lumixs5", help="SSH Wire v2.0 password for --ssh-auto (default: lumixs5)")
    args = ap.parse_args()
    if args.size <= 0:
        print("[ERROR] --size must be > 0", file=sys.stderr)
        return 2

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
        if args.profile:
            init_diag = fetch_cpu3_diag(args.host, args.port, args.timeout)
            secs = parse_diag_sections(init_diag)
            print("\n=== CPU3 Hardware & SDIO0 Snapshot ===")
            for k in ("META", "SDIO0_REGS", "WLAN0_TXQLEN", "TCP_CC", "PROC_CPUINFO"):
                if k in secs and secs[k].strip():
                    print(f"[{k}]\n{secs[k]}")
            if secs.get("DMESG_SDIO", "").strip():
                lines = secs["DMESG_SDIO"].splitlines()
                print(f"[DMESG_SDIO] ({len(lines)} lines, showing last 30)")
                for ln in lines[-30:]:
                    print("  " + ln)
        if args.suite:
            from s5_ssh_dev import S5WireClient  # type: ignore

            def c3_set(cmd: str) -> str:
                with S5WireClient(args.host, args.ssh_port, args.ssh_pass, timeout=10.0) as cli:
                    _, out, _ = cli.exec_cmd(f"c3_sh {cmd}")
                    return out.decode("utf-8", errors="replace").strip()

            rows: list[tuple[str, float, float, float, float, float, float]] = []
            coal_rows: list[tuple[int, float, float, float]] = []
            try:
                configs = [
                    ("1. Stock (24.75M)",    "echo 0 > /proc/s5_perf; echo 0 > /proc/s5_sdio_hs; echo 0 > /proc/s5_edca", 0x00, False),
                    ("2. High Speed (AC_VI)", "echo 1 > /proc/s5_perf; echo 1 > /proc/s5_sdio_hs; echo 0 > /proc/s5_edca", 0xA0, True),
                    ("3. High Speed + EDCA", "echo 1 > /proc/s5_perf; echo 1 > /proc/s5_sdio_hs; echo '1 3 7 156 2' > /proc/s5_edca", 0xA0, False),
                ]
                for name, sh_cmd, pc_tos, do_prof in configs:
                    print(f"\n================ {name} ================")
                    c3_set(sh_cmd)
                    rtt = run_ping(args.host, args.port, 10, args.timeout, cpu3=True)
                    t_up = run_upload(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=True)
                    t_dn = run_download(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=True)
                    d0 = fetch_cpu3_diag(args.host, args.port, args.timeout) if do_prof else ""
                    b_up = run_budp_upload(args.host, args.port, args.size, args.timeout, tos=pc_tos)
                    d1 = fetch_cpu3_diag(args.host, args.port, args.timeout) if do_prof else ""
                    if do_prof:
                        print_profile_delta("49.5M BUDP UP", d0, d1)
                    b_dn = run_budp_download(args.host, args.port, args.size, args.timeout)
                    d2 = fetch_cpu3_diag(args.host, args.port, args.timeout) if do_prof else ""
                    if do_prof:
                        print_profile_delta("49.5M BUDP DOWN", d1, d2)
                        secs = parse_diag_sections(d2)
                        for k in ("NF_CONNTRACK", "PROC_MODULES"):
                            if k in secs and secs[k].strip():
                                print(f"[{k}]\n{secs[k].strip()}")
                    u_dn = run_udp_download(args.host, args.port, args.size, args.timeout)
                    rows.append((name, rtt, t_up, t_dn, b_up, b_dn, u_dn))
                print("\n================ 3b. tx_coal Batch Sweep (49.5M AC_VI AP) ================")
                c3_set("echo 1 > /proc/s5_sdio_hs; echo 0 > /proc/s5_edca")
                for cb in (12, 16, 20, 24):
                    c3_set(f"echo '{cb} 1000' > /proc/s5_tx_coal")
                    cr = run_ping(args.host, args.port, 6, args.timeout, cpu3=True)
                    ct = run_download(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=True)
                    cd = run_budp_download(args.host, args.port, args.size, args.timeout)
                    coal_rows.append((cb, cr, ct, cd))
                    print(f"  [TX_COAL batch={cb:2d}] RTT={cr:.2f}ms  TCP_DN={ct:.2f} MiB/s  BUDP_DN={cd:.2f} MiB/s")
                c3_set("echo '12 1000' > /proc/s5_tx_coal; echo '1 3 7 156 2' > /proc/s5_edca")
                print("\n================ 4. RTOS End-to-End (49.5M EDCA-5ms) ================")
                r_rtt = run_ping(args.host, args.port, 10, args.timeout, cpu3=False)
                r_up = run_upload(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=False)
                r_dn = run_download(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=False)
                print(f"[RTOS SUMMARY] RTT={r_rtt:.2f}ms  UP={r_up:.2f} MiB/s  DOWN={r_dn:.2f} MiB/s")
                print("\n================ 5. 3x Repeat Stability & Anti-Starvation ================")
                c3_set("echo 0 > /proc/s5_edca")
                for rep in range(1, 4):
                    sr = run_ping(args.host, args.port, 5, args.timeout, cpu3=True)
                    sb = run_budp_download(args.host, args.port, args.size, args.timeout)
                    print(f"  [STABILITY {rep}/3] RTT={sr:.2f}ms  BUDP_DN={sb:.2f} MiB/s")
                print(c3_set("dmesg | grep s5_sae; dmesg | grep HAL"))
            finally:
                try:
                    c3_set("echo 0 > /proc/s5_perf; echo 0 > /proc/s5_edca; echo 0 > /proc/s5_sdio_hs")
                except Exception:
                    pass
            print("\n==================== ONE-SHOT EXTREME SUITE SUMMARY ====================")
            print(f"{'Profile':24s} | {'RTT':>6s} | {'TCP UP':>7s} | {'TCP DN':>7s} | {'BUDP UP':>7s} | {'BUDP DN':>7s} | {'UDP DN':>7s}")
            print("-" * 82)
            for name, rtt, t_up, t_dn, b_up, b_dn, u_dn in rows:
                print(f"{name:24s} | {rtt:5.2f}m | {t_up:6.2f}M | {t_dn:6.2f}M | {b_up:6.2f}M | {b_dn:6.2f}M | {u_dn:6.2f}M")
            if coal_rows:
                print("\n--- tx_coal Batch Sweep (49.5M AC_VI AP) ---")
                for cb, cr, ct, cd in coal_rows:
                    print(f"  batch={cb:2d}: RTT={cr:5.2f}ms | TCP_DN={ct:5.2f} MiB/s | BUDP_DN={cd:5.2f} MiB/s")
            return 0
        if args.bulk_udp:
            print(f"\n=== Reliable Bulk-UDP + Sparse Bitmap SACK (100% lossless, tos={args.tos:#x}) ===")
            for r in range(1, args.repeat + 1):
                if args.repeat > 1:
                    print(f"--- Bulk-UDP Run {r}/{args.repeat} ---")
                if do_up:
                    d0 = fetch_cpu3_diag(args.host, args.port, args.timeout) if args.profile else ""
                    run_budp_upload(args.host, args.port, args.size, args.timeout, tos=args.tos)
                    if args.profile:
                        d1 = fetch_cpu3_diag(args.host, args.port, args.timeout)
                        print_profile_delta("BUDP UP", d0, d1)
                if do_down:
                    d0 = fetch_cpu3_diag(args.host, args.port, args.timeout) if args.profile else ""
                    run_budp_download(args.host, args.port, args.size, args.timeout)
                    if args.profile:
                        d1 = fetch_cpu3_diag(args.host, args.port, args.timeout)
                        print_profile_delta("BUDP DOWN", d0, d1)
            return 0
        if args.udp:
            print(f"\n=== Pure CPU3 Linux UDP ({'unpaced' if args.udp_mbps <= 0 else f'{args.udp_mbps:.0f} Mbps paced'}, tos={args.tos:#x}) ===")
            for r in range(1, args.repeat + 1):
                if args.repeat > 1:
                    print(f"--- UDP Run {r}/{args.repeat} ---")
                if do_up:
                    d0 = fetch_cpu3_diag(args.host, args.port, args.timeout) if args.profile else ""
                    run_udp_upload(args.host, args.port, args.size, args.timeout, rate_mbps=args.udp_mbps, tos=args.tos)
                    if args.profile:
                        d1 = fetch_cpu3_diag(args.host, args.port, args.timeout)
                        print_profile_delta("UDP UP", d0, d1)
                if do_down:
                    d0 = fetch_cpu3_diag(args.host, args.port, args.timeout) if args.profile else ""
                    run_udp_download(args.host, args.port, args.size, args.timeout)
                    if args.profile:
                        d1 = fetch_cpu3_diag(args.host, args.port, args.timeout)
                        print_profile_delta("UDP DOWN", d0, d1)
            return 0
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
                    d0 = fetch_cpu3_diag(args.host, args.port, args.timeout) if args.profile else ""
                    res["up"] = run_upload(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=is_cpu3)
                    if args.profile:
                        d1 = fetch_cpu3_diag(args.host, args.port, args.timeout)
                        print_profile_delta("CPU3 UP" if is_cpu3 else "RTOS UP", d0, d1)
                if do_down:
                    d0 = fetch_cpu3_diag(args.host, args.port, args.timeout) if args.profile else ""
                    res["down"] = run_download(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=is_cpu3)
                    if args.profile:
                        d1 = fetch_cpu3_diag(args.host, args.port, args.timeout)
                        print_profile_delta("CPU3 DOWN" if is_cpu3 else "RTOS DOWN", d0, d1)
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
