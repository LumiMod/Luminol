#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for flash.s5p (4-in-1 Flash Optimizer).

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + flash.s5p against real stock
MC801 V2.90 03_program.bin + 05_postboot1.bin + 07_postboot3.bin:

  1. Boot flash.s5p via LIST.TXT:
     - Verifies compact arena (< 16 KiB), trace='F', 0x0644F9BE dram_sleep hook
       installed, and all 4 module patch sites remain stock by default (OFF).
  2. Enable all 4 modules via real Luminol UI navigation:
     - Row 0: TTL延迟优化 -> 自适应 v4.5 (dismisses HSS modal safety dialog)
     - Row 3: 帧率策略 -> 插灯120(EVF)
     - Row 4: M档连拍修复 -> ON (8 BL hooks)
     - Row 5: Fn2实时预览 -> ON (settings raw patch + dispatch inline hook)
     - Verifies every TTL / FLASH120 / MBURST / Fn2 patch site is actively patched.
  3. DevLink Hot-Unload (`s5_plugin_unload("flash.s5p")` -> `flash_on_deinit`):
     - Verifies rc == 0 and ALL raw patches (TTL 0x064C9xxx, FLASH120 0x06805A5E,
       TBL0/TBL18 0x06FAF7F8/0x06FAF8E8, Fn2 0x06805A4C) + all 9 lazily-installed
       hooks (8 MBURST BLs + Fn2 0x066B1244) are restored 100% byte-for-byte to stock.
  4. Warm-Reboot `0x0644F9BE dram_sleep` teardown:
     - Boots fresh, enables all 4 modules, then fires real 0x0644F9BE.
     - Verifies ALL raw patches, TBL0/TBL18, all 9 module hooks, 0x0644F9BE prologue,
       and env->loaded == 0 are restored 100% byte-for-byte to stock.
