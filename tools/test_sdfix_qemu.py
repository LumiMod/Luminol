#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for sd_fix.s5p (ABI v3).

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + sd_fix.s5p against real stock
MC801 V2.90 03_program.bin instructions (ZERO circular validation):

  1. Fastboot + Deferred Hot-Upgrade (`SDD_Ioctl 0x33`) + Slot 1 Cache (`0x41 -> 0x21`):
     - Verifies `on_register()` performs 0 `SDD_Ioctl` calls (ABI v3 < 1 ms fastboot).
     - Pumps `s5_sched` +60 ms: verifies `SDD_Ioctl(0x08AB07A4, 0x33, 3->2, 0)` upgrades
       UHS-I Slot 1 from `0x04` (200 mA) to `0x24` (600 mA) and normalizes `0x08AB07A0` -> `0x21`.
  2. Real Stock `0x064BBE66..0x064BBEA2` (`Sdds_SDInit` Group 4 loop):
     - Runs the actual stock `03_program.bin` Group 4 fallback instructions with `r5=0x40`:
       * UHS-I 800 mA card (`0x40->0x16`, `0x30->0`): stock `0x064BBE7E..9E` writes `0x34`!
       * UHS-I 400 mA card (`0x40/30/20->0x16`, `0x10->0`): writes `0x14`!
       * 200 mA-only card (all `0x16`): stock `0x064BBE8A..9E` zeroes high nibble -> `0x04`!
       * UHS-II 2.88 W card (`0x40->0`): writes `0x46` untouched!
  3. Slot 1 Re-Init Hook (`0x063CA3AE`) + Post-Return Deferred Cache Fix:
     - Verifies re-init with `arg1=0x41` schedules deferred normalization back to `0x21`.
  4. Playback UHS-I False-Positive UHS-II Remount Guard (`0x064335AA -> 0x06427E60`):
     - Default ON skips `mode=2` for Slot 1 UHS-I (`OCR[29]=0`) and Slot 2 (UHS-I only).
     - Preserves 100% passthrough for real UHS-II cards (`OCR[29]=1`), `mode=1`, and when toggled OFF.
  5. Wi-Fi/BT Coexistence Hook (`0x063E5EF4`) + OpenVG UI Render:
     - Default OFF passes `mode=1` through; experimental ON skips `mode=1` and passes `mode=0`.
     - Verifies `SD卡加速` renders with 0 OpenVG leaks -> `out/sdfix_ui.png`.
  6. Hot-Unload Restoration:
     - Hot-unload restores `SDD_Ioctl(0x33, 0)` (200 mA), `0x08AB07A0=0x41`, and all 4 stock BLs byte-exact.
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

RET_TRAP = 0x0A003F00

K_DOWN   = 0x00000008
K_CENTER = 0x00000010
K_BACK   = 0x00000020

VA_SDD_IOCTL         = 0x063BFE16
VA_SDDS_SET_FUNC     = 0x064BB53A
VA_SD_SET_UHS_MODE   = 0x063E5E1A
VA_FS_SET_BUS_MODE   = 0x06427E60

VA_HOOK_GRP4_ENTRY   = 0x064BBE66
VA_HOOK_GRP4_BL      = 0x064BBE6A
VA_HOOK_GRP4_EXIT    = 0x064BBEA2
VA_HOOK_S1_BL        = 0x063CA3AE
VA_HOOK_WIFI_BL      = 0x063E5EF4
VA_HOOK_PB_BL        = 0x064335AA

