#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for burst.s5p (ABI v3 S5P3).

Tests the REAL compiled ARMv7 Thumb-2 burst.s5p running inside
S5___V29_DEVKIT_BASE.bin + S5_DK.BIN against the real 03_program.bin
burst cadence hooks (`0x064A847C`, `0x064A7428`, `0x064A64D6`):

  1. Boot burst.s5p + Hook Integrity + OpenVG 960x640 UI rendering ("连拍速度")
     -> out/burst_ui.png, asserting 0 OpenVG state leaks and all 3 hooks patched.
  2. Stock Mode (mode=0) Baseline Telemetry:
     - Simulates Burst-H AFS E-Shutter 5-frame sequence (85ms busy + 65ms wait = 150ms/frame).
     - Asserts 0x064A847C returns stock 4 VDs and telemetry reports 6.67 fps (150.0 ms).
  3. Unlocked Modes (mode=1/2/3):
     - Verifies mode=1 overrides 4->0 VD, mode=2 overrides 4->1 VD, mode=3 overrides 4->2 VD,
       and orig_vd=0 is never raised.
     - Simulates Burst-H AFS E-Shutter 5-frame sequence in mode=1 (84ms busy + 0ms wait = 84ms/frame)
       and asserts telemetry reports 11.90 fps (84.0 ms).
  4. Safety Passthrough (with mode=1 active):
     - Mechanical shutter Burst-H AFS (is_eshut=0, is_afc=0, orig=1) -> MUST stay 1!
     - Electronic shutter Burst-H AFC (is_eshut=1, is_afc=1, orig=0) -> MUST stay 0!
     - Electronic shutter Burst-M AFS (is_eshut=1, is_afc=0, orig=6) -> MUST stay 6!
     - Electronic shutter Burst-L AFS (is_eshut=1, is_afc=0, orig=24) -> MUST stay 24!
  5. Unified A:\S5_DK.LOG Telemetry + Clear Records + B:\S5_DK.LOG Fallback:
     - Verifies unified A:\S5_DK.LOG contains BOTH Stock (150.0ms / 6.67fps, vd=4->4) and
       Unlocked (84.0ms / 11.90fps, vd=4->0) telemetry and that legacy BURST.LOG is never created.
     - Triggers "清空测速记录", verifies cleared session state & B:\S5_DK.LOG failover when
       A:\S5_DK.LOG write is refused.
  6. ABI v3 Teardown & Hot-Reload Lifecycle (`S5_DEINIT_UNLOAD` + `s5_plugin_hot_load` + `dram_sleep`):
     - Executes real `s5_plugin_unload("burst.s5p")`: asserts `rc==0`, `S5_PLG_UNLOADED (7)`,
       plugin arena zeroed, and all 3 hook sites byte-exact restored to stock.
     - Executes `s5_plugin_hot_load("burst.s5p", ...)`: asserts all 3 hooks re-patched.
     - Fires Core `0x0644F9BE` (`dram_sleep` -> `S5_DEINIT_POWER_OFF`): asserts all 3 hooks
       restored byte-exact to stock and `env->loaded == 0`.
  7. Fail-Closed Runtime Fingerprint Guard:
     - Corrupts `0x064A7FFA` stock prologue before boot and asserts `burst.s5p` refuses to load
       (`init_rc == -3`) with zero hooks patched.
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

RET_TRAP            = 0x0A003F00
SCRATCH_MODE_INFO   = 0x0A003200
MAIN_SP             = 0x0A002FF0

VA_BURST_WAIT_CALL  = 0x064A847C
VA_BURST_WAIT_NEXT  = 0x064A8480
VA_BURST_WAIT_FN    = 0x064A7FFA

VA_SHOT_START_CALL  = 0x064A7428
VA_SHOT_START_NEXT  = 0x064A742C
VA_SHOT_START_FN    = 0x064A83F2

