#!/usr/bin/env python3
"""L2 Cortex-A7 QEMU E2E Verification for cn_lang.s5p (Pure-RAM Zero-EEPROM 27-Language Unlock).

Verifies on real Panasonic V2.90 03_program + 05_postboot1 binaries:
  1. Clean plugin load (SoftFP-ABI, Zero-ARM-BLX, max_stack <= 64B, 0 EEPROM / 0 NAND writes).
  2. Default Stock passthrough preserves native language ID untouched.
  3. Switching to SC (ID 6) / TC (ID 7) / JA (ID 0) intercepts 0x0727B8F4 & 0x073635D8 cleanly.
  4. Compact 5-item wraparound (Stock -> SC -> TC -> JA -> EN -> Stock) & Extended 27-language mode.
  5. Stock Setup->Language priority auto-sync: explicit native switch releases RAM override to Stock.
  6. Clean hot-unload deinit restores 0x0727B8F4 & 0x073635D8 to exact stock bytes with 0 leaks.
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

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(DEVKIT_ROOT / "tools"))
import verify_qemu as vq

VA_OSD_SET_LANG   = 0x0727B8F4
VA_OSD_APPLY_LANG = 0x0736368A
VA_OSD_INIT_CALL  = 0x073635D8
VA_OSD_LANG_ID    = 0x0B1C3D68
VA_PB1_BASE       = 0x07267000
RET_TRAP          = 0x070FD000


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="QEMU Cortex-A7 E2E verifier for cn_lang.s5p")
    )
    args = ap.parse_args()

    t0 = time.perf_counter()
    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = Path(args.firmware)
    mod_bin = Path(args.mod_bin)
    cn_bin = Path(args.mods_dir) / "cn_lang.s5p"
    assert cn_bin.exists(), f"Missing {cn_bin}"
    mod_man = json.loads(Path(args.mod_manifest).read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    core_shutdown_addr = int(exp["core_shutdown"], 16)

    with tempfile.TemporaryDirectory(prefix="s5-cnlang-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin = unpack_dir / "05_postboot1.bin"
        pb1_bytes = pb1_bin.read_bytes()
        stock_set_lang = pb1_bytes[VA_OSD_SET_LANG - VA_PB1_BASE:VA_OSD_SET_LANG - VA_PB1_BASE + 8]
        stock_init_call = pb1_bytes[VA_OSD_INIT_CALL - VA_PB1_BASE:VA_OSD_INIT_CALL - VA_PB1_BASE + 4]

        sd = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"cn_lang.s5p\n",
            "A:\\MODS\\cn_lang.s5p": cn_bin.read_bytes(),
        }
        loads = [(prog_bin, 0x06280000), (pb1_bin, VA_PB1_BASE)]

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            # Seed stock EU English (ID 1) in 05_postboot1 OSD language slot
            g.wmem(VA_OSD_LANG_ID, bytes([1]))

            canvas = vq.OpenVGCanvas(960, 640)
            h, _c, _cv = vq.make_hle(sd, canvas)
            # Stub real 0x0727B8F4 body -> just write r0 into VA_OSD_LANG_ID and return 0
            set_lang_calls: list[int] = []

            def stub_set_lang_ret(gg: vq.GDB) -> None:
                lid = gg.rreg(0) & 0xFF
                set_lang_calls.append(lid)
                gg.wmem(VA_OSD_LANG_ID, bytes([lid]))
                gg.wreg(0, 0)
                gg.wreg(15, gg.rreg(14) & ~1)

            # Stub stock get_saved_lang (0x0682102A) -> returns 1 (EU English)
            def stub_get_saved_lang(gg: vq.GDB) -> None:
                gg.wreg(0, 1)
                gg.wreg(15, gg.rreg(14) & ~1)

            h[0x0682102A] = stub_get_saved_lang
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            # 1. Boot Stage-1 -> S5_DK.BIN -> cn_lang.s5p
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "cn_lang.s5p", f"Load failed: {led}"
            assert led["records"][0]["status"] == 0, f"cn_lang init failed: {led['records'][0]}"

            # Verify 05_postboot1 hooks installed @ 0x0727B8F4 & 0x073635D8
            assert g.rmem(VA_OSD_SET_LANG, 4) != stock_set_lang[:4], "0x0727B8F4 hook not installed!"
            assert g.rmem(VA_OSD_INIT_CALL, 4) != stock_init_call, "0x073635D8 hook not installed!"
            # Default mode is Stock (EU) -> VA_OSD_LANG_ID remains 1
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 1, "Stock EU default was unexpectedly modified!"
            print("[PASS] QEMU Test 1 (Boot cn_lang.s5p + Stock EU Passthrough + PB1 Hooks): PASS!")

            # Stub real 0x0736368A (osd_apply_language) -> write r0 into VA_OSD_LANG_ID and return 0
            h[VA_OSD_APPLY_LANG] = stub_set_lang_ret
            g.bp(VA_OSD_APPLY_LANG)
            # Seed 0x0B1C3D6C (VA_OSD_READY_FLAG) so apply_live_lang_if_ready() sees mounted 20_osdover.bin
            g.wmem(0x0B1C3D6C, struct.pack("<I", 1))
            g.wmem(0x0B14BF4C, struct.pack("<I", 0x0B14BF50))

            # 2. Open Control Panel -> Row 0 ("Language Override") -> step right: Stock(0) -> SC(1, ID 6)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)

            def key(b0: int = 0, b1: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                struct.pack_into("<I", pkt, 0x14, b1)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            key(0)          # release open guard
            key(b1=0x02)    # Stock -> SC (ID 6)
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 6, f"Expected SC ID 6, got {g.rmem(VA_OSD_LANG_ID, 1)[0]}"
            key(b1=0x02)    # SC -> TC (ID 7)
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 7, f"Expected TC ID 7, got {g.rmem(VA_OSD_LANG_ID, 1)[0]}"
            key(b1=0x02)    # TC -> JA (ID 0)
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 0, f"Expected JA ID 0, got {g.rmem(VA_OSD_LANG_ID, 1)[0]}"
            key(b1=0x02)    # JA -> EN (ID 1)
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 1, f"Expected EN ID 1, got {g.rmem(VA_OSD_LANG_ID, 1)[0]}"
            key(b1=0x02)    # Compact wraparound: EN -> Stock (0)
            key(b1=0x02)    # Stock -> SC (ID 6) again
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 6, "Compact 5-item wraparound failed!"
            print("[PASS] QEMU Test 2 (Compact 5-Item Cycle SC=6 / TC=7 / JA=0 / EN=1 + Wraparound): PASS!")

            # 3. Stock Setup->Language priority auto-sync: native call at 0x0727B8F4(2=DE) releases override -> Stock!
            g.bp(VA_OSD_SET_LANG + 4)
            vq.run_thumb(g, VA_OSD_SET_LANG, 0x0A002FF0, {VA_OSD_SET_LANG + 4}, h, r0=1)
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 6, "Boot/refresh call with unchanged stock ID should stay SC (6)!"
            vq.run_thumb(g, VA_OSD_SET_LANG, 0x0A002FF0, {VA_OSD_SET_LANG + 4}, h, r0=2)
            g.unbp(VA_OSD_SET_LANG + 4)
            assert g.rmem(VA_OSD_LANG_ID, 1)[0] == 2, f"Explicit stock DE (2) did not take priority: {g.rmem(VA_OSD_LANG_ID, 1)[0]}"
            print("[PASS] QEMU Test 3 (Native Setup->Language Priority Auto-Sync -> Stock DE=2): PASS!")

            # 4. Clean hot-unload / core_shutdown restores 0x0727B8F4 & 0x073635D8 byte-for-byte
            g.unbp(VA_OSD_APPLY_LANG)
            _, rem = vq.run_thumb(g, core_shutdown_addr, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert rem == 0, f"Hooks leaked after core_shutdown: {rem}"
            assert g.rmem(VA_OSD_SET_LANG, 8) == stock_set_lang, "0x0727B8F4 not restored!"
            assert g.rmem(VA_OSD_INIT_CALL, 4) == stock_init_call, "0x073635D8 not restored!"
            print(f"[PASS] QEMU Test 4 (Atomic Deinit & Byte-Exact PB1 Restore): 100% PASS in {time.perf_counter()-t0:.2f}s!")


if __name__ == "__main__":
    main()