VA_SLOT1_HANDLE      = 0x08AB07A4
VA_SLOT2_HANDLE      = 0x08AB076C
VA_SLOT1_CTX         = 0x08AF57C8
VA_SLOT2_CTX         = 0x08AF5BF0
VA_SLOT1_MODE_CACHE  = 0x08AB07A0
VA_WIFI_UHS_REFCNT   = 0x08A67056
VA_RTOS_TICK_MS      = 0x08AB6394


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for sd_fix.s5p"))
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    sdfix_bin = args.mods_dir / "sd_fix.s5p"
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1

    with tempfile.TemporaryDirectory(prefix="s5-sdfix-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        prog_bytes = (unpack_dir / "03_program.bin").read_bytes()

        def stock_prog(va: int, n: int = 4) -> bytes:
            off = va - 0x06280000
            return prog_bytes[off : off + n]

        stock_grp4_bl = stock_prog(VA_HOOK_GRP4_BL)
        stock_s1_bl   = stock_prog(VA_HOOK_S1_BL)
        stock_wifi_bl = stock_prog(VA_HOOK_WIFI_BL)
        stock_pb_bl   = stock_prog(VA_HOOK_PB_BL)

        loads = [
            (unpack_dir / "03_program.bin",   0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]
        sd = {
            "A:\\S5_DK.BIN":       mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":  b"sd_fix.s5p\n",
            "A:\\MODS\\sd_fix.s5p": sdfix_bin.read_bytes(),
        }

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_sdfix") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            # Seed realistic live DC-S5 Slot 1 (UHS-I SDR50 stuck at 200 mA + stale 0x41 cache) & empty Slot 2
            g.wmem(VA_SLOT1_HANDLE, struct.pack("<IBBBB", VA_SLOT1_CTX, 1, 0, 0, 0))
            g.wmem(VA_SLOT2_HANDLE, struct.pack("<IBBBB", VA_SLOT2_CTX, 2, 0, 0, 0))
            ctx1 = bytearray(0x420)
            struct.pack_into("<I", ctx1, 0x008, 124735488)
            ctx1[0x031] = 0xC1  # OCR[31:24]: Ready+SDXC+S18A, OCR[29](0x20)=0 (UHS-I card)
            ctx1[0x04E] = 0x0B
            struct.pack_into("<I", ctx1, 0x0E4, 1)
            struct.pack_into("<I", ctx1, 0x0E8, 0x04)  # SDR50 + 200 mA bug!
            ctx1[0x34C] = 0
            g.wmem(VA_SLOT1_CTX, bytes(ctx1))
            g.wmem(VA_SLOT2_CTX, bytes(0x420))
            g.wmem(VA_SLOT1_MODE_CACHE, struct.pack("<I", 0x41))
            g.wmem(VA_WIFI_UHS_REFCNT, struct.pack("<H", 0))
            g.wmem(VA_RTOS_TICK_MS, struct.pack("<I", 1000))

            vg = vq.OpenVGCanvas(960, 640)
            h, _c, canvas = vq.make_hle(sd, vg)

            ioctl_calls: list[tuple[int, int, int]] = []
            max_supported_ioctl_lvl = [2]  # 600 mA max for Slot 1 in Test 1

            def hle_sdd_ioctl(gdb: vq.GDB) -> None:
                hdl, cmd, arg1 = gdb.rreg(0), gdb.rreg(1), gdb.rreg(2)
                ioctl_calls.append((hdl, cmd, arg1))
                if cmd == 0x33:
                    ctx_va = struct.unpack("<I", gdb.rmem(hdl, 4))[0]
                    if arg1 == 0 or arg1 <= max_supported_ioctl_lvl[0]:
                        cur_e8 = struct.unpack("<I", gdb.rmem(ctx_va + 0xE8, 4))[0]
                        new_e8 = (cur_e8 & ~0xF0) | ((arg1 & 0xF) << 4)
                        gdb.wmem(ctx_va + 0xE8, struct.pack("<I", new_e8))
                        gdb.wreg(0, 0)
                    else:
                        gdb.wreg(0, 0x16)
                elif cmd == 0x06:
                    gdb.wreg(0, 0)
                else:
                    gdb.wreg(0, 0)

            grp4_calls: list[int] = []
            grp4_accept_set: set[int] = set()

            def hle_sdds_set_func(gdb: vq.GDB) -> None:
                val = gdb.rreg(1)
                grp4_calls.append(val)
                gdb.wreg(0, 0 if val in grp4_accept_set else 0x16)

            wifi_calls: list[int] = []

            def hle_sd_set_uhs(gdb: vq.GDB) -> None:
                wifi_calls.append(gdb.rreg(1))
                gdb.wreg(0, 0)

            pb_bus_calls: list[tuple[int, int]] = []

            def hle_fs_set_bus_mode(gdb: vq.GDB) -> None:
                pb_bus_calls.append((gdb.rreg(0), gdb.rreg(1)))
                gdb.wreg(0, 0)

            h[VA_SDD_IOCTL]       = hle_sdd_ioctl
            h[VA_SDDS_SET_FUNC]   = hle_sdds_set_func
            h[VA_SD_SET_UHS_MODE] = hle_sd_set_uhs
            h[VA_FS_SET_BUS_MODE] = hle_fs_set_bus_mode

            for a in list(h) + [
                0x064759CA, 0x06642F60, 0x0685942E, 0x06475E66,
                VA_HOOK_GRP4_EXIT, VA_HOOK_S1_BL + 4, VA_HOOK_WIFI_BL + 4, VA_HOOK_PB_BL + 4,
            ]:
                g.bp(a)

            def key(b0: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            def tick_hb(ms: int) -> None:
                g.wmem(VA_RTOS_TICK_MS, struct.pack("<I", ms))
                vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)

            # ------------------------------------------------------------------
            # Test 1: Boot sd_fix.s5p (0 I/O in on_register) -> Deferred Hot-Upgrade + Cache Fix
            # ------------------------------------------------------------------
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "sd_fix.s5p", f"Load failed: {led}"
            assert led["trace"] == "K", f"Expected trace 'K', got {led['trace']!r}"
            assert len(ioctl_calls) == 0, f"on_register MUST NOT invoke SDD_Ioctl synchronously: {ioctl_calls}"

            # Advance heartbeat >= 50 ms so deferred job executes
            tick_hb(1060)
            tick_hb(1120)
            assert ioctl_calls == [(VA_SLOT1_HANDLE, 0x33, 3), (VA_SLOT1_HANDLE, 0x33, 2)], (
                f"Expected deferred SDD_Ioctl 0x33 fallback 3->2, got {ioctl_calls}"
            )
            e8_now = struct.unpack("<I", g.rmem(VA_SLOT1_CTX + 0xE8, 4))[0]
            c1_now = struct.unpack("<I", g.rmem(VA_SLOT1_MODE_CACHE, 4))[0]
            assert e8_now == 0x24, f"Expected Slot 1 mode 0x24 (SDR50+600mA), got 0x{e8_now:02X}"
            assert c1_now == 0x21, f"Expected Slot 1 cache 0x21, got 0x{c1_now:02X}"
            print("[PASS] Test 1 (Fastboot + Deferred Upgrade): 0 sync ioctl, SDD_Ioctl 0x33 (3->2) => 0x24 (600mA), cache 0x41->0x21 OK")

            # ------------------------------------------------------------------
            # Test 2: Real Stock 0x064BBE66..0x064BBEA2 Group 4 Fallback Machine Code
            # ------------------------------------------------------------------
            def run_real_grp4(init_e8: int, accept: set[int]) -> tuple[list[int], int]:
                grp4_calls.clear()
                grp4_accept_set.clear()
                grp4_accept_set.update(accept)
                g.wmem(VA_SLOT1_CTX + 0xE8, struct.pack("<I", init_e8))
                # Set r4=ctx, r5=0x40, r8=handle matching exact state before 0x064BBE66
                g.wreg(4, VA_SLOT1_CTX)
                g.wreg(5, 0x40)
                g.wreg(8, VA_SLOT1_HANDLE)
                vq.run_thumb(g, VA_HOOK_GRP4_ENTRY, 0x0A002FE0, {VA_HOOK_GRP4_EXIT}, h)
                return list(grp4_calls), struct.unpack("<I", g.rmem(VA_SLOT1_CTX + 0xE8, 4))[0]

            c_a, e8_a = run_real_grp4(0x04, {0x30, 0x20, 0x10})
            assert c_a == [0x40, 0x30] and e8_a == 0x34, f"Case A (800mA) failed: calls={c_a}, e8=0x{e8_a:02X}"

            c_b, e8_b = run_real_grp4(0x04, {0x10})
            assert c_b == [0x40, 0x30, 0x20, 0x10] and e8_b == 0x14, f"Case B (400mA) failed: calls={c_b}, e8=0x{e8_b:02X}"

            c_c, e8_c = run_real_grp4(0x24, set())
            assert c_c == [0x40, 0x30, 0x20, 0x10] and e8_c == 0x04, f"Case C (200mA) failed: calls={c_c}, e8=0x{e8_c:02X}"

            c_d, e8_d = run_real_grp4(0x06, {0x40})
            assert c_d == [0x40] and e8_d == 0x46, f"Case D (UHS-II 2.88W) failed: calls={c_d}, e8=0x{e8_d:02X}"
            print("[PASS] Test 2 (Real Stock 0x064BBE66..A2 Group 4): 800mA=0x34, 400mA=0x14, 200mA=0x04, UHS-II=0x46 ALL PASS!")

            # ------------------------------------------------------------------
            # Test 3: Slot 1 Re-Init Hook (0x063CA3AE) + Deferred Cache Re-Normalization
            # ------------------------------------------------------------------
            g.wmem(VA_SLOT1_MODE_CACHE, struct.pack("<I", 0x41))
            vq.run_thumb(g, VA_HOOK_S1_BL, 0x0A002FE0, {VA_HOOK_S1_BL + 4}, h,
                         r0=VA_SLOT1_HANDLE, r1=6, r2=0x41, r3=0)
            # Simulate caller @ 0x063CA3F0 writing stale 0x41 right after BL returns
            g.wmem(VA_SLOT1_MODE_CACHE, struct.pack("<I", 0x41))
            tick_hb(1200)
            assert struct.unpack("<I", g.rmem(VA_SLOT1_MODE_CACHE, 4))[0] == 0x21, (
                "Slot 1 re-init deferred cache fix did not restore 0x21!"
            )
            print("[PASS] Test 3 (Slot 1 Re-Init Hook 0x063CA3AE): post-return 0x41 -> 0x21 deferred normalization OK")

            # ------------------------------------------------------------------
            # Test 4: Playback UHS-I False-Positive UHS-II Remount Guard (0x064335AA)
            # ------------------------------------------------------------------
            pb_bus_calls.clear()
            # 4a: Slot 1 UHS-I (OCR[29]=0) mode=2 -> SKIPPED (saves ~600 ms power-cycle!)
            vq.run_thumb(g, VA_HOOK_PB_BL, 0x0A002FE0, {VA_HOOK_PB_BL + 4}, h, r0=0, r1=2)
            # 4b: Slot 2 (physically UHS-I only) mode=2 -> SKIPPED
            vq.run_thumb(g, VA_HOOK_PB_BL, 0x0A002FE0, {VA_HOOK_PB_BL + 4}, h, r0=1, r1=2)
            assert pb_bus_calls == [], f"UHS-I Slot 1 & Slot 2 mode=2 must be skipped, got {pb_bus_calls}"

            # 4c: Slot 1 mode=1 -> PASSTHROUGH
            vq.run_thumb(g, VA_HOOK_PB_BL, 0x0A002FE0, {VA_HOOK_PB_BL + 4}, h, r0=0, r1=1)
            # 4d: Real UHS-II card downclocked to UHS-I (OCR[29]=1 -> 0xE1) mode=2 -> PASSTHROUGH!
            g.wmem(VA_SLOT1_CTX + 0x031, b"\xE1")
            vq.run_thumb(g, VA_HOOK_PB_BL, 0x0A002FE0, {VA_HOOK_PB_BL + 4}, h, r0=0, r1=2)
            # 4e: Unpopulated OCR (0x00, bit7 Ready==0) fails safe -> PASSTHROUGH!
            g.wmem(VA_SLOT1_CTX + 0x031, b"\x00")
            vq.run_thumb(g, VA_HOOK_PB_BL, 0x0A002FE0, {VA_HOOK_PB_BL + 4}, h, r0=0, r1=2)
            g.wmem(VA_SLOT1_CTX + 0x031, b"\xC1")  # restore UHS-I OCR
            assert pb_bus_calls == [(0, 1), (0, 2), (0, 2)], f"Expected passthrough [(0,1),(0,2),(0,2)], got {pb_bus_calls}"
            print("[PASS] Test 4 (Playback UHS-II Guard 0x064335AA): UHS-I Slot1/Slot2 skipped, UHS-II(OCR29=1)/OCR=0/mode=1 passthrough OK")

            # ------------------------------------------------------------------
            # Test 5: Wi-Fi Coexistence Hook (0x063E5EF4) + Playback Toggle OFF + OpenVG UI
            # ------------------------------------------------------------------
            wifi_calls.clear()
            vq.run_thumb(g, VA_HOOK_WIFI_BL, 0x0A002FE0, {VA_HOOK_WIFI_BL + 4}, h, r0=0x08B00000, r1=1)
            assert wifi_calls == [1], f"Default OFF must passthrough Wi-Fi downgrade, got {wifi_calls}"

            # Open Luminol UI -> render -> toggle Row 2 (回放误重挂修复) OFF, Row 3 (WiFi保持UHS-II) ON
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            vg_pre = canvas.snapshot_vg_state()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak on sd_fix UI!"
            canvas.save_png(DEVKIT_ROOT / "out" / "sdfix_ui.png")

            key(K_DOWN); key(0)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # Row 2 (回放误重挂修复) -> OFF
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # Row 3 (WiFi保持UHS-II) -> ON
            key(K_BACK)

            pb_bus_calls.clear()
            vq.run_thumb(g, VA_HOOK_PB_BL, 0x0A002FE0, {VA_HOOK_PB_BL + 4}, h, r0=0, r1=2)
            assert pb_bus_calls == [(0, 2)], f"Playback guard OFF must passthrough mode=2, got {pb_bus_calls}"

            wifi_calls.clear()
            vq.run_thumb(g, VA_HOOK_WIFI_BL, 0x0A002FE0, {VA_HOOK_WIFI_BL + 4}, h, r0=0x08B00000, r1=1)
            vq.run_thumb(g, VA_HOOK_WIFI_BL, 0x0A002FE0, {VA_HOOK_WIFI_BL + 4}, h, r0=0x08B00000, r1=0)
            assert wifi_calls == [0], f"Experimental ON must skip mode=1 and pass mode=0, got {wifi_calls}"
            print("[PASS] Test 5 (UI Toggles + Wi-Fi Hook + OpenVG UI): PB OFF passthrough, Wi-Fi ON skip, 0 VG leaks -> out/sdfix_ui.png")

            # ------------------------------------------------------------------
            # Test 6: Hot-Unload Atomic Restoration (200 mA + 0x41 cache + 4 stock BLs)
            # ------------------------------------------------------------------
            ioctl_calls.clear()
            g.wmem(VA_SLOT1_CTX + 0xE8, struct.pack("<I", 0x24))
            g.wmem(0x0A003100, b"sd_fix.s5p\x00")
            _, urc = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=0x0A003100, lr=RET_TRAP)
            assert urc == 0, f"sd_fix unload failed: {urc}"
            assert (VA_SLOT1_HANDLE, 0x33, 0) in ioctl_calls, f"Unload did not restore 200 mA via ioctl 0x33: {ioctl_calls}"
            assert struct.unpack("<I", g.rmem(VA_SLOT1_CTX + 0xE8, 4))[0] == 0x04, "Slot 1 mode not restored to 0x04!"
            assert struct.unpack("<I", g.rmem(VA_SLOT1_MODE_CACHE, 4))[0] == 0x41, "Slot 1 cache not restored to 0x41!"
            assert g.rmem(VA_HOOK_GRP4_BL, 4) == stock_grp4_bl, "0x064BBE6A BL not restored!"
            assert g.rmem(VA_HOOK_S1_BL, 4)   == stock_s1_bl,   "0x063CA3AE BL not restored!"
            assert g.rmem(VA_HOOK_WIFI_BL, 4) == stock_wifi_bl, "0x063E5EF4 BL not restored!"
            assert g.rmem(VA_HOOK_PB_BL, 4)   == stock_pb_bl,   "0x064335AA BL not restored!"
            print("[PASS] Test 6 (Clean Hot-Unload): 200 mA restored, cache 0x41 restored, all 4 stock BLs byte-exact!")

    print(f"[DONE] ALL 6/6 sd_fix.s5p Cortex-A7 QEMU E2E TESTS PASSED in {time.perf_counter() - t0:.1f}s")


if __name__ == "__main__":
    main()
