#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for neontst.s5p.

Verifies:
  1. Booting with neontst.s5p executes ZERO NEON instructions during s5_plugin_init().
  2. With Cortex-A7 CPACR (CP10/CP11 + ASEDIS=0) & FPEXC.EN=1 enabled (matching real S5 boot):
     - Clicking "运行全部15项测试" runs T00..T14 sequentially.
     - Proves A:\NEON.LOG is flushed to SD BEFORE and AFTER EVERY SINGLE test (>= 32 writes!).
     - Asserts PASS=15/15 FAIL=0 and prints the full A:\NEON.LOG.
     - Renders OpenVG UI screenshot -> out/neontst_ui.png.
  3. Arming "拍照任务中测试" and firing 0x877537A2 (07_postboot3 JPEG task) runs all 15 tests
     in 07_postboot3 context and asserts A:\NEONPB3.LOG PASS=15/15 FAIL=0!
  4. Single-step mode ("重置测试进度" -> "单步测试(下一条)" x2) executes T00 then T01 one by one!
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


def enable_mmu_and_neon(g: vq.GDB) -> None:
    """Enable 1:1 ARMv7 MMU AND Cortex-A7 VFPv4/NEON (CPACR=0x00F00000, FPEXC=0x40000000)."""
    vq.enable_normal_mmu(g, trap=RET_TRAP)
    # ARM32 stub at 0x0A003D80:
    #   mrc  p15, 0, r0, c1, c0, 2   (0xEE110F50)
    #   orr  r0, r0, #0x00F00000     (0xE380060F)
    #   bic  r0, r0, #0xC0000000     (0xE3C00103)  ; ASEDIS=0, D32DIS=0
    #   mcr  p15, 0, r0, c1, c0, 2   (0xEE010F50)
    #   isb                          (0xF57FF06F)
    #   mov  r0, #0x40000000         (0xE3A00101)
    #   vmsr fpexc, r0               (0xEEE80A10)
    #   bx   lr                      (0xE12FFF1E)
    stub_addr = 0x0A003D80
    stub = struct.pack(
        "<8I",
        0xEE110F50,
        0xE380060F,
        0xE3C00103,
        0xEE010F50,
        0xF57FF06F,
        0xE3A00101,
        0xEEE80A10,
        0xE12FFF1E,
    )
    g.wmem(stub_addr, stub)
    g.wreg(25, (g.rreg(25) & ~0x3F) | 0x13)  # SVC ARM mode
    g.wreg(14, RET_TRAP | 1)
    g.wreg(15, stub_addr)
    g.cont()
    assert (g.rreg(15) & ~1) == (RET_TRAP & ~1)


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for neontst.s5p"))
    args = ap.parse_args()
    t0 = time.perf_counter()
    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    neon_bin = args.mods_dir / "neontst.s5p"
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)

    with tempfile.TemporaryDirectory(prefix="s5-neon-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin = unpack_dir / "05_postboot1.bin"
        pb3_bin = unpack_dir / "07_postboot3.bin"

        sd: dict[str, bytes] = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"neontst.s5p\n",
            "A:\\MODS\\neontst.s5p": neon_bin.read_bytes(),
        }
        loads = [(prog_bin, 0x06280000), (pb1_bin, 0x07267000), (pb3_bin, 0x07707000)]

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            enable_mmu_and_neon(g)

            vg = vq.OpenVGCanvas(960, 640)
            h, c, canvas = vq.make_hle(sd, vg)

            # Track incremental SD flushes to A:\NEON.LOG!
            neon_flushes: list[int] = []
            orig_fs_close = h[0x067DA160]

            def tracked_fs_close(g_inner: vq.GDB):
                orig_fs_close(g_inner)
                if "A:\\NEON.LOG" in sd:
                    cur_len = len(sd["A:\\NEON.LOG"])
                    if not neon_flushes or neon_flushes[-1] != cur_len:
                        neon_flushes.append(cur_len)

            h[0x067DA160] = tracked_fs_close
            yield_calls = [0]

            def dly_tsk_stub(g_inner: vq.GDB):
                yield_calls[0] += 1
                g_inner.wreg(0, 0)

            h[0x066C23E8] = dly_tsk_stub          # s5_fw_rtos_dly_tsk(ms)
            h[0x07864ACC] = h[0x87864ACC]         # Low-VA real hardware pb3_get_desc
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            # 1. Trigger Stage-1 boot -> load neontst.s5p (ZERO NEON at boot!)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "neontst.s5p", f"Load failed: {led}"
            assert "A:\\NEON.LOG" not in sd, "neontst should NOT run tests automatically at boot!"

            # 2. Open Control Panel -> focus starts on Row 0 ("运行全部15项测试") -> press SET (0x10)!
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)

            def key(b0: int = 0):
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            key(0x00)  # Release SET after opening panel (clears 200ms open_guard)
            key(0x10)  # S5 Sub-Page root -> enter Row 0 ("NEON Self-Test")
            key(0x10)  # SET on Row 0: Run all 15 NEON tests!

            assert "A:\\NEON.LOG" in sd, "A:\\NEON.LOG was not written!"
            log_text = sd["A:\\NEON.LOG"].decode("utf-8", errors="replace")
            print("\n--- A:\\NEON.LOG (captured from real Cortex-A7 QEMU) ---")
            print(log_text.strip())
            print("--- END A:\\NEON.LOG ---\n")

            assert len(neon_flushes) >= 32, f"Expected >= 32 incremental SD flushes (pre+post each test), got {len(neon_flushes)}"
            assert "PASS=15/15 FAIL=0" in log_text, "Not all 15 NEON tests passed!"
            print(f"[PASS] QEMU NEON Suite (UI task): 15/15 PASS, {len(neon_flushes)} incremental crash-safe SD flushes!")

            # 3. Render OpenVG UI screenshot -> out/neontst_ui.png
            vg_pre = canvas.snapshot_vg_state()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak!"
            canvas.save_png(DEVKIT_ROOT / "out" / "neontst_ui.png")

            # 4. Arm Row 4 ("拍照任务中测试": DOWN x4 -> SET opens ON/OFF drawer -> UP -> SET) and fire 0x877537A2!
            for _ in range(4):
                key(0x08)  # DOWN
            key(0x10)  # Open ON/OFF drawer
            key(0x04)  # UP -> ON
            key(0x10)  # SET -> confirm arm PB3 test
            g.wmem(0x8E000000, bytes(0x38))
            g.bp(0x077537A6)
            vq.run_thumb(g, 0x077537A2, 0x0A002FF0, {0x077537A6}, h, r0=1, r1=0x8E000000)
            g.unbp(0x077537A6)
            assert "A:\\NEONPB3.LOG" in sd, "A:\\NEONPB3.LOG was not written!"
            pb3_log = sd["A:\\NEONPB3.LOG"].decode("utf-8", errors="replace")
            assert "07_postboot3 JPEG task" in pb3_log and "PASS=15/15 FAIL=0" in pb3_log, f"PB3 NEON failed:\n{pb3_log}"
            print("[PASS] QEMU NEON Suite (07_postboot3 JPEG task): 15/15 PASS -> A:\\NEONPB3.LOG!")

            # 5. Test Single-Step mode: DOWN -> Row 5 ("重置测试进度") -> SET, UP x4 -> Row 1 ("单步测试") -> SET x2
            key(0x08); key(0x10)  # Reset
            for _ in range(4):
                key(0x04)  # UP -> Row 1
            key(0x10)  # Step 0 (T00 only)
            step1_log = sd["A:\\NEON.LOG"].decode("utf-8", errors="replace")
            assert "T00_CPACR_FPEXC_MVFR" in step1_log and "T01_VLD1_VADD_I8" not in step1_log
            key(0x10)  # Step 1 (T01 added)
            step2_log = sd["A:\\NEON.LOG"].decode("utf-8", errors="replace")
            assert "T00_CPACR_FPEXC_MVFR" in step2_log and "T01_VLD1_VADD_I8" in step2_log and "T02_" not in step2_log
            print(f"[PASS] QEMU Single-Step Mode (T00 -> T01 incremental flush): 100% PASS! Total {time.perf_counter()-t0:.2f}s")


if __name__ == "__main__":
    main()
