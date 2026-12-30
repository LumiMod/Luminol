#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for s5_net + s5_bt + Core Debug SSH (Wire v2.0).

Runs the REAL compiled ARMv7 Thumb-2 `S5_DK.BIN` (Core built-in `s5_ssh_core.c`) inside QEMU
(`-M none -cpu cortex-a7`) with live MMU, real FAT32 8.3 FS stubs, and a live
Python s5netd bridge over `0x87A00000` (384 KiB shared-memory ring + Plan A ZC
pool) driven by the real S5Wire v2.0 binary client (`S5WireClient`).

Tests:
  1. Strict Zero-Overhead Disabled Mode:
     - Boot Core built-in SSH (default OFF), run 10 poll ticks.
     - Assert 0 ICC writes, 0x87A00000 SHM 100% untouched (0xA5), OpenVG UI renders
       `out/netssh_ui_off.png` with 0 OpenVG state leaks.
  2. UI Toggle ON + Live S5Wire v2.0 -> ARMv7 `get_file A:\S5_DK.LOG`:
     - Toggle "调试服务(明文)" ON via Core SSH API -> verifies S5_NET_ICC_ENABLE doorbell +
       S5_NET_MSG_LISTEN_REQ(port=2222), renders `out/netssh_ui_on.png`.
     - Downloads A:\S5_DK.LOG & 4,096 binary bytes bit-exact!
  3. Live S5Wire v2.0 -> ARMv7 `send_file A:\MODS\PUSH.S5P`:
     - Streams 4,096 binary bytes -> written to virtual SD via DMA-aligned FAT32 8.3
       FS stubs -> verifies exact CRC32 + byte-exact SD file!
  4. FAT32 8.3 Path Enforcement + Extended Camera/Memory/Patch/Debug/ZC/BT/HotRun Commands:
     - `get_file A:\ILLEGAL_LONG_NAME.CUBE` cleanly rejected with rc != 0.
     - `cam_info`/`cam_set`, `mem_read`/`peek`/`mem_dump`, 68-redline `patch`/`undo`,
       `trace_add`/`call`/`mem_find`/`mem_snap`/`mem_diff`/`watch`, Plan A ZC + UDP,
       `bt_on`/`bt_scan`/`bt_adv`/`bt_hci`/`bt_off`, and PB3 firewall + `mod_push`/`hotrun`/`c3_sh`/`bench`.
  5. Live S5Wire v2.0 -> Safe Cold `reboot`:
     - Receives "OK rebooting camera..." (rc=0), S5_NET_ICC_DISABLE doorbell sent,
       hooks torn down, SRAM warm-boot flag 0x70029CF4 cleared to 0, and native
       0x06878F74 (s5_fw_hw_reboot) invoked!
  6. Multi-Plugin Coexistence ([lut17.s5p, v_patch.s5p] + Core Built-in SSH):
     - Verifies plugins coexist cleanly inside the plugin arena (trace='V').
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq
from s5_ssh_dev import S5WireClient, pack_frame, S5_FRM_AUTH, S5_FRM_EXEC  # noqa: E402

RET_TRAP        = 0x0A003F00
VA_ICC_WRITE    = 0x068DA728
VA_HW_REBOOT    = 0x06878F74
VA_WARM_FLAG    = 0x70029CF4
VA_C3_STATUS    = 0x879FFFF8
VA_C3_MARKER    = 0x879FFFFC
C3_MAGIC        = 0x444C3343  # "C3LD"
C3_ICC_CH       = 0xC002      # S5_C3_ICC_CH (/dev/icc2)
NET_ICC_CH      = 0xC003      # S5_NET_ICC_CH_LINUX (/dev/icc3)
VA_SHM          = 0x87A00000
SHM_SIZE        = 0x00060000
ASSET_SAE_OFF   = 324         # S5NetShmHdr.asset_sae_phys/size/crc32
TX_RING_OFF     = 0x00002000
TX_RING_CAP     = 56 * 1024
RX_RING_OFF     = 0x00010000
RX_RING_CAP     = 64 * 1024
ZC_TX_POOL_OFF  = 0x00020000
ZC_RX_POOL_OFF  = 0x00040000
ZC_SLOT_SIZE    = 2048
SHM_MAGIC       = 0x544E3553

MSG_LISTEN_REQ  = 0x0001
MSG_LISTEN_CLS  = 0x0002
MSG_SEND_DATA   = 0x0004
MSG_CLOSE_CONN  = 0x0005
MSG_ACCEPT_EV   = 0x8003
MSG_RECV_DATA   = 0x8005
MSG_CONN_CLOSED = 0x8006
MSG_UDP_OPEN    = 0x0010
MSG_UDP_SEND    = 0x0011
MSG_UDP_CLOSE   = 0x0012
MSG_UDP_ACK     = 0x8010
MSG_UDP_RECV    = 0x8011
MSG_ZC_TX       = 0x0030
MSG_SEND_PHYS   = 0x0031
MSG_C3_EXEC_REQ = 0x0032
MSG_ZC_RX       = 0x8030
MSG_SEND_PHYS_D = 0x8031
MSG_C3_EXEC_OUT = 0x8032
MSG_C3_EXEC_DON = 0x8033
ZC_PROTO_TCP    = 1
ZC_PROTO_UDP    = 2
MSG_BT_CTRL     = 0x0020
MSG_BT_HCI_TX   = 0x0021
MSG_BT_SCAN_CFG = 0x0022
MSG_BT_ADV_RAW  = 0x0024
MSG_BT_STATUS   = 0x8020
MSG_BT_HCI_RX   = 0x8021
MSG_BT_ADV_EV   = 0x8022

ICC_ENABLE      = 1
ICC_DISABLE     = 2
ICC_KICK        = 3

K_SET = 0x10


def ring_used(head: int, tail: int, cap: int) -> int:
    return (head - tail) if head >= tail else (cap - tail + head)


def ring_read_from_qemu(g: vq.GDB, base: int, cap: int, pos: int, n: int) -> bytes:
    if pos + n <= cap:
        return g.rmem(base + pos, n)
    first = cap - pos
    return g.rmem(base + pos, first) + g.rmem(base, n - first)


def ring_write_to_qemu(g: vq.GDB, base: int, cap: int, pos: int, data: bytes) -> None:
    n = len(data)
    if pos + n <= cap:
        g.wmem(base + pos, data)
    else:
        first = cap - pos
        g.wmem(base + pos, data[:first])
        g.wmem(base, data[first:])


def shm_pop_tx(g: vq.GDB) -> list[tuple[int, int, bytes]]:
    """Drain all RTOS -> Linux TX ring frames from QEMU guest RAM."""
    out: list[tuple[int, int, bytes]] = []
    hdr = g.rmem(VA_SHM, 64)
    magic = struct.unpack_from("<I", hdr, 0)[0]
    if magic != SHM_MAGIC:
        return out
    tx_head, tx_tail, tx_cap = struct.unpack_from("<III", hdr, 40)
    if tx_cap != TX_RING_CAP:
        return out
    pos = tx_tail
    while ring_used(tx_head, pos, tx_cap) >= 8:
        fh = ring_read_from_qemu(g, VA_SHM + TX_RING_OFF, tx_cap, pos, 8)
        mtype, mlen, handle = struct.unpack("<HHi", fh)
        pad = (mlen + 3) & ~3
        total = 8 + pad
        if ring_used(tx_head, pos, tx_cap) < total:
            break
        payload = ring_read_from_qemu(g, VA_SHM + TX_RING_OFF, tx_cap, (pos + 8) % tx_cap, mlen) if mlen else b""
        pos = (pos + total) % tx_cap
        out.append((mtype, handle, payload))
    if pos != tx_tail:
        g.wmem(VA_SHM + 44, struct.pack("<I", pos))
    return out


def shm_push_rx(g: vq.GDB, mtype: int, handle: int, payload: bytes) -> None:
    """Push one Linux -> RTOS RX ring frame into QEMU guest RAM."""
    hdr = g.rmem(VA_SHM, 80)
    rx_head, rx_tail, rx_cap = struct.unpack_from("<III", hdr, 56)
    assert rx_cap == RX_RING_CAP
    mlen = len(payload)
    pad = (mlen + 3) & ~3
    frame = struct.pack("<HHi", mtype, mlen, handle) + payload + (b"\x00" * (pad - mlen))
    ring_write_to_qemu(g, VA_SHM + RX_RING_OFF, rx_cap, rx_head, frame)
    new_head = (rx_head + len(frame)) % rx_cap
    g.wmem(VA_SHM + 56, struct.pack("<I", new_head))


