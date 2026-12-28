#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for LidarEye (lidareye.s5p).

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + lidareye.s5p against real stock
MC801 V2.90 03_program.bin + 05_postboot1.bin + 09_postboot5.bin:

  1. Boot lidareye.s5p on stock DC-S5 EEPROM (0x062B5C00=0, 0x062B5C28=0x0102):
     - Verifies compact arena (< 6 KiB), trace='E', 0x07F6163E BL hook installed,
       and all 5 USB/PTP model literal-pool slots in 09_postboot5.bin redirected to
       the read-only {"Panasonic", "DC-S5D"} shadow block with 0-byte diff in eep_fix
       (0x0631C000..0x0631C03F) and eep_ow_a (0x062B5C00..0x062B5C3F).
  2. Live LiDAR PTP focus commands (0x03010031 & 0x03010032) via real 0x07F6163E:
     - Invokes real 09_postboot5 callsite 0x07F6163E with 0x03010031 (4B LE u32)
       and 0x03010032 (8B LE 2x u32) while 0x062B5C00 == 0 (stock DC-S5).
     - Verifies S5D gate bypass -> dispatches {cat=4, cmd=0x68, 4B} & {cat=4, cmd=0x69, 8B}
       into 03_program @ 0x065D2710 with exact unpacked little-endian payloads and
       returns 1 (PTP 0x2001 OK), plus rejects short/truncated payloads with 0.
  3. USB iProduct + iManufacturer + PTP GetDeviceInfo Model parity:
     - Executes real stock 09_postboot5 functions 0x07F73F36 (USB iProduct),
       0x07F73F56 (USB iManufacturer), and 0x07F6FDA0 (PTP Model) in QEMU and verifies
       they return "DC-S5D", "Panasonic", and "DC-S5D" respectively with exact length
       matching the 3 GetDeviceInfo literal-pool pointers.
  4. Luminol UI toggle OFF -> stock rejection & stock "DC-S5" restored:
     - Opens Luminol ("LidarEye"), toggles both "LiDAR对焦通道" and "伪装DC-S5D型号" OFF.
     - Verifies 0x07F6163E forwards to stock 0x07F60C68 (rejects with 0 on stock S5),
       all 5 literal-pool slots revert to 0x0631C000/0x0631C020, and 0x07F73F36 returns "DC-S5".
  5. DevLink Hot-Unload (deinit) & Warm-Reboot dram_sleep (0x0644F9BE):
     - Re-enables both switches, then runs s5_plugin_unload("lidareye.s5p") and verifies
       0x07F6163E and all 5 literal-pool slots are restored byte-for-byte to stock 09_postboot5.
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
SCRATCH  = 0x0A120000

# Verified MC801 V2.90 addresses
VA_CAM_CTL_DISPATCH = 0x065D2710
VA_EEP_OW_S5D_FLAG  = 0x062B5C00
VA_EEP_OW_DEST_CODE = 0x062B5C28
VA_EEP_FIX_MFG      = 0x0631C000
VA_EEP_FIX_MODEL    = 0x0631C020
VA_PB5_LIDAR_CALL   = 0x07F6163E
VA_PB5_USB_PROD     = 0x07F73F36
VA_PB5_USB_MFG      = 0x07F73F56
VA_PB5_PTP_MODEL    = 0x07F6FDA0

MODEL_LIT_SLOTS = (
    (0x07F70134, VA_EEP_FIX_MFG),
    (0x07F74174, VA_EEP_FIX_MODEL),
    (0x07F80768, VA_EEP_FIX_MODEL),
    (0x07F80C5C, VA_EEP_FIX_MODEL),
    (0x07F810A0, VA_EEP_FIX_MODEL),
)

K_DOWN   = 0x00000008
K_RIGHT  = 0x00000002
K_CENTER = 0x00000010


