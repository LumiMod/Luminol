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
            last_prog = t0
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
                            new_base = vals[1]
                            new_mask = list(vals[2:10])
                            if new_base > base:
                                base = new_base
                                mask = new_mask
                                last_prog = time.perf_counter()
                            else:
                                merged = [a | b for a, b in zip(mask, new_mask)]
                                if merged != mask:
                                    mask = merged
                                    last_prog = time.perf_counter()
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
                rto_due = (nxt > base) and ((now - last_sack) >= 0.040 or (now - last_prog) >= 0.060)
                if got_sack or rto_due:
                    hi = min(nxt, base + S5_BUDP_WIN)
                    lim = hi
                    min_age = 0.040
                    if not rto_due:
                        if nxt < total_pkts:
                            max_seen = base
                            for d in range(hi - base):
                                if mask[d >> 5] & (1 << (d & 31)):
                                    max_seen = base + d
                            lim = max(base, max_seen - 16)
                        min_age = 0.025
                    else:
                        last_sack = now
                        last_prog = now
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


def main() -> int:
    ap = argparse.ArgumentParser(description="Luminol DC-S5 Wi-Fi Throughput Benchmark (port 2224)")
    ap.add_argument("--host", required=True, help="Camera IPv4 address")
    ap.add_argument("--port", type=int, default=2224, help="Benchmark TCP port (default: 2224)")
    ap.add_argument("--size", type=parse_size, default=16 * 1024 * 1024, help="Transfer size, e.g. 8M, 16M, 32M (default: 16M)")
    ap.add_argument("--chunk", type=int, default=65536, help="Socket chunk size in bytes (default: 65536)")
    ap.add_argument("--ping", type=int, default=10, help="Number of RTT ping probes (0 to skip, default: 10)")
    ap.add_argument("--download", action="store_true", help="Run Camera -> PC download benchmark only")
    ap.add_argument("--both", action="store_true", help="Run both PC -> Camera upload and Camera -> PC download")
    ap.add_argument("--cpu3", action="store_true", help="Run pure CPU3 Linux benchmark (bypasses RTOS SHM/poll)")
    ap.add_argument("--udp", action="store_true", help="Run pure CPU3 Linux UDP benchmark (measures raw Wi-Fi/SDIO ceiling without TCP ACKs)")
    ap.add_argument("--bulk-udp", action="store_true", help="Run reliable Bulk-UDP + Sparse Bitmap SACK benchmark (100%% lossless)")
    ap.add_argument("--suite", action="store_true", help="Run Stock vs High Speed benchmark matrix (requires --ssh-auto)")
    ap.add_argument("--tos", type=lambda x: int(x, 0), default=0, help="PC TX socket IP_TOS (e.g. 0xA0 for WMM AC_VI, 0xC0 for AC_VO)")
    ap.add_argument("--udp-mbps", type=float, default=0.0, help="Optional PC->Camera UDP pacing rate in Mbps (0=unpaced blast)")
    ap.add_argument("--compare", action="store_true", help="Run both RTOS end-to-end and pure CPU3 Linux back-to-back")
    ap.add_argument("--repeat", type=int, default=1, help="Number of benchmark iterations (default: 1)")
    ap.add_argument("--timeout", type=float, default=30.0, help="Socket timeout in seconds (default: 30)")
    ap.add_argument("--ssh-auto", action="store_true", help="Auto-start/stop camera bench server via SSH Wire v2.0 (:2222)")
    ap.add_argument("--ssh-port", type=int, default=2222, help="SSH Wire v2.0 port for --ssh-auto (default: 2222)")
    ap.add_argument("--ssh-pass", default=os.environ.get("S5_SSH_PASS", ""), help="6-char Hardware Pairing Key or A:\\SSH.CFG pass for --ssh-auto (or env S5_SSH_PASS)")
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
        if args.suite:
            from s5_ssh_dev import S5WireClient  # type: ignore

            def c3_set(cmd: str) -> str:
                with S5WireClient(args.host, args.ssh_port, args.ssh_pass, timeout=10.0) as cli:
                    _, out, _ = cli.exec_cmd(f"c3_sh {cmd}")
                    return out.decode("utf-8", errors="replace").strip()

            stock_sh = (
                "echo 0 > /proc/s5_perf; echo 0 > /proc/s5_sdio_hs; "
                "iwpriv wlan0 set_power_mode 1 2>/dev/null || iwconfig wlan0 power on 2>/dev/null || true; "
                "echo 1048576 > /proc/sys/net/core/rmem_max; echo 1048576 > /proc/sys/net/core/wmem_max; "
                "echo 64 > /proc/sys/net/core/dev_weight; echo 1 > /proc/sys/net/ipv4/tcp_timestamps"
            )
            fast_sh = (
                "iwpriv wlan0 set_power_mode 0 2>/dev/null || iwconfig wlan0 power off 2>/dev/null || true; "
                "echo 1 > /proc/s5_perf; echo 1 > /proc/s5_sdio_hs; "
                "echo 2097152 > /proc/sys/net/core/rmem_max; echo 2097152 > /proc/sys/net/core/wmem_max; "
                "echo 128 > /proc/sys/net/core/dev_weight; echo 0 > /proc/sys/net/ipv4/tcp_timestamps"
            )
            rows: list[tuple[str, float, float, float, float, float, float]] = []
            try:
                configs = [
                    ("1. Stock (24.75M)",     stock_sh, 0x00),
                    ("2. High Speed (49.5M)", fast_sh,  0xA0),
                ]
                for name, sh_cmd, pc_tos in configs:
                    print(f"\n================ {name} ================")
                    c3_set(sh_cmd)
                    rtt = run_ping(args.host, args.port, 10, args.timeout, cpu3=True)
                    t_up = run_upload(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=True)
                    t_dn = run_download(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=True)
                    b_up = run_budp_upload(args.host, args.port, args.size, args.timeout, tos=pc_tos)
                    b_dn = run_budp_download(args.host, args.port, args.size, args.timeout)
                    u_dn = run_udp_download(args.host, args.port, args.size, args.timeout)
                    rows.append((name, rtt, t_up, t_dn, b_up, b_dn, u_dn))
                print("\n================ 3. RTOS End-to-End (High Speed) ================")
                r_rtt = run_ping(args.host, args.port, 10, args.timeout, cpu3=False)
                r_up = run_upload(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=False)
                r_dn = run_download(args.host, args.port, args.size, args.chunk, args.timeout, cpu3=False)
                print(f"[RTOS SUMMARY] RTT={r_rtt:.2f}ms  UP={r_up:.2f} MiB/s  DOWN={r_dn:.2f} MiB/s")
                print("\n================ 4. 3x Repeat Stability ================")
                for rep in range(1, 4):
                    sr = run_ping(args.host, args.port, 5, args.timeout, cpu3=True)
                    sb = run_budp_download(args.host, args.port, args.size, args.timeout)
                    print(f"  [STABILITY {rep}/3] RTT={sr:.2f}ms  BUDP_DN={sb:.2f} MiB/s")
            finally:
                try:
                    c3_set(stock_sh)
                except Exception:
                    pass
            print("\n==================== SUITE SUMMARY ====================")
            print(f"{'Profile':24s} | {'RTT':>6s} | {'TCP UP':>7s} | {'TCP DN':>7s} | {'BUDP UP':>7s} | {'BUDP DN':>7s} | {'UDP DN':>7s}")
            print("-" * 82)
            for name, rtt, t_up, t_dn, b_up, b_dn, u_dn in rows:
                print(f"{name:24s} | {rtt:5.2f}m | {t_up:6.2f}M | {t_dn:6.2f}M | {b_up:6.2f}M | {b_dn:6.2f}M | {u_dn:6.2f}M")
            return 0
        if args.bulk_udp:
            print(f"\n=== Reliable Bulk-UDP + Sparse Bitmap SACK (100% lossless, tos={args.tos:#x}) ===")
            for r in range(1, args.repeat + 1):
                if args.repeat > 1:
                    print(f"--- Bulk-UDP Run {r}/{args.repeat} ---")
                if do_up:
                    run_budp_upload(args.host, args.port, args.size, args.timeout, tos=args.tos)
                if do_down:
                    run_budp_download(args.host, args.port, args.size, args.timeout)
            return 0
        if args.udp:
            print(f"\n=== Pure CPU3 Linux UDP ({'unpaced' if args.udp_mbps <= 0 else f'{args.udp_mbps:.0f} Mbps paced'}, tos={args.tos:#x}) ===")
            for r in range(1, args.repeat + 1):
                if args.repeat > 1:
                    print(f"--- UDP Run {r}/{args.repeat} ---")
                if do_up:
                    run_udp_upload(args.host, args.port, args.size, args.timeout, rate_mbps=args.udp_mbps, tos=args.tos)
                if do_down:
                    run_udp_download(args.host, args.port, args.size, args.timeout)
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
        print("        Ensure camera is connected to Wi-Fi and bench is ON (via SSH 'bench on' or --ssh-auto).", file=sys.stderr)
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