def run_ssh_with_qemu_bridge(
    g: vq.GDB,
    pump_tick_fn,
    ssh_cmd: list[str],
    ssh_env: dict[str, str],
    stdin_bytes: bytes | None = None,
    cid: int = 0,
    timeout_s: float = 25.0,
    tx_capture: list[tuple[int, int, bytes]] | None = None,
) -> tuple[int, bytes, bytes]:
    """Run direct-wire v2.0 Python client (`S5WireClient`) over loopback TCP bridged into QEMU 0x87A00000 SHM!"""
    (void_env := ssh_env)
    del void_env
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", 0))
    port = ls.getsockname()[1]
    ls.listen(2)
    ls.setblocking(False)

    cmd_str = " ".join(ssh_cmd)
    res: dict[str, object] = {}

    def runner() -> None:
        try:
            with S5WireClient("127.0.0.1", port, password="lumixs5", timeout=timeout_s) as wc:
                rc, out, err = wc.exec_cmd(cmd_str, stdin_bytes=stdin_bytes)
                res["rc"] = rc
                res["out"] = out
                res["err"] = err
        except Exception as exc:
            res["rc"] = 255
            res["out"] = b""
            res["err"] = str(exc).encode("utf-8")

    th = threading.Thread(target=runner, daemon=True)
    th.start()

    cli: socket.socket | None = None
    dl = time.monotonic() + timeout_s
    closed_sent = False

    try:
        while th.is_alive() and time.monotonic() < dl:
            if cli is None:
                r, _, _ = select.select([ls], [], [], 0.01)
                if r:
                    cli, addr = ls.accept()
                    cli.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    cli.setblocking(False)
                    aev = struct.pack("<IIHH", 0, 0x0236A8C0, addr[1], 0)
                    shm_push_rx(g, MSG_ACCEPT_EV, cid, aev)
                    pump_tick_fn()
            if cli is not None:
                # 1. Read incoming TCP bytes from S5WireClient -> QEMU RX ring
                r, _, _ = select.select([cli], [], [], 0.002)
                if r:
                    try:
                        chunk = cli.recv(4096)
                    except BlockingIOError:
                        chunk = None
                    except ConnectionResetError:
                        chunk = b""
                    if chunk == b"":
                        if not closed_sent:
                            shm_push_rx(g, MSG_CONN_CLOSED, cid, struct.pack("<i", 0))
                            closed_sent = True
                        cli.close()
                        cli = None
                    elif chunk:
                        shm_push_rx(g, MSG_RECV_DATA, cid, chunk)
                # 2. Pump real ARMv7 Cortex-A7 s5_ui_on_poll_tick() -> s5_net_poll() -> s5_ssh_core!
                pump_tick_fn()
                # 3. Drain QEMU TX ring -> send back to S5WireClient!
                for mtype, hnd, pay in shm_pop_tx(g):
                    if tx_capture is not None:
                        tx_capture.append((mtype, hnd, pay))
                    if mtype == MSG_SEND_DATA and hnd == cid and cli is not None:
                        cli.sendall(pay)
                    elif mtype == MSG_CLOSE_CONN and hnd == cid and cli is not None:
                        cli.close()
                        cli = None
                    elif mtype == MSG_C3_EXEC_REQ:
                        # Simulated CPU3 Linux /bin/bash -c bridge for c3_sh E2E test
                        shm_push_rx(g, MSG_C3_EXEC_OUT, hnd, b"c3_echo:" + pay + b"\n")
                        shm_push_rx(g, MSG_C3_EXEC_DON, hnd, struct.pack("<i", 0))
            else:
                time.sleep(0.005)

        if not closed_sent and cli is not None:
            shm_push_rx(g, MSG_CONN_CLOSED, cid, struct.pack("<i", 0))
            closed_sent = True
        for _ in range(4):
            pump_tick_fn()
            for mtype, hnd, pay in shm_pop_tx(g):
                if tx_capture is not None:
                    tx_capture.append((mtype, hnd, pay))
        th.join(timeout=5.0)
    finally:
        if cli is not None:
            cli.close()
        ls.close()

    assert "rc" in res, "S5WireClient timed out!"
    return int(res["rc"]), bytes(res["out"]), bytes(res["err"])


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for s5_net + Core Debug SSH"))
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    netssh_bin = args.mods_dir / "netssh.s5p"
    lut17_bin = args.mods_dir / "lut17.s5p"
    vpatch_bin = args.mods_dir / "v_patch.s5p"
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    poll_tick_addr = int(exp["s5_ui_on_poll_tick"], 16)

    dl_fixture = bytes(((i * 41 + 7) & 0xFF) for i in range(4096))
    up_fixture = bytes(((i * 73 + 91) & 0xFF) for i in range(4096))
    up_crc = zlib.crc32(up_fixture) & 0xFFFFFFFF

    with tempfile.TemporaryDirectory(prefix="s5-netssh-qemu-") as td:
        td_path = Path(td)
        ssh_env: dict[str, str] = {}

        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        loads = [
            (unpack_dir / "03_program.bin",   0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        # ======================================================================
        # Run A: Standalone netssh.s5p Plugin (default OFF -> 0 overhead)
        # ======================================================================
        sd: dict[str, bytes] = {
            "A:\\S5_DK.BIN":         mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":    b"netssh.s5p\n",
            "A:\\MODS\\netssh.s5p":  netssh_bin.read_bytes(),
            "A:\\S5_UD_A.BIN":       vq.make_debug_kv_bytes(1),
            "A:\\TESTDL.BIN":        dl_fixture,
            "A:\\SSH.CFG":           b"pass=lumixs5\n",  # Deterministic auth token override for QEMU regression
        }

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_netssh") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            # Map 0x70029000..0x70029FFF? On -M none, 0x70029CF4 is RAM inside 3G!
            g.wmem(VA_WARM_FLAG, b"\x01")
            # Seed AON crash telemetry registers (0x7C0151F4 flags/DFSR, 0x7C015200 Fault PC)
            g.wmem(0x7C0151F4, struct.pack("<I", 0x00001234))
            g.wmem(0x7C015200, struct.pack("<I", 0x0655AA00))
            # Seed CPU3 Stage-1 s5ldr ready state (0x879FFFF8=0 IDLE, 0x879FFFFC="C3LD")
            g.wmem(VA_C3_STATUS, struct.pack("<iI", 0, C3_MAGIC))
            # Pre-fill 0x87A00000 SHM header with sentinel 0xA5 to prove 0 touches when disabled!
            g.wmem(VA_SHM, b"\xA5" * 256)

            vg = vq.OpenVGCanvas(960, 640)
            h, _c, canvas = vq.make_hle(sd, vg)

            icc_ops: list[tuple[int, int, int]] = []
            c3_boots: list[tuple[int, int, int]] = []
            sae_verified: list[tuple[int, int, int]] = []
            reboot_hits = [0]
            mt6630_ops: list[tuple] = []
            g.wmem(0x0C11BC5C, struct.pack("<I", 0))
            g.wmem(0x7C30A610, struct.pack("<I", 0xFF))
            g.wmem(0x7C30AB44, struct.pack("<II", 0, 0))

            def _phys_to_qemu_va(pa: int) -> int:
                return (pa - 0x80000000) if (0x80000000 <= pa < 0xC0000000) else pa

            def _is_safe_c3_dram(pa: int, sz: int) -> bool:
                if sz == 0 or (pa & 3) != 0:
                    return False
                end = pa + sz
                if end <= pa or end > 0x100000000:
                    return False
                return (
                    (0x87A00000 <= pa and end <= 0x87EE7000)
                    or (0x88A67000 <= pa and end <= 0xC0000000)
                    or (0xC0000000 <= pa and end <= 0xFFFE0000)
                )

            def _check_staged_sae(g_in: vq.GDB) -> None:
                sae_phys, sae_sz, sae_crc = struct.unpack("<III", g_in.rmem(VA_SHM + ASSET_SAE_OFF, 12))
                if sae_sz == 0:
                    return
                assert _is_safe_c3_dram(sae_phys, sae_sz), f"Unsafe s5_sae.ko phys=0x{sae_phys:08X} sz={sae_sz}"
                sae_raw = g_in.rmem(_phys_to_qemu_va(sae_phys), sae_sz)
                assert sae_raw[:4] == b"\x7fELF", "Staged s5_sae.ko missing ELF magic!"
                got_crc = zlib.crc32(sae_raw) & 0xFFFFFFFF
                assert got_crc == sae_crc, f"Staged s5_sae.ko CRC32 mismatch: 0x{got_crc:08X} != 0x{sae_crc:08X}"
                sae_verified.append((sae_phys, sae_sz, sae_crc))

            def hle_icc_write(g_in: vq.GDB) -> None:
                ch = g_in.rreg(0)
                buf_va = g_in.rreg(1)
                blen = g_in.rreg(2)
                raw = g_in.rmem(buf_va, min(blen, 32))
                if ch == C3_ICC_CH:
                    assert blen == 16, f"Expected 16B S5Cpu3BootMsg on 0xC002, got {blen}B"
                    magic, phys_addr, size, crc32 = struct.unpack("<IIII", raw[:16])
                    assert magic == C3_MAGIC, f"Bad S5Cpu3BootMsg magic 0x{magic:08X}"
                    assert 52 <= size <= 2 * 1024 * 1024 and _is_safe_c3_dram(phys_addr, size), (
                        f"S5Cpu3BootMsg unsafe DRAM range: phys=0x{phys_addr:08X} size={size}"
                    )
                    elf_raw = g_in.rmem(_phys_to_qemu_va(phys_addr), size)
                    assert elf_raw[:4] == b"\x7fELF" and elf_raw[4:6] == b"\x01\x01", "CPU3 Stage-2 payload not ELF32 LE!"
                    assert struct.unpack_from("<HH", elf_raw, 16) == (2, 40), "CPU3 Stage-2 not ET_EXEC EM_ARM!"
                    assert struct.unpack_from("<I", elf_raw, 36)[0] == 0x05000200, "CPU3 Stage-2 bad ARM e_flags!"
                    got_crc = zlib.crc32(elf_raw) & 0xFFFFFFFF
                    assert got_crc == crc32, f"CPU3 Stage-2 CRC32 mismatch: 0x{got_crc:08X} != 0x{crc32:08X}"
                    g_in.wmem(VA_C3_STATUS, struct.pack("<i", 1))  # S5_C3_ST_RUNNING
                    c3_boots.append((phys_addr, size, crc32))
                    _check_staged_sae(g_in)
                    g_in.wreg(0, blen)
                    return
                assert ch == NET_ICC_CH, f"Unexpected ICC channel 0x{ch:04X} (expected 0xC002 or 0xC003)"
                magic = struct.unpack_from("<I", raw, 0)[0] if len(raw) >= 4 else 0
                op = struct.unpack_from("<I", raw, 4)[0] if len(raw) >= 8 else 0
                icc_ops.append((ch, op, blen))
                if magic == SHM_MAGIC and op == ICC_ENABLE and not sae_verified:
                    _check_staged_sae(g_in)
                elif magic == SHM_MAGIC and op == ICC_DISABLE:
                    # Simulate s5netd graceful exit -> s5ldr reaps child & resets status to IDLE (0)
                    g_in.wmem(VA_SHM + 12, struct.pack("<I", 0))
                    g_in.wmem(VA_C3_STATUS, struct.pack("<i", 0))
                g_in.wreg(0, blen)

            def hle_hw_reboot(g_in: vq.GDB) -> None:
                reboot_hits[0] += 1
                g_in.wreg(0, 0)

            def hle_pmic_gpio(g_in: vq.GDB) -> None:
                mt6630_ops.append(("gpio", g_in.rreg(0), g_in.rreg(1)))
                g_in.wreg(0, 0)

            def hle_wlan_pwr(g_in: vq.GDB) -> None:
                mt6630_ops.append(("pwr", g_in.rreg(0)))
                g_in.wreg(0, 0)

            h[VA_ICC_WRITE] = hle_icc_write
            h[VA_HW_REBOOT] = hle_hw_reboot
            h[0x06549C14]   = hle_pmic_gpio
            h[0x06745B84]   = hle_wlan_pwr
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, 0x06475E66]:
                g.bp(a)

            def key(b0: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            tick_ms_box = [1000]
            g.wmem(0x08AB6394, struct.pack("<I", tick_ms_box[0]))

            def pump_tick() -> None:
                if reboot_hits[0] > 0:
                    return
                tick_ms_box[0] += 20
                g.wmem(0x08AB6394, struct.pack("<I", tick_ms_box[0]))
                vq.run_thumb(g, poll_tick_addr, 0x0A002FF0, {RET_TRAP}, h, r0=20, lr=RET_TRAP)
                vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)

            # ------------------------------------------------------------------
            # Test 1: Boot netssh.s5p (Default OFF) -> Strict Zero-Overhead Check
            # ------------------------------------------------------------------
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)  # flush deferred S5_DK.LOG
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "netssh.s5p", f"Expected netssh.s5p loaded, got: {led}"
            netssh_rec = led["records"][0]

            for _ in range(10):
                pump_tick()
            assert len(icc_ops) == 0 and len(c3_boots) == 0, f"Expected 0 ICC writes while disabled, got icc={icc_ops} c3={c3_boots}"
            assert g.rmem(VA_SHM, 256) == b"\xA5" * 256, "SHM 0x87A00000 was touched while disabled!"

            # Open Luminol UI -> render OFF screenshot
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            vg_pre = canvas.snapshot_vg_state()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak on netssh.s5p OFF UI!"
            canvas.save_png(DEVKIT_ROOT / "out" / "netssh_ui_off.png")
            print(f"[PASS] QEMU Test 1 (Zero-Overhead Disabled): netssh.s5p payload={netssh_rec['payload_size']} B bss={netssh_rec['bss_size']} B, 0 ICC kicks, 0x87A00000 untouched -> out/netssh_ui_off.png")

            # ------------------------------------------------------------------
            # Test 2: Enable netssh.s5p via UI toggle (item 0: CENTER) -> Wire v2.0 `get_file`
            # ------------------------------------------------------------------
            key(0)
            key(0x00000010); key(0)  # Toggle Debug SSH (Plain) OFF -> ON
            pump_tick()
            assert len(c3_boots) >= 1, f"Missing CPU3 Stage-2 launch doorbell on 0xC002: c3_boots={c3_boots}"
            assert struct.unpack("<i", g.rmem(VA_C3_STATUS, 4))[0] == 1, "Expected s5ldr status=1 (RUNNING) after 0xC002 boot!"
            if not sae_verified:
                _check_staged_sae(g)
            assert len(sae_verified) >= 1, "Expected S5NetShmHdr.asset_sae_size > 0 & valid s5_sae.ko in DRAM!"
            assert any(ch == NET_ICC_CH and op == ICC_ENABLE for ch, op, _ in icc_ops), f"Missing ICC_ENABLE on 0xC003: {icc_ops}"

            # Drain LISTEN_REQ(port=2222) from TX ring & simulate Linux s5netd online on 192.168.54.1
            tx_frames = shm_pop_tx(g)
            assert any(mt == MSG_LISTEN_REQ and struct.unpack_from("<H", p, 0)[0] == 2222 for mt, _, p in tx_frames), \
                f"Missing LISTEN_REQ(2222): {tx_frames}"
            # Simulate Linux s5netd marking linux_ready=1, wifi_up=1, ipv4=192.168.54.1 ("wlan0")
            g.wmem(VA_SHM + 12, struct.pack("<III", 1, 1, 0x0136A8C0) + b"wlan0\x00" + b"\x00" * 10)
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            canvas.save_png(DEVKIT_ROOT / "out" / "netssh_ui_on.png")

            rc0, out0, err0 = run_ssh_with_qemu_bridge(g, pump_tick, [r"get_file A:\S5_DK.LOG"], ssh_env, cid=0)
            assert rc0 == 0 and out0.startswith(b"S5_CORE_V3_UI_OK\n"), f"get_file S5_DK.LOG failed: rc={rc0} out={out0!r} err={err0!r}"
            assert b"rst=00001234 fpc=0655AA00" in out0, f"S5_DK.LOG missing AON crash telemetry: {out0!r}"

            rc1, out1, err1 = run_ssh_with_qemu_bridge(g, pump_tick, [r"get_file A:\TESTDL.BIN"], ssh_env, cid=1)
            assert rc1 == 0 and out1 == dl_fixture, f"get_file TESTDL.BIN failed: rc={rc1} len={len(out1)} err={err1!r}"
            print(f"[PASS] QEMU Test 2 (Live Wire v2.0 -> Cortex-A7 get_file): A:\\S5_DK.LOG ({len(out0)} B) & A:\\TESTDL.BIN (4,096 B) bit-exact! UI -> out/netssh_ui_on.png")

            # ------------------------------------------------------------------
            # Test 3: Live Wire v2.0 `send_file A:\MODS\PUSH.S5P` (4,096 binary bytes)
            # ------------------------------------------------------------------
            rc2, out2, err2 = run_ssh_with_qemu_bridge(
                g, pump_tick, [r"send_file A:\MODS\PUSH.S5P"], ssh_env, stdin_bytes=up_fixture, cid=2
            )
            assert rc2 == 0 and f"0x{up_crc:08X}".encode() in out2, f"send_file failed: rc={rc2} out={out2!r} err={err2!r}"
            assert sd.get("A:\\MODS\\PUSH.S5P") == up_fixture, "Uploaded SD file mismatch!"
            print(f"[PASS] QEMU Test 3 (Live Wire v2.0 -> Cortex-A7 send_file): 4,096 B written to SD, CRC32=0x{up_crc:08X} bit-exact!")

            # ------------------------------------------------------------------
            # Test 4: FAT32 8.3 Violation Reject over Live Wire v2.0
            # ------------------------------------------------------------------
            rc3, _out3, err3 = run_ssh_with_qemu_bridge(
                g, pump_tick, [r"get_file A:\ILLEGAL_LONG_NAME.CUBE"], ssh_env, cid=3
            )
            assert rc3 != 0, f"Expected non-zero rc for illegal 8.3 path, got {rc3}"
            print(f"[PASS] QEMU Test 4 (FAT32 8.3 Reject over Live Wire v2.0): rc={rc3} cleanly rejected")

            # ------------------------------------------------------------------
            # Test 4B: Extended Camera, Memory Read/Dump, Firewall-Guarded Patch/Undo, Log & SHA-256
            # ------------------------------------------------------------------
            # Seed realistic DC-S5 camera state in QEMU RAM
            g.wmem(0x08AA047A, struct.pack("<HBBBBB", 2026, 11, 30, 12, 30, 45))
            g.wmem(0x08CC1864, bytes([11]))   # V-Log
            g.wmem(0x08CC576A, bytes([2, 1, 0]))  # lut_slot=2, va_lcd=1, va_hdmi=0
            g.wmem(0x08CC59EC, bytes([0]))    # 59.94Hz NTSC
            g.wmem(0x08E21132, struct.pack("<H", 670))  # Single drive dial
            g.wmem(0x08A749BE, bytes([4]))    # update menu enabled
            g.wmem(0x062A9200, struct.pack("<H", 782))       # raw 10-bit battery SAR ADC (0..1023)
            g.wmem(0x062BF004, struct.pack("<I", 12345))     # shutter count
            g.wmem(0x08AA96F4, bytes([1]))                   # lens_ff
            g.wmem(0x08AB18AB, bytes([1]))                   # high_cap
            g.wmem(0x08AF57C8 + 0x08, struct.pack("<I", 124903424))  # SD card0 sectors
            g.wmem(0x08AF57C8 + 0xE8, struct.pack("<I", 0x00000003)) # SD card0 speed_mode
            mem_fix = bytes((i * 29 + 7) & 0xFF for i in range(2048))
            g.wmem(0x08D10000, mem_fix)

            # 1) cam_info & cam_set + FS v2 stat/rm
            r_ci, o_ci, e_ci = run_ssh_with_qemu_bridge(g, pump_tick, ["cam_info"], ssh_env, cid=0)
            assert (
                r_ci == 0
                and b"2026-11-30 12:30:45" in o_ci
                and b"V-Log" in o_ci
                and b"Single" in o_ci
                and b"battery_adc : 782" in o_ci
                and b"shutter_cnt : 12345" in o_ci
                and b"lens_ff=1 high_cap=1" in o_ci
                and b"sectors=124903424 speed_mode=0x00000003" in o_ci
            ), f"cam_info: {r_ci} {o_ci!r} {e_ci!r}"
            r_cs, o_cs, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["cam_set photo_style 7"], ssh_env, cid=1)
            assert r_cs == 0 and b"11 -> 7" in o_cs and g.rmem(0x08CC1864, 1) == b"\x07", f"cam_set: {r_cs} {o_cs!r}"
            # FS v2: stat file (64-bit raw fstat), stat dir, guarded rm MC801E.UPD, rm real file
            r_sf, o_sf, e_sf = run_ssh_with_qemu_bridge(g, pump_tick, [r"stat A:\MODS\PUSH.S5P"], ssh_env, cid=2)
            assert r_sf == 0 and b"type=file size_hi=0x00000000 size_lo=4096" in o_sf, f"stat file: {r_sf} {o_sf!r} {e_sf!r}"
            r_sd, o_sd, e_sd = run_ssh_with_qemu_bridge(g, pump_tick, [r"stat A:\MODS"], ssh_env, cid=3)
            assert r_sd == 0 and b"type=dir" in o_sd, f"stat dir: {r_sd} {o_sd!r} {e_sd!r}"
            r_rm_blk, _, _ = run_ssh_with_qemu_bridge(g, pump_tick, [r"rm A:\MC801E.UPD"], ssh_env, cid=0)
            assert r_rm_blk != 0, "rm A:\\MC801E.UPD MUST be blocked!"
            r_rm, o_rm, e_rm = run_ssh_with_qemu_bridge(g, pump_tick, [r"rm A:\MODS\PUSH.S5P"], ssh_env, cid=1)
            assert r_rm == 0 and b"OK removed A:\\MODS\\PUSH.S5P" in o_rm and "A:\\MODS\\PUSH.S5P" not in sd, f"rm: {r_rm} {o_rm!r} {e_rm!r}"
            r_sf2, _, _ = run_ssh_with_qemu_bridge(g, pump_tick, [r"stat A:\MODS\PUSH.S5P"], ssh_env, cid=2)
            assert r_sf2 != 0, "stat after rm MUST report not found!"

            # 2) mem_read, peek, raw binary mem_dump (2048 B bit-exact)
            r_mr, o_mr, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_read 0x08D10000 32"], ssh_env, cid=2)
            assert r_mr == 0 and b"08D10000: 07 24 41" in o_mr, f"mem_read: {r_mr} {o_mr!r}"
            ver_u16 = struct.unpack("<H", g.rmem(0x063B0000, 2))[0]
            r_pk, o_pk, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["peek 0x063B0000 16"], ssh_env, cid=3)
            assert r_pk == 0 and f"0x{ver_u16:04X}".encode() in o_pk, f"peek: {r_pk} {o_pk!r}"
            r_md, o_md, e_md = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_dump 0x08D10000 2048"], ssh_env, cid=0)
            assert r_md == 0 and o_md == mem_fix, f"mem_dump mismatch: rc={r_md} len={len(o_md)} err={e_md!r}"

            # 3) Firewall-guarded live patch, poke, patch_list, patch_undo + Redline rejection!
            r_p1, o_p1, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["patch 0x08D10000 DEADBEEF"], ssh_env, cid=1)
            assert r_p1 == 0 and b"OK patch #1" in o_p1 and g.rmem(0x08D10000, 4) == b"\xDE\xAD\xBE\xEF", f"patch: {r_p1} {o_p1!r}"
            r_p2, o_p2, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["poke 0x08D10010 32 0x12345678"], ssh_env, cid=2)
            assert r_p2 == 0 and b"OK patch #2" in o_p2 and g.rmem(0x08D10010, 4) == b"\x78\x56\x34\x12", f"poke: {r_p2} {o_p2!r}"
            r_pl, o_pl, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["patch_list"], ssh_env, cid=3)
            assert r_pl == 0 and b"#1 0x08D10000" in o_pl and b"#2 0x08D10010" in o_pl, f"patch_list: {r_pl} {o_pl!r}"
            # Redline firewall checks: Safe-Updater gate Low-VA, High-VA alias bypass, and live s5_net SHM!
            gate_orig = g.rmem(0x070F8000, 4)
            r_blk1, _, e_blk1 = run_ssh_with_qemu_bridge(g, pump_tick, ["patch 0x070F8000 00BF"], ssh_env, cid=0)
            assert r_blk1 != 0 and b"redline firewall" in e_blk1 and g.rmem(0x070F8000, 4) == gate_orig, f"Low-VA redline failed: {r_blk1} {e_blk1!r}"
            r_blk2, _, e_blk2 = run_ssh_with_qemu_bridge(g, pump_tick, ["patch 0x870F8000 00BF"], ssh_env, cid=1)
            assert r_blk2 != 0 and b"redline firewall" in e_blk2, f"High-VA alias redline failed: {r_blk2} {e_blk2!r}"
            r_blk3, _, e_blk3 = run_ssh_with_qemu_bridge(g, pump_tick, ["patch 0x87A00000 0000"], ssh_env, cid=2)
            assert r_blk3 != 0 and b"shared-memory" in e_blk3, f"SHM guard failed: {r_blk3} {e_blk3!r}"
            # Undo all patches and verify byte-exact restoration
            r_un, o_un, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["patch_undo all"], ssh_env, cid=3)
            assert r_un == 0 and b"restored 2" in o_un and g.rmem(0x08D10000, 2048) == mem_fix, f"patch_undo: {r_un} {o_un!r}"

            # 4) Persistent ring log (`log`), unified SD log (`log_file dk`), legacy per-plugin reject, Debug-OFF gate, `crc32`, `toast`, `status`
            r_lg, o_lg, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["log"], ssh_env, cid=0)
            assert r_lg == 0 and b"[netssh] plugin ready" in o_lg, f"log: {r_lg} {o_lg!r}"
            r_lf, o_lf, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["log_file dk"], ssh_env, cid=1)
            assert r_lf == 0 and o_lf.startswith(b"S5_CORE_V3_UI_OK\n"), f"log_file: {r_lf} {o_lf!r}"
            r_lfb, _, e_lfb = run_ssh_with_qemu_bridge(g, pump_tick, ["log_file ui"], ssh_env, cid=1)
            assert r_lfb != 0 and b"unified in S5_DK.LOG" in e_lfb, f"expected legacy log_file ui reject: {r_lfb} {e_lfb!r}"
            assert "s5_log_set_enabled" in exp, "Missing s5_log_set_enabled export in mod_manifest.json!"
            vq.run_thumb(g, int(exp["s5_log_set_enabled"], 16), 0x0A002FF0, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            for cmd_off in ("log", "log_file dk", "log_clear"):
                r_off, _, e_off = run_ssh_with_qemu_bridge(g, pump_tick, [cmd_off], ssh_env, cid=0)
                assert r_off != 0 and b"debug log disabled" in e_off, f"{cmd_off} should fail when OFF: {r_off} {e_off!r}"
            vq.run_thumb(g, int(exp["s5_log_set_enabled"], 16), 0x0A002FF0, {RET_TRAP}, h, r0=1, lr=RET_TRAP)
            exp_dl_crc = f"0x{zlib.crc32(dl_fixture) & 0xFFFFFFFF:08X}".encode()
            r_sh, o_sh, _ = run_ssh_with_qemu_bridge(g, pump_tick, [r"crc32 A:\TESTDL.BIN"], ssh_env, cid=2)
            assert r_sh == 0 and exp_dl_crc in o_sh and b"size=4096" in o_sh, f"crc32: {r_sh} {o_sh!r}"
            r_ts, o_ts, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["toast SSH_OK"], ssh_env, cid=3)
            assert r_ts == 0 and b"OK toast" in o_ts, f"toast: {r_ts} {o_ts!r}"
            r_st, o_st, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["status"], ssh_env, cid=0)
            assert r_st == 0 and b"192.168.54.1" in o_st and b"devkit:" in o_st, f"status: {r_st} {o_st!r}"
            print("[PASS] QEMU Test 4B (Extended SSH Commands): cam_info/cam_set + mem_read/peek/mem_dump(2KB) + patch/poke/undo + 68-Redline/Alias/SHM Firewall + log/log_file/crc32/toast/status ALL PASS!")

            # ------------------------------------------------------------------
            # Test 4C: Fast Remote Debug Suite (trace_add/read/del, mem_find, mem_snap/diff, watch, call, bootguard, mem_map)
            # ------------------------------------------------------------------
            # Seed a clean 10-byte Thumb-2 test function in non-redline 05_postboot1 tail @ 0x076E0000:
            #   push.w {r4, lr}  (2d e9 10 40)
            #   adds   r0, r0, r1 (40 18)
            #   pop.w  {r4, pc}  (bd e8 10 80)
            test_fn_addr = 0x076E0000
            test_fn_code = bytes([0x2D, 0xE9, 0x10, 0x40, 0x40, 0x18, 0xBD, 0xE8, 0x10, 0x80])
            g.wmem(test_fn_addr, test_fn_code)

            # 1) Live Thumb-2 RPC (`call`) + blocked destructive addr guard
            r_c1, o_c1, e_c1 = run_ssh_with_qemu_bridge(g, pump_tick, [f"call 0x{test_fn_addr:08X} 0x100 0x234"], ssh_env, cid=1)
            assert r_c1 == 0 and b"r0=0x00000334 (820)" in o_c1, f"call failed: {r_c1} {o_c1!r} {e_c1!r}"
            r_cb, _, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["call 0x06878F74"], ssh_env, cid=2)
            assert r_cb != 0, "Expected destructive call 0x06878F74 to be blocked"

            # 2) Dynamic zero-recompile function tracer (`trace_add` -> live call -> `trace_read` -> `trace_del`)
            r_ta, o_ta, e_ta = run_ssh_with_qemu_bridge(g, pump_tick, [f"trace_add 0x{test_fn_addr:08X} inline"], ssh_env, cid=3)
            assert r_ta == 0 and b"OK trace #1" in o_ta, f"trace_add failed: {r_ta} {o_ta!r} {e_ta!r}"
            r_tb1, _, e_tb1 = run_ssh_with_qemu_bridge(g, pump_tick, ["trace_add 0x070F8000 inline"], ssh_env, cid=0)
            assert r_tb1 != 0 and b"redline" in e_tb1, f"trace redline guard failed: {r_tb1} {e_tb1!r}"
            r_tb2, _, e_tb2 = run_ssh_with_qemu_bridge(g, pump_tick, ["trace_add 0x07100000 inline"], ssh_env, cid=1)
            assert r_tb2 != 0 and b"recursion" in e_tb2, f"trace recursion guard failed: {r_tb2} {e_tb2!r}"
            # Invoke hooked function via `call` -> trampoline must capture r0, r1, ret AND return exact 0x334!
            r_c2, o_c2, e_c2 = run_ssh_with_qemu_bridge(g, pump_tick, [f"call 0x{test_fn_addr:08X} 0x100 0x234"], ssh_env, cid=2)
            assert r_c2 == 0 and b"r0=0x00000334 (820)" in o_c2, f"hooked call failed: {r_c2} {o_c2!r} {e_c2!r}"
            r_tr, o_tr, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["trace_read --clear"], ssh_env, cid=3)
            assert r_tr == 0 and b"r0=0x00000100, r1=0x00000234" in o_tr and b"-> 0x00000334" in o_tr, f"trace_read: {r_tr} {o_tr!r}"
            r_td, o_td, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["trace_del all"], ssh_env, cid=0)
            assert r_td == 0 and b"removed 1" in o_td and g.rmem(test_fn_addr, len(test_fn_code)) == test_fn_code, f"trace_del restore failed: {r_td} {o_td!r}"

            # 2b) Upgraded debugger tracer: Thumb-2 backtrace + dual pointer/fixed memory dump
            g.wmem(0x08D10200, bytes([0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88]))
            r_ta2, o_ta2, e_ta2 = run_ssh_with_qemu_bridge(
                g, pump_tick, [f"trace_add 0x{test_fn_addr:08X} inline bt=8 dump=r0:8,0x08D10200:8"], ssh_env, cid=1
            )
            assert r_ta2 == 0 and b"OK trace #" in o_ta2 and b"bt=8" in o_ta2 and b"dump=2" in o_ta2, (
                f"trace_add bt+dump failed: {r_ta2} {o_ta2!r} {e_ta2!r}"
            )
            r_c3, o_c3, e_c3 = run_ssh_with_qemu_bridge(
                g, pump_tick, [f"call 0x{test_fn_addr:08X} 0x08D10200 0x00000004"], ssh_env, cid=2
            )
            assert r_c3 == 0 and b"r0=0x08D10204" in o_c3, f"bt+dump hooked call failed: {r_c3} {o_c3!r} {e_c3!r}"
            r_tr2, o_tr2, e_tr2 = run_ssh_with_qemu_bridge(g, pump_tick, ["trace_read --clear"], ssh_env, cid=3)
            assert r_tr2 == 0 and b"cpu=" in o_tr2 and b"sp=0x" in o_tr2 and b"bt: 0x" in o_tr2, (
                f"trace_read bt missing: {r_tr2} {o_tr2!r} {e_tr2!r}"
            )
            assert b"d0[0x08D10200]: 11 22 33 44 55 66 77 88" in o_tr2, f"trace_read d0 missing: {o_tr2!r}"
            assert b"d1[0x08D10200]: 11 22 33 44 55 66 77 88" in o_tr2, f"trace_read d1 missing: {o_tr2!r}"
            r_td2, o_td2, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["trace_del all"], ssh_env, cid=0)
            assert r_td2 == 0 and b"removed 1" in o_td2 and g.rmem(test_fn_addr, len(test_fn_code)) == test_fn_code, (
                f"trace_del2 restore failed: {r_td2} {o_td2!r}"
            )

            # 3) On-camera pattern scanner (`mem_find` ASCII + hex)
            g.wmem(0x08D10200, b"LUMIX_DBG_OK\xCA\xFE\xBA\xBE")
            r_f1, o_f1, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_find 0x08D10000 4096 str:LUMIX_DBG_OK"], ssh_env, cid=1)
            assert r_f1 == 0 and b"0x08D10200" in o_f1, f"mem_find str: {r_f1} {o_f1!r}"
            r_f2, o_f2, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_find 0x08D10000 4096 CAFEBABE"], ssh_env, cid=2)
            assert r_f2 == 0 and b"0x08D1020C" in o_f2, f"mem_find hex: {r_f2} {o_f2!r}"

            # 4) Cheat-Engine RAM snapshot + iterative diff (`mem_snap` / `mem_diff --update`)
            r_sn, o_sn, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_snap 0x08CC1800 256"], ssh_env, cid=3)
            assert r_sn == 0 and b"OK snapshot" in o_sn, f"mem_snap: {r_sn} {o_sn!r}"
            g.wmem(0x08CC1864, bytes([14]))  # mutate photo_style 7 -> 14 (0x0E)
            r_df1, o_df1, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_diff --update"], ssh_env, cid=0)
            assert r_df1 == 0 and b"0x08CC1864" in o_df1 and b"0x07 -> 0x0E" in o_df1 and b"diff bytes: 1" in o_df1, f"mem_diff1: {r_df1} {o_df1!r}"
            r_df2, o_df2, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_diff"], ssh_env, cid=1)
            assert r_df2 == 0 and b"diff bytes: 0" in o_df2, f"mem_diff2: {r_df2} {o_df2!r}"

            # 5) Memory watchpoint (`watch_add` / `watch_read` / `watch_del`) + `bootguard` + `mem_map`
            r_wa, o_wa, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["watch_add 0x08CC1864 8"], ssh_env, cid=2)
            assert r_wa == 0 and b"OK watch #1" in o_wa, f"watch_add: {r_wa} {o_wa!r}"
            g.wmem(0x08CC1864, bytes([9]))
            r_wr, o_wr, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["watch_read --clear"], ssh_env, cid=3)
            assert r_wr == 0 and b"0x0000000E -> 0x00000009" in o_wr, f"watch_read: {r_wr} {o_wr!r}"
            r_wd, o_wd, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["watch_del all"], ssh_env, cid=0)
            assert r_wd == 0 and b"removed 1" in o_wd, f"watch_del: {r_wd} {o_wd!r}"
            r_bg, o_bg, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bootguard"], ssh_env, cid=1)
            assert r_bg == 0 and b"0x47423553" in o_bg and b"rst=0x00001234 fpc=0x0655AA00" in o_bg, f"bootguard: {r_bg} {o_bg!r}"
            r_mm, o_mm, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mem_map"], ssh_env, cid=2)
            assert r_mm == 0 and b"0x87A00000" in o_mm, f"mem_map: {r_mm} {o_mm!r}"
            print("[PASS] QEMU Test 4C (Fast Remote Debug): live trace_add/read/del + call RPC + mem_find(str/hex) + mem_snap/diff + watch + bootguard/mem_map ALL PASS!")

            # ------------------------------------------------------------------
            # Test 4D: Plan A Zero-Copy Pool + UDP Datagram Layer (KCP-Ready!) via `udp_echo`
            # ------------------------------------------------------------------
            # Also confirm 384 KiB ZC SHM region (0x87A20000) is protected by the SSH patch firewall!
            r_blk4, _, e_blk4 = run_ssh_with_qemu_bridge(g, pump_tick, ["patch 0x87A20000 0000"], ssh_env, cid=2)
            assert r_blk4 != 0 and b"shared-memory" in e_blk4, f"ZC SHM firewall failed: {r_blk4} {e_blk4!r}"

            r_uo, o_uo, e_uo = run_ssh_with_qemu_bridge(g, pump_tick, ["udp_echo 2223"], ssh_env, cid=3)
            assert r_uo == 0 and b"OK udp_echo listening on port 2223" in o_uo, f"udp_echo open: {r_uo} {o_uo!r} {e_uo!r}"

            # 1) Legacy ring UDP_RECV (11B) + 2) Plan A Zero-Copy RX slot #5 (1400B MTU written to High-VA 0x87A40000!)
            peer_ip_be = 0x0936A8C0
            peer_port  = 43210
            udp_p1 = b"KCP_PING_01"
            udp_p2 = bytes((i * 53 + 11) & 0xFF for i in range(1400))
            shm_push_rx(g, MSG_UDP_RECV, 0, struct.pack("<IHH", peer_ip_be, peer_port, 0) + udp_p1)

            # Write 1,400B payload directly into High-VA Uncached RX Pool slot #5 & mark INFLIGHT(2)
            rx_slot5_va = VA_SHM + ZC_RX_POOL_OFF + 5 * ZC_SLOT_SIZE
            g.wmem(rx_slot5_va, udp_p2)
            # zc_rx_owner[5] offset in S5NetShmHdr: 136 (after entropy[32]) + 8 (zc_tx/rx_pkts) + 64 (zc_tx_owner) + 5 = 213
            # Verify dynamically via offset: 16(hdr)+16(if)+32(rings)+32(diag+entropy_seq)+32(entropy)=128? Let's compute exact!
            # magic..ipv4_be=24, if_name=16 ->40; tx(16)+rx(16)=32->72; diag(8*4=32)->104; entropy(32)->136; zc_pkts(8)->144; zc_tx_owner(64)->208; zc_rx_owner[5]->213
            ZC_TX_OWNER_OFF = 144
            ZC_RX_OWNER_OFF = 208
            g.wmem(VA_SHM + ZC_RX_OWNER_OFF + 5, b"\x02")
            zc_rx_desc = struct.pack("<HHBBHII", 5, len(udp_p2), ZC_PROTO_UDP, 0, peer_port, peer_ip_be, 0)
            shm_push_rx(g, MSG_ZC_RX, 0, zc_rx_desc)

            pump_tick()
            tx_zc = [(t, h, p) for t, h, p in shm_pop_tx(g) if t == MSG_ZC_TX]
            assert len(tx_zc) == 2, f"Expected 2 Plan-A MSG_ZC_TX echo descriptors, got {len(tx_zc)}"
            # Verify RX slot #5 was auto-released back to FREE(0)
            assert g.rmem(VA_SHM + ZC_RX_OWNER_OFF + 5, 1) == b"\x00", "ZC RX slot #5 not auto-released!"
            for expected, (_t, hnd, raw) in zip((udp_p1, udp_p2), tx_zc):
                sid, dlen, proto, _fl, rport, rip, _rsv = struct.unpack("<HHBBHII", raw[:16])
                assert hnd == 0 and proto == ZC_PROTO_UDP and rip == peer_ip_be and rport == peer_port and dlen == len(expected)
                # Read payload from High-VA Uncached TX Pool (proving Low-VA Cached 0x07A2xxxx + dcache_clean -> 0x87A2xxxx!)
                got_pay = g.rmem(VA_SHM + ZC_TX_POOL_OFF + sid * ZC_SLOT_SIZE, dlen)
                assert got_pay == expected, f"ZC TX slot #{sid} payload mismatch!"
                assert g.rmem(VA_SHM + ZC_TX_OWNER_OFF + sid, 1) == b"\x02", f"ZC TX slot #{sid} not INFLIGHT!"
                # Simulate Linux freeing TX slot after sys_sendto()
                g.wmem(VA_SHM + ZC_TX_OWNER_OFF + sid, b"\x00")

            r_us, o_us, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["udp_echo status"], ssh_env, cid=0)
            assert r_us == 0 and b"pkts=2" in o_us and b"bytes=1411" in o_us, f"udp_echo status: {r_us} {o_us!r}"
            r_uc, o_uc, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["udp_echo off"], ssh_env, cid=1)
            assert r_uc == 0 and b"stopped" in o_uc, f"udp_echo off: {r_uc} {o_uc!r}"
            print("[PASS] QEMU Test 4D (Plan A Zero-Copy Pool + UDP/KCP): 11B/1400B MTU High-VA<->Low-VA ZC RX/TX bit-exact + auto-release + SHM firewall ALL PASS!")

            # ------------------------------------------------------------------
            # Test 4E: First-Class Bluetooth Layer (MT6630 Direct HCI + BLE/Classic Discovery + Adv)
            # ------------------------------------------------------------------
            r_bon, o_bon, e_bon = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_on"], ssh_env, cid=2)
            assert r_bon == 0 and b"OK bt_on" in o_bon, f"bt_on failed: {r_bon} {o_bon!r} {e_bon!r}"
            # Simulate CPU3 s5netd acknowledging /dev/stpbt ready with local BD_ADDR AA:BB:CC:11:22:33
            bt_st_pay = struct.pack("<BBBB6sBBiII", 1, 1, 1, 0, bytes([0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33]), 0, 0, 0, 5, 1)
            shm_push_rx(g, MSG_BT_STATUS, 0, bt_st_pay)
            pump_tick()
            r_bst, o_bst, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_status"], ssh_env, cid=3)
            assert r_bst == 0 and b"ready=1" in o_bst and b"AA:BB:CC:11:22:33" in o_bst, f"bt_status: {r_bst} {o_bst!r}"

            r_bsc, o_bsc, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_scan start dual"], ssh_env, cid=0)
            assert r_bsc == 0 and b"OK bt_scan started" in o_bsc, f"bt_scan start: {r_bsc} {o_bsc!r}"
            # Inject 2 discovered devices (1 BLE + 1 Classic BR/EDR) + 1 raw HCI Command Complete event
            adv1 = struct.pack("<6sBBbBBB32s31sB", bytes([0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC]), 1, 0, -48, 0, 3, 0,
                               b"iPhone-16-Pro".ljust(32, b"\x00"), b"\x02\x01\x06".ljust(31, b"\x00"), 0)
            adv2 = struct.pack("<6sBBbBBB32s31sB", bytes([0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01]), 0, 0x2F, -67, 1, 0, 0,
                               b"Sony-WH1000XM5".ljust(32, b"\x00"), b"".ljust(31, b"\x00"), 0)
            shm_push_rx(g, MSG_BT_ADV_EV, 0, adv1)
            shm_push_rx(g, MSG_BT_ADV_EV, 0, adv2)
            shm_push_rx(g, MSG_BT_HCI_RX, 0, bytes([0x04, 0x0E, 0x04, 0x01, 0x03, 0x0C, 0x00]))
            pump_tick()

            r_bls, o_bls, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_scan list"], ssh_env, cid=1)
            assert r_bls == 0 and b"12:34:56:78:9A:BC" in o_bls and b"iPhone-16-Pro" in o_bls and b"-48dBm" in o_bls, f"bt_scan list BLE: {r_bls} {o_bls!r}"
            assert b"DE:AD:BE:EF:00:01" in o_bls and b"[BR/EDR]" in o_bls and b"Sony-WH1000XM5" in o_bls, f"bt_scan list Classic: {r_bls} {o_bls!r}"

            r_badv, o_badv, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_adv start LumiMod-S5"], ssh_env, cid=2)
            assert r_badv == 0 and b"OK bt_adv started" in o_badv, f"bt_adv: {r_badv} {o_badv!r}"
            r_bhci, o_bhci, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_hci 01030C00"], ssh_env, cid=3)
            assert r_bhci == 0 and b"OK hci sent" in o_bhci, f"bt_hci: {r_bhci} {o_bhci!r}"
            r_blog, o_blog, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_hci_log --clear"], ssh_env, cid=0)
            assert r_blog == 0 and b"04 0E 04 01 03 0C 00" in o_blog, f"bt_hci_log: {r_blog} {o_blog!r}"
            r_boff, o_boff, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bt_off"], ssh_env, cid=1)
            assert r_boff == 0 and b"OK bt_off" in o_boff, f"bt_off: {r_boff} {o_boff!r}"
            print("[PASS] QEMU Test 4E (First-Class Bluetooth Layer): bt_on/status + BLE & Classic discovery + bt_adv + raw HCI tx/rx + bt_off ALL PASS!")

            # ------------------------------------------------------------------
            # Test 4F: PB3 Cave Firewall + Hot-Run / Mod Push / Unload / c3_sh / bench
            # ------------------------------------------------------------------
            # 1) PB3 cave & CPU3 loader & PB3 heap addresses MUST be blocked by patch firewall
            for bad_va in ("0x879F7900", "0x879FFFF8", "0x87A60000"):
                r_pb, _, e_pb = run_ssh_with_qemu_bridge(g, pump_tick, [f"patch {bad_va} 0000"], ssh_env, cid=2)
                assert r_pb != 0 and b"blocked:" in e_pb, f"PB3 firewall failed for {bad_va}: {r_pb} {e_pb!r}"

            # 2) mod_list baseline
            r_ml, o_ml, e_ml = run_ssh_with_qemu_bridge(g, pump_tick, ["mod_list"], ssh_env, cid=3)
            assert r_ml == 0 and b"arena=" in o_ml, f"mod_list: {r_ml} {o_ml!r} {e_ml!r}"

            # 3) mod_push with wraparound reloc (r_off = 0xFFFFFFFC) MUST be rejected cleanly
            bad_pay = b"\x00\xbf\x70\x47\x00\x00\x00\x00" + struct.pack("<I", 0xFFFFFFFC)
            bad_crc = zlib.crc32(bad_pay) & 0xFFFFFFFF
            bad_s5p = struct.pack("<IIIIIIII", 0x33503553, 3, 1, 8, 0, 1, bad_crc, 0) + bad_pay
            r_mpb, _, e_mpb = run_ssh_with_qemu_bridge(g, pump_tick, ["mod_push badreloc.s5p"], ssh_env, stdin_bytes=bad_s5p, cid=0)
            assert r_mpb != 0 and b"ERR" in e_mpb, f"mod_push wraparound reloc not rejected: {r_mpb} {e_mpb!r}"

            # 4) mod_push valid real lut17.s5p -> mod_list shows it -> mod_unload cleans it up
            lut17_bytes = lut17_bin.read_bytes()
            r_mp, o_mp, e_mp = run_ssh_with_qemu_bridge(g, pump_tick, ["mod_push lut17.s5p"], ssh_env, stdin_bytes=lut17_bytes, cid=1)
            assert r_mp == 0 and b"OK" in o_mp, f"mod_push lut17.s5p: {r_mp} {o_mp!r} {e_mp!r}"
            r_ml2, o_ml2, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["mod_list"], ssh_env, cid=2)
            assert r_ml2 == 0 and b"lut17.s5p" in o_ml2, f"mod_list after push: {r_ml2} {o_ml2!r}"
            r_mu, o_mu, e_mu = run_ssh_with_qemu_bridge(g, pump_tick, ["mod_unload lut17.s5p"], ssh_env, cid=3)
            assert r_mu == 0 and b"OK" in o_mu, f"mod_unload lut17.s5p: {r_mu} {o_mu!r} {e_mu!r}"

            # 5) hotrun: 4-byte Thumb-2 snippet (`movs r0, #42; bx lr` = 2a 20 70 47) -> returns rc=42
            hr_code = bytes([0x2A, 0x20, 0x70, 0x47])
            hr_crc = zlib.crc32(hr_code) & 0xFFFFFFFF
            hr_s5p = struct.pack("<IIIIIIII", 0x33503553, 3, 1, 4, 0, 0, hr_crc, 1) + hr_code
            r_hr, o_hr, e_hr = run_ssh_with_qemu_bridge(g, pump_tick, ["hotrun ping"], ssh_env, stdin_bytes=hr_s5p, cid=0)
            assert r_hr == 42, f"hotrun expected rc=42, got {r_hr} out={o_hr!r} err={e_hr!r}"

            # 6) c3_sh bridge over MSG_C3_EXEC_REQ/OUT/DONE
            r_c3, o_c3, e_c3 = run_ssh_with_qemu_bridge(g, pump_tick, ["c3_sh uname -a"], ssh_env, cid=1)
            assert r_c3 == 0 and b"c3_echo:uname -a" in o_c3, f"c3_sh: {r_c3} {o_c3!r} {e_c3!r}"

            # 7) Self-unload guard: netssh.s5p MUST refuse to unload/reload itself over Wire v2.0
            r_self, _, e_self = run_ssh_with_qemu_bridge(g, pump_tick, ["mod_unload netssh.s5p"], ssh_env, cid=1)
            assert r_self != 0 and b"cannot unload/reload active netssh.s5p" in e_self, f"self-unload guard failed: {r_self} {e_self!r}"

            # 8) CP14 Hardware Data Watchpoint (hwwp_add -> firewall checks -> live STR trap -> hwwp_read -> hwwp_del)
            r_hw_blk1, _, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["hwwp_add 0x00000010 4 w"], ssh_env, cid=2)
            assert r_hw_blk1 != 0, "hwwp_add must block redline vector address!"
            r_hw_blk2, _, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["hwwp_add 0x7C0151F4 4 w"], ssh_env, cid=3)
            assert r_hw_blk2 != 0, "hwwp_add must block MMIO!"
            r_hw_blk3, _, _ = run_ssh_with_qemu_bridge(g, pump_tick, [f"hwwp_add 0x{netssh_rec['load_base']:08X} 4 w"], ssh_env, cid=0)
            assert r_hw_blk3 != 0, "hwwp_add must block netssh.s5p own RAM!"

            wp_target = 0x08D10300
            low_vecs_before = g.rmem(0x00000000, 0x20)
            g.wmem(wp_target, struct.pack("<I", 0x11223344))
            r_hwa, o_hwa, e_hwa = run_ssh_with_qemu_bridge(g, pump_tick, [f"hwwp_add 0x{wp_target:08X} 4 w"], ssh_env, cid=1)
            assert r_hwa == 0 and b"OK hwwp armed" in o_hwa and b"wcr=0x000001F7" in o_hwa, f"hwwp_add: {r_hwa} {o_hwa!r} {e_hwa!r}"

            # ARM32 probe + Abort-mode DABT injection stubs (assembled with arm-none-eabi-as -mcpu=cortex-a7).
            # QEMU 11.1.4 TCG stores CP14 DBGWVR/WCR accurately but does not emit Monitor-Mode watchpoint DABTs,
            # so we verify CP14/VBAR readback and directly execute the real ARM32 VBAR+0x10 handler in Abort mode!
            stub_va = 0x076E0100
            probe_out_va = 0x076E0200
            hwwp_stubs = bytes.fromhex(
                "101f1cee001080e5d01e10ee041080e5d11e10ee081080e5f01e10ee0c1080e5"
                "f11e10ee101080e51eff2fe16cd09fe56c409fe500408de504308de564e09fe5"
                "0050a0e10160a0e10270a0e1d7000ef10240a0e3104f05ee106f06ee48409fe5"
                "04f06fe144e09fe5104085e20600a0e10710a0e114ff2fe10050a0e10160a0e1"
                "0270a0e1d7000ef10d40a0e3104f05ee104085e20600a0e10710a0e114ff2fe1"
                "e82f000a4444444447006e073301006058006e07"
            )
            g.wmem(stub_va, hwwp_stubs)

            def run_arm_stub(pc_va: int, stop_va: int, r0=0, r1=0, r2=0, r3=0, sp=0x0A002FE0, lr=RET_TRAP) -> int:
                g.wreg(25, (g.rreg(25) & ~0x3F) | 0x13)  # SVC ARM state
                g.wreg(0, r0); g.wreg(1, r1); g.wreg(2, r2); g.wreg(3, r3)
                g.wreg(13, sp); g.wreg(14, lr | 1)
                g.wreg(15, pc_va)
                g.cont()
                return g.rreg(15) & ~1

            # Verify shadow VBAR + dual Low/High-VA CP14 watchpoint registers + untouched low vectors
            assert run_arm_stub(stub_va + 0x00, RET_TRAP, r0=probe_out_va) == RET_TRAP
            vbar_armed, wvr0_a, wvr1_a, wcr0_a, wcr1_a = struct.unpack("<5I", g.rmem(probe_out_va, 20))
            assert vbar_armed != 0 and (vbar_armed & 31) == 0, f"bad shadow VBAR: 0x{vbar_armed:08X}"
            assert (wvr0_a, wvr1_a, wcr0_a, wcr1_a) == (wp_target, wp_target | 0x80000000, 0x000001F7, 0x000001F7), \
                f"CP14 mismatch: wvr0=0x{wvr0_a:08X} wvr1=0x{wvr1_a:08X} wcr0=0x{wcr0_a:08X} wcr1=0x{wcr1_a:08X}"
            assert g.rmem(0x00000000, 0x20) == low_vecs_before, "redline low vectors modified!"

            # Trigger real ARM32 VBAR+0x10 handler in Abort mode -> disarms WCR0/1 -> resumes Thumb-2 caller/leaf!
            # caller @ 0x076E0040: push {r4, lr}; bl 0x076E0050; pop {r4, pc}
            # leaf   @ 0x076E0050: str r1, [r0]; dsb sy; bx lr
            g.wmem(0x076E0040, bytes([0x10, 0xB5, 0x00, 0xF0, 0x05, 0xF8, 0x10, 0xBD]))
            g.wmem(0x076E0050, bytes([0x01, 0x60, 0xBF, 0xF3, 0x4F, 0x8F, 0x70, 0x47]))
            stop_pc = run_arm_stub(stub_va + 0x2C, RET_TRAP, r0=vbar_armed, r1=wp_target, r2=0xCAFEBABE, r3=RET_TRAP | 1)
            assert stop_pc == RET_TRAP, f"inj_dbg stopped at unexpected PC=0x{stop_pc:08X}"
            after_val = struct.unpack("<I", g.rmem(wp_target, 4))[0]
            assert after_val == 0xCAFEBABE, f"Expected faulting STR to commit 0xCAFEBABE, got 0x{after_val:08X}"

            # Confirm one-shot disarm cleared DBGWCR0/1 in hardware registers
            assert run_arm_stub(stub_va + 0x00, RET_TRAP, r0=probe_out_va) == RET_TRAP
            _, _, _, wcr0_post, wcr1_post = struct.unpack("<5I", g.rmem(probe_out_va, 20))
            assert wcr0_post == 0 and wcr1_post == 0, f"One-shot disarm failed: wcr0=0x{wcr0_post:X} wcr1=0x{wcr1_post:X}"

            r_hwr, o_hwr, e_hwr = run_ssh_with_qemu_bridge(g, pump_tick, ["hwwp_read --clear"], ssh_env, cid=2)
            assert (
                r_hwr == 0
                and b"dfar=0x08D10300" in o_hwr
                and b"dfsr=0x00000002" in o_hwr
                and b"0x11223344->0xCAFEBABE" in o_hwr
                and b"pc=0x076E0050" in o_hwr
                and b"lr=0x076E0046" in o_hwr
            ), f"hwwp_read mismatch: {r_hwr} {o_hwr!r} {e_hwr!r}"

            # Verify non-debug Data Abort (DFSR=0x0D) forwards cleanly to stock 0x00000010 with R0/R1 intact
            assert g.req("Z0,10,4") == "OK"
            try:
                stop_fwd = run_arm_stub(stub_va + 0x78, 0x00000010, r0=vbar_armed, r1=0x12345678, r2=0x9ABCDEF0)
                assert stop_fwd == 0x00000010, f"non-debug DABT did not forward to 0x10: got 0x{stop_fwd:08X}"
                assert g.rreg(0) == 0x12345678 and g.rreg(1) == 0x9ABCDEF0, "non-debug DABT corrupted R0/R1!"
            finally:
                assert g.req("z0,10,4") == "OK"
                g.wreg(25, (g.rreg(25) & ~0x3F) | 0x13)  # restore SVC mode

            r_hwd, o_hwd, e_hwd = run_ssh_with_qemu_bridge(g, pump_tick, ["hwwp_del"], ssh_env, cid=3)
            assert r_hwd == 0 and b"VBAR restored" in o_hwd, f"hwwp_del: {r_hwd} {o_hwd!r} {e_hwd!r}"
            assert run_arm_stub(stub_va + 0x00, RET_TRAP, r0=probe_out_va) == RET_TRAP
            vbar_rest, _, _, wcr0_rest, wcr1_rest = struct.unpack("<5I", g.rmem(probe_out_va, 20))
            assert vbar_rest == 0 and wcr0_rest == 0 and wcr1_rest == 0, \
                f"hwwp_del failed to restore VBAR/WCR: vbar=0x{vbar_rest:08X} wcr0=0x{wcr0_rest:X} wcr1=0x{wcr1_rest:X}"
            assert g.rmem(0x00000000, 0x20) == low_vecs_before, "redline low vectors modified after hwwp_del!"

            # Verify Bank-0 High-VA 0x90000100 gets dual Low-VA (0x10000100) + High-VA (0x90000100) aliases
            r_hwb, o_hwb, e_hwb = run_ssh_with_qemu_bridge(g, pump_tick, ["hwwp_add 0x90000100 4 w"], ssh_env, cid=0)
            assert r_hwb == 0 and b"wvr0=0x10000100" in o_hwb and b"wvr1=0x90000100" in o_hwb, \
                f"Bank-0 High-VA dual alias failed: {r_hwb} {o_hwb!r} {e_hwb!r}"
            r_hwd2, _, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["hwwp_del"], ssh_env, cid=1)
            assert r_hwd2 == 0, f"hwwp_del after dual-alias check failed: {r_hwd2}"
            print("[PASS] QEMU Test 4G (Self-Unload Guard + 3-Core CP14 hwwp End-to-End): redline/MMIO/self blocked, DABT handler + forward + Bank-0 dual-alias verified (0x11223344->0xCAFEBABE), VBAR restored!")

            # 9) Wi-Fi :2224 bench server inside netssh.s5p (toggle + live binary S5BM/S5BR ZC RX & Plan B SEND_PHYS TX)
            bench_tx_log: list[tuple[int, int, bytes]] = []
            r_bon2, o_bon2, e_bon2 = run_ssh_with_qemu_bridge(g, pump_tick, ["bench on"], ssh_env, cid=2, tx_capture=bench_tx_log)
            assert r_bon2 == 0 and b"OK bench enabled (port 2224)" in o_bon2, f"bench on: {r_bon2} {o_bon2!r} {e_bon2!r}"
            listen_2224 = [hnd for mtype, hnd, pay in bench_tx_log
                           if mtype == MSG_LISTEN_REQ and len(pay) >= 2 and struct.unpack("<H", pay[:2])[0] == 2224]
            assert len(listen_2224) == 1, f"Expected LISTEN_REQ(port=2224), got {bench_tx_log!r}"
            bench_lid = listen_2224[0]

            r_bst2, o_bst2, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bench status"], ssh_env, cid=3)
            assert r_bst2 == 0 and b"bench: on (port 2224)" in o_bst2, f"bench status: {r_bst2} {o_bst2!r}"

            # Exercise binary :2224 RX (4,096 B over 2x 2,048 B ZC RX slots) -> S5BR response
            bench_cid = 5
            shm_push_rx(g, MSG_ACCEPT_EV, bench_cid, struct.pack("<IIHH", bench_lid, 0x0A01A8C0, 51234, 0))
            shm_push_rx(g, MSG_RECV_DATA, bench_cid, struct.pack("<IBBHI", 0x4D423553, 1, 0, 0, 4096))
            ZC_RX_OWNER_OFF_B = 208
            for sl in (0, 1):
                g.wmem(VA_SHM + ZC_RX_OWNER_OFF_B + sl, b"\x02")
                shm_push_rx(g, MSG_ZC_RX, bench_cid, struct.pack("<HHBBHII", sl, 2048, ZC_PROTO_TCP, 0, 0, 0, 0))
            pump_tick()
            assert g.rmem(VA_SHM + ZC_RX_OWNER_OFF_B, 2) == b"\x00\x00", "Bench ZC RX slots not released!"
            rx_frames = shm_pop_tx(g)
            brsp_list = [pay for mtype, hnd, pay in rx_frames if mtype == MSG_SEND_DATA and hnd == bench_cid and len(pay) == 16]
            assert len(brsp_list) == 1, f"Expected S5BR response, got {rx_frames!r}"
            b_magic, b_done, _b_ms, b_pkts = struct.unpack("<IIII", brsp_list[0])
            assert b_magic == 0x52423553 and b_done == 4096 and b_pkts == 2, f"Bad S5BR: {b_magic:#x} {b_done} {b_pkts}"

            # Exercise binary :2224 TX (4,096 B via Plan B SEND_PHYS -> SEND_PHYS_DONE or Plan A ZC TX fallback)
            shm_push_rx(g, MSG_RECV_DATA, bench_cid, struct.pack("<IBBHI", 0x4D423553, 2, 0, 0, 4096))
            pump_tick()
            tx_bytes = 0
            tx_closed = False
            for _ in range(4):
                tx_frames = shm_pop_tx(g)
                for mtype, hnd, pay in tx_frames:
                    if mtype == MSG_SEND_PHYS and hnd == bench_cid and len(pay) >= 24:
                        _pa, plen, ptok = struct.unpack("<III", pay[:12])
                        tx_bytes += plen
                        shm_push_rx(g, MSG_SEND_PHYS_D, bench_cid, struct.pack("<IiBBBB", ptok, plen, ZC_PROTO_TCP, 0, 0, 0))
                    elif mtype == MSG_ZC_TX and hnd == bench_cid and len(pay) >= 16:
                        sid, dlen = struct.unpack("<HH", pay[:4])
                        tx_bytes += dlen
                        g.wmem(VA_SHM + 144 + sid, b"\x00")
                    elif mtype == MSG_CLOSE_CONN and hnd == bench_cid:
                        tx_closed = True
                if tx_bytes >= 4096 and tx_closed:
                    break
                pump_tick()
            assert tx_bytes == 4096 and tx_closed, f"Bench TX mismatch: bytes={tx_bytes} closed={tx_closed}"

            # Verify bench status reports measured KiB/s and bench off emits MSG_LISTEN_CLS
            r_bst3, o_bst3, _ = run_ssh_with_qemu_bridge(g, pump_tick, ["bench status"], ssh_env, cid=3)
            assert r_bst3 == 0 and b"rx=" in o_bst3 and b"tx=" in o_bst3, f"bench status stats missing: {o_bst3!r}"

            bench_off_log: list[tuple[int, int, bytes]] = []
            r_boff2, o_boff2, e_boff2 = run_ssh_with_qemu_bridge(g, pump_tick, ["bench off"], ssh_env, cid=0, tx_capture=bench_off_log)
            assert r_boff2 == 0 and b"OK bench disabled" in o_boff2, f"bench off: {r_boff2} {o_boff2!r} {e_boff2!r}"
            assert any(mtype == MSG_LISTEN_CLS and hnd == bench_lid for mtype, hnd, _ in bench_off_log), \
                f"Expected MSG_LISTEN_CLS(lid={bench_lid}), got {bench_off_log!r}"
            print("[PASS] QEMU Test 4F (PB3 Firewall + Hot-Run / Mod Push / Unload / c3_sh / :2224 bench ZC RX+TX) ALL PASS!")

            # ------------------------------------------------------------------
            # Test 5: Real ssh.exe `reboot` -> Safe KV Flush + ICC Disable + Warm Flag Clear + 0x06878F74!
            # ------------------------------------------------------------------
            rc4, out4, err4 = run_ssh_with_qemu_bridge(g, pump_tick, ["reboot"], ssh_env, cid=2)
            assert rc4 == 0 and b"OK rebooting" in out4, f"reboot failed: rc={rc4} out={out4!r} err={err4!r}"
            assert reboot_hits[0] == 1, f"Expected s5_fw_hw_reboot (0x06878F74) hit once, got {reboot_hits[0]}"
            assert any(ch == NET_ICC_CH and op == ICC_DISABLE for ch, op, _ in icc_ops), "Missing S5_NET_ICC_DISABLE on 0xC003 before reboot!"
            assert struct.unpack("<i", g.rmem(VA_C3_STATUS, 4))[0] == 0, "Expected s5ldr status=0 (IDLE) after s5netd exit!"
            assert g.rmem(VA_WARM_FLAG, 1) == b"\x00", "SRAM warm-boot flag 0x70029CF4 not cleared before cold reboot!"
            print("[PASS] QEMU Test 5 (Live Wire v2.0 -> Safe Cold Reboot): OK sent, ICC_DISABLE sent, 0x70029CF4=0, 0x06878F74 hit!")

        # ======================================================================
        # Run B: Plugin Coexistence ([lut17.s5p, v_patch.s5p] + Built-in Core SSH)
        # ======================================================================
        coex_names = ["lut17.s5p", "v_patch.s5p"]
        sd_multi = {
            "A:\\S5_DK.BIN":         mod_bin.read_bytes(),
            "A:\\MODS\\lut17.s5p":   lut17_bin.read_bytes(),
            "A:\\MODS\\v_patch.s5p": vpatch_bin.read_bytes(),
        }
        exp_trace = "V"
        sd_multi["A:\\MODS\\LIST.TXT"] = ("\n".join(coex_names) + "\n").encode("ascii")
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_coex") as qb2:
            g2 = qb2.gdb
            g2.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g2.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g2.bp(RET_TRAP)
            vq.enable_normal_mmu(g2, trap=RET_TRAP)
            vg2 = vq.OpenVGCanvas(960, 640)
            h2, _, _ = vq.make_hle(sd_multi, vg2)
            for a in list(h2) + [0x064759CA]:
                g2.bp(a)
            g2.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g2, 0x064759C6, 0x0A002FF0, {0x064759CA}, h2, r0=0x0A003000)
            led2 = vq.read_ledger(g2, ledger_addr)
            names2 = [r["name"] for r in led2["records"]]
            assert led2["loaded_count"] == len(coex_names) and led2["failed_count"] == 0, f"Coexistence failed: {led2}"
            assert names2 == coex_names and led2["trace"] == exp_trace, f"Coexistence mismatch: {led2}"
            print(f"[PASS] QEMU Test 6 ({len(coex_names)}-Plugin Coexistence {coex_names}): trace={exp_trace!r}, arena={led2['arena_used']} B")

    print(f"\n[PASS] ALL 6/6 REAL CORTEX-A7 QEMU + WIRE v2.0 TESTS PASSED in {time.perf_counter() - t0:.2f}s!")


if __name__ == "__main__":
    main()