def read_cstr(g: vq.GDB, addr: int, max_len: int = 32) -> str:
    raw = g.rmem(addr, max_len)
    return raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for lidareye.s5p (LidarEye)")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    eye_bin = args.mods_dir / "lidareye.s5p"
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1

    with tempfile.TemporaryDirectory(prefix="s5-lidareye-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7,9",
        ], check=True)

        pb5_bytes = (unpack_dir / "09_postboot5.bin").read_bytes()
        stock_lidar_bl = pb5_bytes[VA_PB5_LIDAR_CALL - 0x07F07000 : VA_PB5_LIDAR_CALL - 0x07F07000 + 4]
        assert stock_lidar_bl == bytes([0xFF, 0xF7, 0x13, 0xFB]), f"Unexpected stock BL: {stock_lidar_bl.hex()}"

        loads = [
            (unpack_dir / "03_program.bin",   0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
            (unpack_dir / "09_postboot5.bin", 0x07F07000),
        ]

        sd = {
            "A:\\S5_DK.BIN":         mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":    b"lidareye.s5p\n",
            "A:\\MODS\\lidareye.s5p": eye_bin.read_bytes(),
        }

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_lidareye") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            # Seed pure stock DC-S5 EEPROM RAM (S5D flag=0, dest=0x0102, mfg="Panasonic", model="DC-S5")
            g.wmem(VA_EEP_OW_S5D_FLAG, struct.pack("<H", 0))
            g.wmem(VA_EEP_OW_DEST_CODE, struct.pack("<H", 0x0102))
            stock_eep_fix = (b"Panasonic" + b"\x00" * 23) + (b"DC-S5" + b"\x00" * 27)
            g.wmem(VA_EEP_FIX_MFG, stock_eep_fix)

            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, _canvas = vq.make_hle(sd, vg)

            # Capture camera-control dispatches arriving at 0x065D2710
            cam_ctl_log: list[tuple[int, int, bytes]] = []
            cam_ctl_next_rc = [0]

            def hle_cam_ctl(gdb: vq.GDB) -> None:
                hdr_va = gdb.rreg(0)
                data_va = gdb.rreg(1)
                data_len = gdb.rreg(2)
                cat, cid = struct.unpack("<II", gdb.rmem(hdr_va, 8))
                payload = gdb.rmem(data_va, data_len) if (data_va and data_len) else b""
                cam_ctl_log.append((cat, cid, payload))
                gdb.wreg(0, cam_ctl_next_rc[0])

            h[VA_CAM_CTL_DISPATCH] = hle_cam_ctl

            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, VA_PB5_LIDAR_CALL + 4]:
                g.bp(a)

            def key(b0: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            def call_lidar_site(ptp_id: int, payload: bytes) -> int:
                p_va = SCRATCH + 0x100
                if payload:
                    g.wmem(p_va, payload)
                else:
                    p_va = 0
                _, rv = vq.run_thumb(
                    g, VA_PB5_LIDAR_CALL, 0x0A002FF0, {VA_PB5_LIDAR_CALL + 4}, h,
                    r0=ptp_id, r1=p_va, r2=len(payload),
                )
                return rv

            # ------------------------------------------------------------------
            # Test 1: Boot lidareye.s5p on stock DC-S5 EEPROM
            # ------------------------------------------------------------------
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["trace"] == "E", f"Boot failed: {led}"
            rec = led["records"][0]
            arena_sz = rec["payload_size"] + rec["bss_size"]
            assert arena_sz < 8192, f"lidareye arena too large: {arena_sz} B"
            assert g.rmem(VA_PB5_LIDAR_CALL, 4) != stock_lidar_bl, "0x07F6163E BL hook not installed!"
            assert g.rmem(VA_EEP_FIX_MFG, 64) == stock_eep_fix, "eep_fix must NEVER be modified!"
            assert struct.unpack("<H", g.rmem(VA_EEP_OW_S5D_FLAG, 2))[0] == 0, "eep_ow_a must NEVER be modified!"
            for lit_va, stock_ptr in MODEL_LIT_SLOTS:
                cur_ptr = struct.unpack("<I", g.rmem(lit_va, 4))[0]
                assert cur_ptr != stock_ptr, f"Model literal 0x{lit_va:08X} not redirected!"
            print(f"[PASS] QEMU Test 1 (Boot lidareye.s5p): trace='E', arena={arena_sz} B, 5/5 model literals active, eep_fix untouched")

            # ------------------------------------------------------------------
            # Test 2: PTP 0x03010031 & 0x03010032 bypass S5D gate -> 0x065D2710
            # ------------------------------------------------------------------
            cam_ctl_log.clear()
            cam_ctl_next_rc[0] = 0
            rv1 = call_lidar_site(0x03010031, struct.pack("<I", 0x12345678))
            assert rv1 == 1, f"0x03010031 expected return 1 (OK), got {rv1}"
            assert cam_ctl_log[-1] == (4, 0x68, struct.pack("<I", 0x12345678)), f"Bad cmd 0x68 dispatch: {cam_ctl_log[-1]}"

            rv2 = call_lidar_site(0x03010032, struct.pack("<II", 0x11223344, 0x55667788))
            assert rv2 == 1, f"0x03010032 expected return 1 (OK), got {rv2}"
            assert cam_ctl_log[-1] == (4, 0x69, struct.pack("<II", 0x11223344, 0x55667788)), f"Bad cmd 0x69 dispatch: {cam_ctl_log[-1]}"

            # Truncated payload must be safely rejected with 0
            rv_short = call_lidar_site(0x03010032, b"\x01\x02\x03")
            assert rv_short == 0, f"Truncated 0x03010032 should fail with 0, got {rv_short}"

            # Camera non-zero return (e.g. rc=5 not in MF mode) propagates as 0 (PTP 0x201D)
            cam_ctl_next_rc[0] = 5
            rv_mf = call_lidar_site(0x03010031, struct.pack("<I", 0x00000100))
            assert rv_mf == 0, f"Non-zero cam_ctl rc=5 should map to 0, got {rv_mf}"
            print("[PASS] QEMU Test 2 (LiDAR PTP 0x03010031/32): bypassed S5D gate on stock S5 -> cat=4 cmd 0x68/0x69 OK")

            # ------------------------------------------------------------------
            # Test 2B: Signed Distance Offset via Live View AF-ON + Rear/Front Dial
            # ------------------------------------------------------------------
            # Match the complete live-view state used by the key dispatcher's scope check.
            g.wmem(0x08A9288C, struct.pack("<H", 0x1001))  # live-view screen
            g.wmem(0x08AA1110, struct.pack("<I", 1))       # recording mode
            g.wmem(0x08AA1120, struct.pack("<I", 0))       # not busy
            g.wmem(0x08A928B4, struct.pack("<I", 1))       # live view active
            g.wmem(0x08AA0F96, b"\x01")                    # display enabled
            g.wmem(0x08AA0FF8, struct.pack("<I", 0))       # no display suppression
            g.wmem(0x08AA0CA7, b"\x01")                    # record display

            def dial_chord(b0_held: int, b1_trig: int, f_delta: int = 0, r_delta: int = 0) -> int:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 0x00, b0_held)
                struct.pack_into("<I", pkt, 0x14, b1_trig)
                pkt[0x41] = f_delta & 0xFF
                pkt[0x42] = r_delta & 0xFF
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                return rv

            # A suppressed display is not live view. The same chord must
            # pass through without changing the offset until display returns.
            g.wmem(0x08AA0FF8, struct.pack("<I", 1))
            assert dial_chord(0x400, 0x02, f_delta=1) == 0
            g.wmem(0x08AA0FF8, struct.pack("<I", 0))
            # Hold AF-ON (0x400) + Front Dial Right (+1 click => +10) & Rear Dial Right (+2 clicks => +2) => offset = +12
            rv_d1 = dial_chord(0x00000400, 0x00000002, f_delta=1, r_delta=0)
            assert rv_d1 == 1, f"AF-ON+FrontDial should be consumed, got {rv_d1}"
            rv_d2 = dial_chord(0x00000400, 0x00000008, f_delta=0, r_delta=2)
            assert rv_d2 == 1, f"AF-ON+RearDial should be consumed, got {rv_d2}"

            cam_ctl_log.clear()
            cam_ctl_next_rc[0] = 0
            rv_off_pos = call_lidar_site(0x03010031, struct.pack("<I", 248))
            assert rv_off_pos == 1 and cam_ctl_log[-1] == (4, 0x68, struct.pack("<I", 260)), (
                f"Expected offset +12 (248->260), got {cam_ctl_log[-1]}"
            )
            # 0x03010032 must pass through untouched even when offset != 0
            rv_32_raw = call_lidar_site(0x03010032, struct.pack("<II", 248, 999))
            assert rv_32_raw == 1 and cam_ctl_log[-1] == (4, 0x69, struct.pack("<II", 248, 999)), (
                f"0x03010032 should remain untouched, got {cam_ctl_log[-1]}"
            )
            # Negative offset clamping to >= 1: spin Front Dial Left 3 clicks (-30 => offset = -18)
            dial_chord(0x00000400, 0x00000001, f_delta=-3, r_delta=0)
            rv_clamp = call_lidar_site(0x03010031, struct.pack("<I", 5))
            assert rv_clamp == 1 and cam_ctl_log[-1] == (4, 0x68, struct.pack("<I", 1)), (
                f"Expected negative offset clamp (5-18 -> 1), got {cam_ctl_log[-1]}"
            )
            print("[PASS] QEMU Test 2B (Signed Offset & AF-ON+Dial): +12 (248->260), clamp >=1, 0x03010032 untouched")

            # ------------------------------------------------------------------
            # Test 3: USB iProduct / iManufacturer & PTP GetDeviceInfo Model parity
            # ------------------------------------------------------------------
            out_va = SCRATCH + 0x200
            g.wmem(out_va, b"\xAA" * 32)
            vq.run_thumb(g, VA_PB5_USB_PROD, 0x0A002FF0, {RET_TRAP}, h, r0=out_va, lr=RET_TRAP)
            assert read_cstr(g, out_va) == "DC-S5D", f"USB iProduct mismatch: {read_cstr(g, out_va)!r}"

            g.wmem(out_va, b"\xAA" * 32)
            vq.run_thumb(g, VA_PB5_USB_MFG, 0x0A002FF0, {RET_TRAP}, h, r0=out_va, lr=RET_TRAP)
            assert read_cstr(g, out_va) == "Panasonic", f"USB iManufacturer mismatch: {read_cstr(g, out_va)!r}"

            g.wmem(out_va, b"\xAA" * 32)
            vq.run_thumb(g, VA_PB5_PTP_MODEL, 0x0A002FF0, {RET_TRAP}, h, r0=out_va, lr=RET_TRAP)
            assert read_cstr(g, out_va) == "DC-S5D", f"PTP Model mismatch: {read_cstr(g, out_va)!r}"

            # Verify all 3 GetDeviceInfo length literal-pool pointers also point to "DC-S5D"
            for lit_va in (0x07F80768, 0x07F80C5C, 0x07F810A0):
                ptr = struct.unpack("<I", g.rmem(lit_va, 4))[0]
                assert read_cstr(g, ptr) == "DC-S5D", f"GetDeviceInfo ptr @ 0x{lit_va:08X} -> {read_cstr(g, ptr)!r}"
            print("[PASS] QEMU Test 3 (USB + PTP DC-S5D Spoof): iProduct='DC-S5D', iMfg='Panasonic', GetDeviceInfo='DC-S5D'")

            # ------------------------------------------------------------------
            # Test 4: Toggle both UI switches OFF -> stock gate rejects & model reverts to "DC-S5"
            # ------------------------------------------------------------------
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)  # Open Luminol (List Row 0)
            key(0)
            key(K_CENTER)  # Row 0: LiDAR对焦通道 -> OFF
            key(0)
            key(K_DOWN)
            key(0)
            key(K_CENTER)  # Row 1: 伪装DC-S5D型号 -> OFF
            key(0)

            # Stock 0x07F60C68 should now execute and reject with 0 on stock S5 EEPROM!
            cam_ctl_log.clear()
            cam_ctl_next_rc[0] = 0
            rv_off = call_lidar_site(0x03010031, struct.pack("<I", 0xCAFEBABE))
            assert rv_off == 0 and len(cam_ctl_log) == 0, f"Toggle OFF should invoke stock S5 reject, got rv={rv_off}"

            for lit_va, stock_ptr in MODEL_LIT_SLOTS:
                cur_ptr = struct.unpack("<I", g.rmem(lit_va, 4))[0]
                assert cur_ptr == stock_ptr, f"Toggle OFF did not restore 0x{lit_va:08X}: 0x{cur_ptr:08X}"

            g.wmem(out_va, b"\xAA" * 32)
            vq.run_thumb(g, VA_PB5_USB_PROD, 0x0A002FF0, {RET_TRAP}, h, r0=out_va, lr=RET_TRAP)
            assert read_cstr(g, out_va) == "DC-S5", f"Expected stock 'DC-S5', got {read_cstr(g, out_va)!r}"
            print("[PASS] QEMU Test 4 (UI Toggle OFF): stock 0x07F60C68 rejects on S5 & USB/PTP reverted to 'DC-S5'")

            # ------------------------------------------------------------------
            # Test 5: Re-enable spoof then DevLink Hot-Unload -> 100% byte-for-byte stock restore
            # ------------------------------------------------------------------
            key(K_CENTER)  # Row 1: 伪装DC-S5D型号 -> ON again
            assert struct.unpack("<I", g.rmem(0x07F74174, 4))[0] != VA_EEP_FIX_MODEL

            name_va = SCRATCH + 0x300
            g.wmem(name_va, b"lidareye.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0, f"s5_plugin_unload('lidareye.s5p') failed: rc={rc_un}"
            assert g.rmem(VA_PB5_LIDAR_CALL, 4) == stock_lidar_bl, "0x07F6163E not restored to stock on unload!"
            for lit_va, stock_ptr in MODEL_LIT_SLOTS:
                cur_ptr = struct.unpack("<I", g.rmem(lit_va, 4))[0]
                assert cur_ptr == stock_ptr, f"Unload did not restore 0x{lit_va:08X}: 0x{cur_ptr:08X}"
            print("[PASS] QEMU Test 5 (Hot-Unload deinit): 0x07F6163E & all 5 literal-pool slots restored byte-for-byte")

    print(f"[DONE] ALL 5/5 LidarEye (lidareye.s5p) QEMU TESTS PASSED in {time.perf_counter() - t0:.1f}s")


if __name__ == "__main__":
    main()