VA_SHOT_END_CALL    = 0x064A64D6
VA_SHOT_END_NEXT    = 0x064A64DA
VA_SHOT_END_FN      = 0x064A6356

VA_POWER_OFF        = 0x0644F9BE

ADDR_RTOS_TICK_MS   = 0x08AB6394
ADDR_SHUTTER_TYPE   = 0x08C52848
ADDR_SHOT_INDEX     = 0x08C52AB0
ADDR_REMAIN_VD      = 0x08C52AB4
ADDR_RAM_WAIT_VD    = 0x08AA034C

S5_PLG_UNLOADED     = 7

K_LEFT, K_RIGHT, K_UP, K_DOWN, K_SET = 0x01, 0x02, 0x04, 0x08, 0x10


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for burst.s5p (ABI v3)")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    burst_bin = args.mods_dir / "burst.s5p"
    assert burst_bin.is_file(), f"Missing plugin: {burst_bin}"
    burst_bytes = burst_bin.read_bytes()

    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) & ~1
    hot_load_fn = int(exp["s5_plugin_hot_load"], 16) & ~1

    with tempfile.TemporaryDirectory(prefix="s5-burst-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin = unpack_dir / "05_postboot1.bin"
        pb3_bin = unpack_dir / "07_postboot3.bin"
        prog_bytes = prog_bin.read_bytes()

        def stock_bytes(va: int, n: int = 4) -> bytes:
            off = va - 0x06280000
            return prog_bytes[off:off + n]

        stock_wait_call  = stock_bytes(VA_BURST_WAIT_CALL)
        stock_start_call = stock_bytes(VA_SHOT_START_CALL)
        stock_end_call   = stock_bytes(VA_SHOT_END_CALL)
        stock_power_off  = stock_bytes(VA_POWER_OFF)

        loads = [
            (prog_bin, 0x06280000),
            (pb1_bin,  0x07267000),
            (pb3_bin,  0x07707000),
        ]

        sd_template: dict[str, bytes] = {
            "A:\\S5_DK.BIN":       mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":  b"burst.s5p\n",
            "A:\\MODS\\burst.s5p": burst_bytes,
        }

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_burst") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            sd = dict(sd_template)
            sd["A:\\S5_UD_A.BIN"] = vq.make_debug_kv_bytes(1)
            vg = vq.OpenVGCanvas(960, 640)
            h, _c, canvas = vq.make_hle(sd, vg)

            cur_tick_ms = [10000]
            stock_wait_ret = [4]
            shot_end_calls = [0]
            refuse_drive_a_write = [False]

            def sync_tick() -> None:
                g.wmem(ADDR_RTOS_TICK_MS, struct.pack("<I", cur_tick_ms[0]))

            def hle_wait_vd(g_in: vq.GDB) -> None:
                g_in.wreg(0, stock_wait_ret[0])

            def hle_shot_start(g_in: vq.GDB) -> None:
                g_in.wreg(0, 0)

            def hle_shot_end(g_in: vq.GDB) -> None:
                shot_end_calls[0] += 1
                ram_vd = struct.unpack("<I", g_in.rmem(ADDR_RAM_WAIT_VD, 4))[0] & 0xFF
                g_in.wmem(ADDR_REMAIN_VD, struct.pack("<I", ram_vd))
                idx = struct.unpack("<I", g_in.rmem(ADDR_SHOT_INDEX, 4))[0]
                g_in.wmem(ADDR_SHOT_INDEX, struct.pack("<I", idx + 1))
                g_in.wreg(0, 0x12345678)

            orig_fs_open = h[0x067DC0D4]

            def hle_fs_open_guard(g_in: vq.GDB) -> None:
                if refuse_drive_a_write[0]:
                    drv = g_in.rreg(0)
                    mode = g_in.rreg(3)
                    path = g_in.rmem(g_in.rreg(2), 64).split(b"\x00", 1)[0].decode("ascii", errors="replace")
                    if drv == 1 and mode != 0x0001 and "S5_DK.LOG" in path.upper():
                        g_in.wreg(0, 0xA406)
                        return
                orig_fs_open(g_in)

            h[VA_BURST_WAIT_FN] = hle_wait_vd
            h[VA_SHOT_START_FN] = hle_shot_start
            h[VA_SHOT_END_FN]   = hle_shot_end
            h[0x067DC0D4]       = hle_fs_open_guard

            stop_points = [
                0x064759CA, 0x06642F60, 0x0685942E,
                VA_BURST_WAIT_NEXT, VA_SHOT_START_NEXT, VA_SHOT_END_NEXT,
            ]
            for a in list(h) + stop_points:
                g.bp(a)

            sync_tick()

            def key(b0: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(MAIN_SP + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, MAIN_SP, {0x06642F60}, h)
                assert rv == 1

            def set_shot_mode(drive_sub: int) -> None:
                # 0x064A8870 checks: [0]==0x300, [1]==drive_sub (3=H,2=M,1=L), [2]!=0, [3]==1
                g.wmem(SCRATCH_MODE_INFO, struct.pack("<4I", 0x300, drive_sub, 1, 1))

            def call_wait_vd(drive_sub: int, is_eshut: int, is_afc: int, orig_vd: int) -> int:
                set_shot_mode(drive_sub)
                g.wmem(ADDR_SHUTTER_TYPE, struct.pack("<H", 1 if is_eshut else 0))
                stock_wait_ret[0] = orig_vd
                _, rv = vq.run_thumb(
                    g, VA_BURST_WAIT_CALL, MAIN_SP, {VA_BURST_WAIT_NEXT}, h,
                    r0=SCRATCH_MODE_INFO, r1=is_eshut, r2=is_afc, r3=0,
                )
                g.wmem(ADDR_RAM_WAIT_VD, struct.pack("<I", rv))
                return rv

            def sim_burst(frames: int, busy_ms: int, wait_ms: int, drive_sub: int = 3,
                          is_eshut: int = 1, is_afc: int = 0, orig_vd: int = 4) -> int:
                g.wmem(ADDR_SHOT_INDEX, struct.pack("<I", 0))
                used_vd = orig_vd
                for f in range(frames):
                    if f > 0:
                        cur_tick_ms[0] += wait_ms
                        sync_tick()
                    # Real DC-S5 firmware invokes 0x064A847C on EVERY burst frame (#0, #1, ...)
                    used_vd = call_wait_vd(drive_sub, is_eshut, is_afc, orig_vd)
                    vq.run_thumb(g, VA_SHOT_START_CALL, MAIN_SP, {VA_SHOT_START_NEXT}, h, r0=f)
                    cur_tick_ms[0] += busy_ms
                    sync_tick()
                    _, rc_end = vq.run_thumb(g, VA_SHOT_END_CALL, MAIN_SP, {VA_SHOT_END_NEXT}, h, r0=0, r1=f)
                    assert rc_end == 0x12345678, f"hook_shot_end clobbered return value: 0x{rc_end:08X}"
                return used_vd

            # ------------------------------------------------------------------
            # Test 1: Boot burst.s5p, verify 3 hooks & OpenVG UI
            # ------------------------------------------------------------------
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, MAIN_SP, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "burst.s5p", f"Load failed: {led}"
            assert led["trace"] == "B", f"Expected trace 'B', got {led['trace']!r}"
            plg_base = led["records"][0]["load_base"]
            assert g.rmem(VA_BURST_WAIT_CALL, 4) != stock_wait_call, "0x064A847C not hooked!"
            assert g.rmem(VA_SHOT_START_CALL, 4) != stock_start_call, "0x064A7428 not hooked!"
            assert g.rmem(VA_SHOT_END_CALL, 4) != stock_end_call, "0x064A64D6 not hooked!"

            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            vg_pre = canvas.snapshot_vg_state()
            vq.run_thumb(g, 0x064C3CDA, MAIN_SP, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak on burst UI!"
            u_st = vq.read_ui_state(g, int(exp["g_ui_state"], 16))
            assert u_st["vg_err_cnt"] == 0, f"OpenVG error count non-zero: {u_st}"
            canvas.save_png(DEVKIT_ROOT / "out" / "burst_ui.png")
            print("[PASS] QEMU Test 1 (Boot burst.s5p + 3 Hooks + OpenVG UI): trace='B', 0 VG leaks -> out/burst_ui.png")

            # ------------------------------------------------------------------
            # Test 2: Stock Mode (mode=0) Baseline Telemetry (6.67 fps / 150.0 ms)
            # ------------------------------------------------------------------
            key(K_SET); key(K_SET); key(K_SET)  # cycle mode: 1 (0VD) -> 2 -> 3 -> 0 (Stock 4VD)
            used0 = sim_burst(frames=5, busy_ms=85, wait_ms=65, orig_vd=4)
            assert used0 == 4, f"Expected stock mode wait_vds=4, got {used0}"
            print("[PASS] QEMU Test 2 (Stock Mode 0 Baseline): Burst-H AFS E-SH wait_vds=4, 5 frames @ 150.0ms (6.67fps)")

            # ------------------------------------------------------------------
            # Test 3: Unlocked Modes (mode=1/2/3 -> 0/1/2 VDs) + 0VD Burst (11.90 fps / 84.0 ms)
            # ------------------------------------------------------------------
            key(K_SET)  # mode -> 1 (0VD)
            assert call_wait_vd(3, 1, 0, 4) == 0, "Mode 1 (0VD) did not return 0!"
            key(K_SET)  # mode -> 2 (1VD)
            assert call_wait_vd(3, 1, 0, 4) == 1, "Mode 2 (1VD) did not return 1!"
            key(K_SET)  # mode -> 3 (2VD)
            assert call_wait_vd(3, 1, 0, 4) == 2, "Mode 3 (2VD) did not return 2!"
            assert call_wait_vd(3, 1, 0, 0) == 0, "Mode 3 must never raise orig_vd=0!"
            key(K_SET); key(K_SET)  # mode -> 0 -> 1 (0VD)

            cur_tick_ms[0] += 5000
            sync_tick()
            used1 = sim_burst(frames=5, busy_ms=84, wait_ms=0, orig_vd=4)
            assert used1 == 0, f"Expected unlocked mode 1 wait_vds=0, got {used1}"
            print("[PASS] QEMU Test 3 (Unlocked Modes 0/1/2 VD): 0VD=0, 1VD=1, 2VD=2; 5 frames @ 84.0ms (11.90fps)")

            # ------------------------------------------------------------------
            # Test 4: Safety Passthrough (M-SH, AFC, Burst-M, Burst-L untouched)
            # ------------------------------------------------------------------
            assert call_wait_vd(3, 0, 0, 1) == 1, "Mechanical shutter Burst-H must stay 1!"
            assert call_wait_vd(3, 1, 1, 0) == 0, "E-SH Burst-H AFC must stay 0!"
            assert call_wait_vd(2, 1, 0, 6) == 6, "E-SH Burst-M must stay 6!"
            assert call_wait_vd(1, 1, 0, 24) == 24, "E-SH Burst-L must stay 24!"
            print("[PASS] QEMU Test 4 (Safety Passthrough): M-SH=1, AFC=0, Burst-M=6, Burst-L=24 untouched")

            # ------------------------------------------------------------------
            # Test 5: Unified A:\S5_DK.LOG Telemetry + Clear Records + B:\S5_DK.LOG Failover (zero BURST.LOG)
            # ------------------------------------------------------------------
            vq.run_thumb(g, 0x064C3CDA, MAIN_SP, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            canvas.save_png(DEVKIT_ROOT / "out" / "burst_ui.png")

            # Close menu -> flushes unified A:\S5_DK.LOG (containing burst ring-log telemetry)
            key(0x2000)
            assert "A:\\BURST.LOG" not in sd and "B:\\BURST.LOG" not in sd, "BURST.LOG must not be written!"
            assert "A:\\S5_DK.LOG" in sd, "Unified A:\\S5_DK.LOG was not written!"
            log_txt = sd["A:\\S5_DK.LOG"].decode("utf-8", errors="replace")
            assert "[burst] S1 vd=4->4 avg=150.0ms 6.67fps" in log_txt, (
                f"Stock session missing/mismatch in unified S5_DK.LOG:\n{log_txt}"
            )
            assert "[burst] S2 vd=4->0 avg=84.0ms 11.90fps" in log_txt, (
                f"Unlocked session missing/mismatch in unified S5_DK.LOG:\n{log_txt}"
            )

            # Re-open menu -> Row 3 ("清空测速记录") -> verify cleared state + B:\S5_DK.LOG failover!
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            key(K_DOWN)   # Row 1 (INFO)
            key(K_DOWN)   # Row 2 (INFO)
            key(K_DOWN)   # Row 3 ("清空测速记录")
            key(K_SET)
            refuse_drive_a_write[0] = True
            key(0x2000)   # Close menu -> A:\S5_DK.LOG refused -> falls back to B:\S5_DK.LOG
            refuse_drive_a_write[0] = False
            assert "B:\\S5_DK.LOG" in sd and b"S5_CORE_V3_UI_OK\n" in sd["B:\\S5_DK.LOG"], (
                "Unified B:\\S5_DK.LOG failover was not written!"
            )
            # Re-simulate a fresh burst after clear -> session_id MUST restart from S1!
            cur_tick_ms[0] += 5000
            sync_tick()
            sim_burst(frames=2, busy_ms=84, wait_ms=0, orig_vd=4)
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            key(0x2000)
            post_clear_log = sd["A:\\S5_DK.LOG"].decode("utf-8", errors="replace")
            assert "[burst] S1 vd=4->0 avg=84.0ms 11.90fps" in post_clear_log, (
                f"Expected cleared burst state restarting at S1:\n{post_clear_log}"
            )
            print("[PASS] QEMU Test 5 (Unified S5_DK.LOG Telemetry + Clear Restart S1 + B:\\ Failover, 0 BURST.LOG): PASS!")

            # ------------------------------------------------------------------
            # Test 6: ABI v3 Hot-Unload + Hot-Reload + Core dram_sleep Teardown
            # ------------------------------------------------------------------
            name_va = 0x0A003100
            g.wmem(name_va, b"burst.s5p\x00")
            _, ul_rc = vq.run_thumb(g, unload_fn, MAIN_SP, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert ul_rc == 0, f"s5_plugin_unload('burst.s5p') failed: rc={ul_rc}"
            led_u = vq.read_ledger(g, ledger_addr)
            assert led_u["records"][0]["status"] == S5_PLG_UNLOADED, f"Expected S5_PLG_UNLOADED(7), got {led_u}"
            assert g.rmem(plg_base, 128) == b"\x00" * 128, "Plugin arena not zeroed after hot-unload!"
            assert g.rmem(VA_BURST_WAIT_CALL, 4) == stock_wait_call, "0x064A847C not restored on unload!"
            assert g.rmem(VA_SHOT_START_CALL, 4) == stock_start_call, "0x064A7428 not restored on unload!"
            assert g.rmem(VA_SHOT_END_CALL, 4) == stock_end_call, "0x064A64D6 not restored on unload!"

            # Hot-reload burst.s5p and verify hooks re-installed cleanly
            stage_va = 0x0A010000
            g.wmem(stage_va, burst_bytes)
            sp_hl = 0x0A002FE0
            g.wmem(sp_hl, struct.pack("<II", 0, 0))
            _, hl_rc = vq.run_thumb(
                g, hot_load_fn, sp_hl, {RET_TRAP}, h,
                r0=name_va, r1=stage_va, r2=len(burst_bytes), r3=0, lr=RET_TRAP,
            )
            assert hl_rc == 0, f"s5_plugin_hot_load('burst.s5p') failed: rc={hl_rc}"
            assert g.rmem(VA_BURST_WAIT_CALL, 4) != stock_wait_call, "0x064A847C not re-hooked on reload!"
            assert g.rmem(VA_SHOT_START_CALL, 4) != stock_start_call, "0x064A7428 not re-hooked on reload!"
            assert g.rmem(VA_SHOT_END_CALL, 4) != stock_end_call, "0x064A64D6 not re-hooked on reload!"

            # Trigger Core dram_sleep (S5_DEINIT_POWER_OFF + s5_hook_remove_all + env->loaded=0)
            g.wmem(VA_POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(VA_POWER_OFF + 4)
            vq.run_thumb(g, VA_POWER_OFF, MAIN_SP, {VA_POWER_OFF + 4}, h, lr=RET_TRAP)

            assert g.rmem(VA_BURST_WAIT_CALL, 4) == stock_wait_call, "0x064A847C not restored on dram_sleep!"
            assert g.rmem(VA_SHOT_START_CALL, 4) == stock_start_call, "0x064A7428 not restored on dram_sleep!"
            assert g.rmem(VA_SHOT_END_CALL, 4) == stock_end_call, "0x064A64D6 not restored on dram_sleep!"
            assert g.rmem(VA_POWER_OFF, 4) == stock_power_off, "0x0644F9BE not restored on dram_sleep!"
            env_loaded = g.rmem(0x070FC000 + 0x0C, 1)[0]
            assert env_loaded == 0, f"Expected env->loaded==0 after dram_sleep teardown, got {env_loaded}"
            print("[PASS] QEMU Test 6 (Hot-Unload + Hot-Reload + Core dram_sleep): 0-byte leak, all 3 hooks restored!")

        # ------------------------------------------------------------------
        # Test 7: Fail-Closed Runtime Fingerprint Guard
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_bad_fp") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)
            h_fp, _c_fp, _cv_fp = vq.make_hle(dict(sd_template), None)
            # Corrupt stock prologue at VA_BURST_WAIT_FN (0x064A7FFA)
            g.wmem(VA_BURST_WAIT_FN, b"\x00\xbf\x00\xbf")
            for a in list(h_fp) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, MAIN_SP, {0x064759CA}, h_fp, r0=0x0A003000)
            led_fp = vq.read_ledger(g, ledger_addr)
            assert led_fp["loaded_count"] == 0, f"Expected fail-closed loaded_count==0, got {led_fp}"
            assert led_fp["records"][0]["status"] == 6 and led_fp["records"][0]["init_rc"] == -3, (
                f"Expected S5_PLG_ERR_INIT(6) rc=-3 on bad fingerprint, got {led_fp}"
            )
            assert g.rmem(VA_BURST_WAIT_CALL, 4) == stock_wait_call
            assert g.rmem(VA_SHOT_START_CALL, 4) == stock_start_call
            assert g.rmem(VA_SHOT_END_CALL, 4) == stock_end_call
            print("[PASS] QEMU Test 7 (Runtime Fingerprint Fail-Closed): mismatched prologue rejected with rc=-3 and 0 hooks")

        print("\n--- Sample Unified A:\\S5_DK.LOG (first 25 lines) ---")
        for line in log_txt.splitlines()[:25]:
            print("  " + line)

    dt = round(time.perf_counter() - t0, 2)
    print(f"[DONE] ALL 7/7 burst.s5p Cortex-A7 QEMU E2E TESTS PASSED in {dt}s!")


if __name__ == "__main__":
    main()