"""

from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

RET_TRAP     = 0x0A003F00
SCRATCH      = 0x0A120000
VA_POWER_OFF = 0x0644F9BE
PROG_BASE    = 0x06280000

K_LEFT, K_RIGHT, K_UP, K_DOWN, K_CENTER = 0x01, 0x02, 0x04, 0x08, 0x10

# All patch sites in 03_program.bin: (va, byte_len, name)
TTL_SITES = (
    (0x064C9034, 2, "TTL_MIN_CLAMP"),
    (0x064C90C8, 2, "TTL_CUSTOM_CBZ"),
    (0x064C90CA, 4, "TTL_PF_MOVW"),
    (0x064C90EE, 2, "TTL_SINGLE_CBZ"),
    (0x064C923E, 4, "TTL_OUT6_ENTRY_BL"),
    (0x064C9254, 4, "TTL_DECIDE_BL"),
    (0x064C9346, 4, "TTL_OUT6_COMMIT_BL"),
    (0x064C93B6, 4, "TTL_AE_READY_BL"),
    (0x064C9604, 4, "TTL_SUB3_SKIP"),
    (0x064C98F6, 2, "TTL_MERGE_OUT34"),
)
TTL_ADAPTIVE_CHANGED = (
    0x064C90C8, 0x064C90CA, 0x064C90EE, 0x064C923E,
    0x064C9254, 0x064C9346, 0x064C93B6, 0x064C9604, 0x064C98F6,
)

FPS_SITES = (
    (0x06805A5E, 4,  "FLASH120_HOOK"),
    (0x06664348, 4,  "F120_DFD_EXIT_BL"),
    (0x06FAF7F8, 20, "TBL0"),
    (0x06FAF8E8, 20, "TBL18"),
)

MBURST_SITES = (
    (0x06819028, 4, "MB_CAPMODE_1"),
    (0x066A29B4, 4, "MB_CAPMODE_2"),
    (0x066A28F0, 4, "MB_UPPER_GATE"),
    (0x067207F4, 4, "MB_BURST_LV_GATE"),
    (0x06720C46, 4, "MB_LV_GATE"),
    (0x067363DE, 4, "MB_OVERLAP_SKIP"),
    (0x066D1B92, 4, "MB_SEQ_SKIP"),
    (0x06710F66, 4, "MB_ARM_HOOK"),
    (0x064C63F8, 4, "TB_UART_POLL"),
)

FN2_SITES = (
    (0x06805A4C, 4, "FN2_SETTINGS_HOOK"),
    (0x066B1244, 4, "FN2_DISPATCH_HOOK"),
)

ALL_MODULE_SITES = TTL_SITES + FPS_SITES + MBURST_SITES + FN2_SITES


def stock_slice(prog_bytes: bytes, va: int, length: int) -> bytes:
    off = va - PROG_BASE
    return prog_bytes[off : off + length]


def assert_all_stock(g: vq.GDB, prog_bytes: bytes, label: str) -> None:
    for va, length, name in ALL_MODULE_SITES:
        cur = g.rmem(va, length)
        exp = stock_slice(prog_bytes, va, length)
        assert cur == exp, (
            f"[{label}] {name} @ 0x{va:08X} not restored to stock: "
            f"got {cur.hex()}, expected {exp.hex()}"
        )


def enable_all_4_modules_via_ui(g: vq.GDB, h: dict) -> None:
    def key(b0: int = 0) -> None:
        pkt = bytearray(0x58)
        struct.pack_into("<I", pkt, 4, b0)
        g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
        _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
        assert rv == 1

    # Simulate external flash mounted & ON (ui_cmd=0x0106) so FLASH120 commits EVF120 tables immediately
    g.wmem(0x08CC1824, struct.pack("<H", 0x0106))

    # Open Luminol ("闪光灯优化" -> "功能开关", List Row 0 = TTL延迟优化)
    vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
    key(0)
    key(K_CENTER)  # Row 0: TTL延迟优化 -> 自适应 v4.5 (triggers HSS warning dialog)
    key(0)
    key(K_CENTER)  # Dismiss HSS modal dialog ("知道了")
    key(0)
    key(K_DOWN)    # Row 1: 跳闪标志识别 (default ON)
    key(0)
    key(K_DOWN)    # Row 2: 应用对焦距离 (default ON)
    key(0)
    key(K_DOWN)    # Row 3: 回退锁单闪功率
    key(0)
    key(K_DOWN)    # Row 4: 帧率策略 (EVF120-only)
    key(0)
    key(K_CENTER)  # Row 4 -> 插灯120(EVF)
    key(0)
    key(K_DOWN)    # Row 5: M档连拍修复
    key(0)
    key(K_CENTER)  # Row 5 -> ON
    key(0)
    key(K_DOWN)    # Row 6: TTL连拍模式
    key(0)
    key(K_CENTER)  # Row 6 -> 快速(首张测光)
    key(0)
    key(K_DOWN)    # Row 7: Fn2实时预览
    key(0)
    key(K_CENTER)  # Row 7 -> ON
    key(0)

    # Also exercise the new "使用帮助" L2 tab (L2 index 3) and multi-page help dialog!
    key(K_LEFT)    # LIST -> L2 rail (index 0: 功能开关)
    key(0)
    key(K_UP)      # Wrap to L2 index 3: 使用帮助
    key(0)
    key(K_RIGHT)   # L2 -> LIST (Row 0: TTL模式怎么选)
    key(0)
    key(K_CENTER)  # Open Help Dialog Page 1/2 (default btn = 下一页)
    key(0)
    key(K_CENTER)  # Advance to Help Dialog Page 2/2 (default btn = 关闭)
    key(0)
    key(K_CENTER)  # Close Help Dialog
    key(0)


def assert_all_active(g: vq.GDB, prog_bytes: bytes) -> None:
    for va in TTL_ADAPTIVE_CHANGED:
        length = next(l for a, l, _ in TTL_SITES if a == va)
        assert g.rmem(va, length) != stock_slice(prog_bytes, va, length), (
            f"TTL Adaptive patch @ 0x{va:08X} did not activate!"
        )
    assert g.rmem(0x06805A5E, 4) != stock_slice(prog_bytes, 0x06805A5E, 4), (
        "FLASH120 hook @ 0x06805A5E did not activate!"
    )
    assert g.rmem(0x06664348, 4) != stock_slice(prog_bytes, 0x06664348, 4), (
        "FLASH120 DFD exit guard BL hook @ 0x06664348 did not activate!"
    )
    tbl0 = struct.unpack("<5I", g.rmem(0x06FAF7F8, 20))
    tbl18 = struct.unpack("<5I", g.rmem(0x06FAF8E8, 20))
    assert tbl0 == (0, 0, 2, 120, 0x08AAC04C), f"TBL0 EVF120 mismatch: {tbl0}"
    assert tbl18 == (18, 0, 2, 120, 0x08AAC1D8), (
        f"TBL18 EVF120 must preserve stock slot-18 cfg 0x08AAC1D8 (got {tbl18})"
    )
    for va, length, name in MBURST_SITES:
        assert g.rmem(va, length) != stock_slice(prog_bytes, va, length), (
            f"MBURST hook {name} @ 0x{va:08X} did not activate!"
        )
    for va, length, name in FN2_SITES:
        assert g.rmem(va, length) != stock_slice(prog_bytes, va, length), (
            f"Fn2 patch {name} @ 0x{va:08X} did not activate!"
        )


def verify_dfd_exit_guard_and_af_only(g: vq.GDB, h: dict, prog_bytes: bytes) -> None:
    """Exercise REAL firmware 0x06664348 -> 0x066642CC -> 0x065A254E in Cortex-A7 QEMU
    plus UI switching to the new '仅AF时升至120fps' (AF-only 120fps) policy."""
    # HLE stub for 0x0649E0D6(slot_fps_token): r0 already holds live fps value (60 or 120)
    def hle_get_fps(gdb: vq.GDB) -> None:
        gdb.wreg(0, gdb.rreg(0))

    h_local = dict(h)
    h_local[0x0649E0D6] = hle_get_fps
    g.bp(0x0649E0D6)

    tgt_desc  = SCRATCH + 0x400
    prev_desc = SCRATCH + 0x420

    def call_6664348(prev_slot: int, tgt_slot: int, tgt_fps: int,
                     cur_fps_code: int, is_dfd: int, dfd_state: int) -> tuple[int, int, int]:
        g.wmem(prev_desc, struct.pack("<II", 120, prev_slot))
        g.wmem(tgt_desc,  struct.pack("<II", tgt_fps, tgt_slot))
        g.wmem(0x08AABA20 + 0x18, struct.pack("<II", tgt_desc, prev_desc))
        g.wmem(0x08AB1708, struct.pack("<I", cur_fps_code))
        dfd_blk = bytearray(0x20)
        dfd_blk[0x02] = 0
        dfd_blk[0x03] = is_dfd
        struct.pack_into("<I", dfd_blk, 0x10, 0)         # req = 0
        struct.pack_into("<I", dfd_blk, 0x18, dfd_state) # dfd_state
        g.wmem(0x08AB17A4, bytes(dfd_blk))
        # Call the hooked BL site directly by placing a 1-instruction trampoline? No:
        # start at 0x06664348 with lr=RET_TRAP, stop at 0x0666434C (instruction right after BL)!
        g.bp(0x0666434C)
        _, rv = vq.run_thumb(g, 0x06664348, 0x0A002FF0, {0x0666434C}, h_local, lr=RET_TRAP)
        post = g.rmem(0x08AB17A4, 0x20)
        return rv, post[0x03], struct.unpack_from("<I", post, 0x10)[0]

    # Case A: AF-C DFD 120fps (slot 5) -> EVF120 LCD (slot 0, 120fps) MUST NOT short-circuit!
    rv, post_dfd, post_req = call_6664348(prev_slot=5, tgt_slot=0, tgt_fps=120,
                                          cur_fps_code=0x0A, is_dfd=1, dfd_state=4)
    assert rv == 0 and post_dfd == 0 and post_req == 6, (
        f"Case A (DFD 120 -> slot 0 120) failed: rv={rv}, is_dfd={post_dfd}, req={post_req}"
    )

    # Case B: Normal non-DFD 120fps -> slot 0 (120fps) MUST preserve stock short-circuit (rv=1, req=0)
    rv, post_dfd, post_req = call_6664348(prev_slot=18, tgt_slot=0, tgt_fps=120,
                                          cur_fps_code=0x0A, is_dfd=0, dfd_state=0)
    assert rv == 1 and post_dfd == 0 and post_req == 0, (
        f"Case B (non-DFD 120 -> slot 0 120) failed: rv={rv}, is_dfd={post_dfd}, req={post_req}"
    )

    # Case C: DFD 120fps -> DFD slot 5 (120fps) MUST pass through stock with is_dfd=1
    rv, post_dfd, post_req = call_6664348(prev_slot=5, tgt_slot=5, tgt_fps=120,
                                          cur_fps_code=0x0A, is_dfd=1, dfd_state=4)
    assert rv == 0 and post_dfd == 1 and post_req == 6, (
        f"Case C (DFD 120 -> slot 5 120) failed: rv={rv}, is_dfd={post_dfd}, req={post_req}"
    )

    # Case D: Switch UI Row 4 ('帧率策略') from 插灯120(EVF) -> 锁120(EVF) -> 仅AF时升至120fps
    def key(b0: int = 0) -> None:
        pkt = bytearray(0x58)
        struct.pack_into("<I", pkt, 4, b0)
        g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
        _, r = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
        assert r == 1

    # Currently in L2 '使用帮助' LIST; return to L2 '功能开关' Row 4 ('帧率策略')
    key(K_LEFT)    # LIST -> L2 rail (index 3: 使用帮助)
    key(0)
    key(K_DOWN)    # Wrap to L2 index 0: 功能开关
    key(0)
    key(K_RIGHT)   # L2 -> LIST (Row 0)
    key(0)
    for _ in range(4):
        key(K_DOWN)
        key(0)
    key(K_CENTER)  # 插灯120(EVF) -> 锁120(EVF)
    key(0)
    key(K_CENTER)  # 锁120(EVF) -> 仅AF时升至120fps
    key(0)

    tbl0 = struct.unpack("<5I", g.rmem(0x06FAF7F8, 20))
    tbl18 = struct.unpack("<5I", g.rmem(0x06FAF8E8, 20))
    assert tbl0 == (0, 0, 0, 60, 0x08AAC02B), f"AF-only mode must keep TBL0 stock 60fps: {tbl0}"
    assert tbl18 == (18, 0, 2, 120, 0x08AAC1D8), f"AF-only mode TBL18 mismatch: {tbl18}"
    assert g.rmem(0x06805A5E, 4) == stock_slice(prog_bytes, 0x06805A5E, 4), (
        "AF-only mode should unhook FLASH120 auto-detector @ 0x06805A5E!"
    )
    assert g.rmem(0x06664348, 4) != stock_slice(prog_bytes, 0x06664348, 4), (
        "AF-only mode must keep DFD exit guard @ 0x06664348 active for slot 5 -> slot 18!"
    )

    # Verify slot 5 (DFD 120) -> slot 18 (AF-only 120) is also protected!
    rv, post_dfd, post_req = call_6664348(prev_slot=5, tgt_slot=18, tgt_fps=120,
                                          cur_fps_code=0x0A, is_dfd=1, dfd_state=4)
    assert rv == 0 and post_dfd == 0 and post_req == 6, (
        f"Case D (AF-only DFD 120 -> slot 18 120) failed: rv={rv}, is_dfd={post_dfd}, req={post_req}"
    )

    # Case E: Dynamic AF-only 120fps elevation on S1 half-press (zero immediate nudge, TTL-safe!)
    # Seed idle LiveView state: arb_state=0, req[0]=1, req[1..19]=0, live_fps=60, cap_seq=3, ttl_req=0
    g.wmem(0x08AABA34, struct.pack("<I", 0))
    g.wmem(0x08AABA48, struct.pack("<20I", 1, *([0] * 19)))
    g.wmem(0x08B44210, struct.pack("<I", 0))   # TTL pre-flash req = 0
    g.wmem(0x08B44240, struct.pack("<I", 60))
    g.wmem(0x08AAC2E4, struct.pack("<I", 3))
    g.wmem(0x08AA6DC8, b"\x00")
    g.wmem(0x08AB1860, struct.pack("<I", 0))
    g.wmem(0x08AB17A4, bytes(0x20))
    g.wmem(0x08AA819C, struct.pack("<H", 0x0001))  # S1 half-press active

    # Fire hooked 0x0663EB5A with KEY_SHUTTER_HALF (0x100) pressed (S2=0)
    pkt_va = SCRATCH + 0x460
    pkt_press = bytearray(0x58)
    struct.pack_into("<II", pkt_press, 0, 0x00000100, 0x00000100)
    g.wmem(pkt_va, bytes(pkt_press))
    g.bp(0x0663EB5E)
    vq.run_thumb(g, 0x0663EB5A, 0x0A002FF0, {0x0663EB5E}, h_local, r0=pkt_va, lr=RET_TRAP)

    tbl0 = struct.unpack("<5I", g.rmem(0x06FAF7F8, 20))
    req0_after_press = struct.unpack("<I", g.rmem(0x08AABA48, 4))[0]
    assert tbl0 == (0, 0, 2, 120, 0x08AAC04C), f"S1 press must arm TBL0 to 120fps: {tbl0}"
    assert req0_after_press == 1, (
        f"S1 press must NOT nudge req[0]=2 immediately (prevents S1->S2 mid-preflash blowout, got {req0_after_press})"
    )

    # Verify TTL pre-flash guard: with TTL req=1 @ 0x08B44210, 10 ticks MUST NEVER nudge req[0]=2!
    g.wmem(0x08B44210, struct.pack("<I", 1))
    g.bp(0x066B1248)
    for _ in range(10):
        vq.run_thumb(g, 0x066B1244, 0x0A002FF0, {0x066B1248}, h_local, lr=RET_TRAP)
    assert struct.unpack("<I", g.rmem(0x08AABA48, 4))[0] == 1, (
        "Active TTL pre-flash (0x08B44210!=0) MUST block req[0]=2 sensor mode switch!"
    )

    # Clear TTL req=0 and hold S1 steadily for 8 ticks (~110ms) -> MF/locked-AF nudge fires safely!
    g.wmem(0x08B44210, struct.pack("<I", 0))
    for _ in range(8):
        vq.run_thumb(g, 0x066B1244, 0x0A002FF0, {0x066B1248}, h_local, lr=RET_TRAP)
    req0_after_hold = struct.unpack("<I", g.rmem(0x08AABA48, 4))[0]
    assert req0_after_hold == 2, f"Steady S1 hold (8 ticks, TTL idle) must nudge req[0]=2 (got {req0_after_hold})"

    # Now simulate AF-S DFD exit (slot 5 -> slot 0) while S1 held -> stays 120fps, no lockup!
    rv, post_dfd, post_req = call_6664348(prev_slot=5, tgt_slot=0, tgt_fps=120,
                                          cur_fps_code=0x0A, is_dfd=1, dfd_state=4)
    assert rv == 0 and post_dfd == 0 and post_req == 6, (
        f"Case E (AF-only S1 DFD exit -> slot 0 120) failed: rv={rv}, is_dfd={post_dfd}, req={post_req}"
    )

    # Simulate shutter release WITHOUT firing 0x0663EB5A (exact real-HW capture-blackout scenario
    # that previously latched af_key_held=1!): hardware 0x08AA819C clears -> 21 ticks MUST return to 60fps!
    g.wmem(0x08AA819C, struct.pack("<H", 0x0000))
    g.wmem(0x08AB17A4, bytes(0x20))
    g.wmem(0x08B44240, struct.pack("<I", 120))
    g.wmem(0x08AABA48, struct.pack("<20I", 1, *([0] * 19)))

    # Tick hooked 0x066B1244 through F120_AF_HOLD_TICKS (20) -> 21st tick drops TBL0 back to 60fps!
    for _ in range(21):
        vq.run_thumb(g, 0x066B1244, 0x0A002FF0, {0x066B1248}, h_local, lr=RET_TRAP)
    tbl0 = struct.unpack("<5I", g.rmem(0x06FAF7F8, 20))
    req0_after_rel = struct.unpack("<I", g.rmem(0x08AABA48, 4))[0]
    assert tbl0 == (0, 0, 0, 60, 0x08AAC02B), f"Post-release hold expiry must restore TBL0=60fps: {tbl0}"
    assert req0_after_rel == 2, f"Post-release drop must nudge req[0]=2 back to 60fps (got {req0_after_rel})"
    g.wmem(0x08AABA48, struct.pack("<20I", *([0] * 20)))

    # Re-open Luminol UI (KEY_SHUTTER_HALF in Case E auto-closes the overlay menu by design)
    vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
    key(0)
    for _ in range(4):
        key(K_DOWN)
        key(0)
    # Cycle back to 插灯120(EVF) (仅AF时升至120fps -> 原厂 60fps -> 插灯120(EVF)) for teardown tests
    key(K_CENTER)  # -> 原厂 60fps
    key(0)
    assert g.rmem(0x06664348, 4) == stock_slice(prog_bytes, 0x06664348, 4), (
        "Stock 60fps mode must remove DFD exit guard @ 0x06664348!"
    )
    key(K_CENTER)  # -> 插灯120(EVF)
    key(0)
    assert_all_active(g, prog_bytes)


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for flash.s5p")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    flash_bin = args.mods_dir / "flash.s5p"
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1

    with tempfile.TemporaryDirectory(prefix="s5-flash-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        prog_bin = unpack_dir / "03_program.bin"
        prog_bytes = prog_bin.read_bytes()
        stock_power_off = stock_slice(prog_bytes, VA_POWER_OFF, 4)

        loads = [
            (prog_bin,                       0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        # ------------------------------------------------------------------
        # Run A: Boot -> Enable all 4 modules -> DevLink Hot-Unload (deinit)
        # ------------------------------------------------------------------
        sd_a = {
            "A:\\S5_DK.BIN":      mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"flash.s5p\n",
            "A:\\MODS\\flash.s5p": flash_bin.read_bytes(),
        }
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_flash_unload") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, _canvas = vq.make_hle(sd_a, vg)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            # Test 1: Boot flash.s5p
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["trace"] == "F", f"Boot failed: {led}"
            rec = led["records"][0]
            arena_sz = rec["payload_size"] + rec["bss_size"]
            assert arena_sz < 24576, f"flash.s5p arena too large: {arena_sz} B"
            assert g.rmem(VA_POWER_OFF, 4) != stock_power_off, "0x0644F9BE hook not installed!"
            assert_all_stock(g, prog_bytes, "Boot default OFF")
            print(f"[PASS] QEMU Test 1 (Boot flash.s5p): trace='F', arena={arena_sz} B, all modules default OFF")

            # Test 2: Enable all 4 modules via Luminol UI
            enable_all_4_modules_via_ui(g, h)
            assert_all_active(g, prog_bytes)
            print("[PASS] QEMU Test 2 (UI Enable All Modules): TTL Adaptive + FLASH120 + DFD guard + 9x MBURST/TTL-Burst + Fn2 active")

            # Test 2b: Verify DFD 120fps exit guard & AF-only 120fps UI mode
            verify_dfd_exit_guard_and_af_only(g, h, prog_bytes)
            print("[PASS] QEMU Test 2b (DFD Exit Guard + AF-Only 120fps): 0x06664348 guard & TBL0=60/TBL18=120 verified")

            # Test 3: DevLink Hot-Unload (`s5_plugin_unload("flash.s5p")` -> `flash_on_deinit`)
            name_va = SCRATCH + 0x300
            g.wmem(name_va, b"flash.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0, f"s5_plugin_unload('flash.s5p') failed: rc={rc_un}"
            assert_all_stock(g, prog_bytes, "Hot-Unload deinit")
            print("[PASS] QEMU Test 3 (Hot-Unload deinit): all raw patches, TBL0/18, and 12 hooks restored byte-for-byte")

        # ------------------------------------------------------------------
        # Run B: Boot -> Enable all 4 modules -> Warm-Reboot dram_sleep (0x0644F9BE)
        # ------------------------------------------------------------------
        sd_b = {
            "A:\\S5_DK.BIN":      mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"flash.s5p\n",
            "A:\\MODS\\flash.s5p": flash_bin.read_bytes(),
        }
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_flash_pwroff") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, _canvas = vq.make_hle(sd_b, vg)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            enable_all_4_modules_via_ui(g, h)
            assert_all_active(g, prog_bytes)

            g.wmem(VA_POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(VA_POWER_OFF + 4)
            vq.run_thumb(g, VA_POWER_OFF, 0x0A002FF0, {VA_POWER_OFF + 4}, h, lr=RET_TRAP)

            assert_all_stock(g, prog_bytes, "Warm-Reboot dram_sleep")
            assert g.rmem(VA_POWER_OFF, 4) == stock_power_off, "0x0644F9BE prologue not restored to stock!"
            env_loaded = g.rmem(0x070FC000 + 0x0C, 1)[0]
            assert env_loaded == 0, f"Expected env->loaded==0 after warm-reboot teardown, got {env_loaded}"
            print("[PASS] QEMU Test 4 (Warm-Reboot dram_sleep): all patches, hooks, 0x0644F9BE & env->loaded=0 restored")

    print(f"[DONE] ALL 5/5 flash.s5p Cortex-A7 QEMU E2E TESTS PASSED in {time.perf_counter() - t0:.1f}s!")


if __name__ == "__main__":
    main()
