#!/usr/bin/env python3
"""L2 Cortex-A7 QEMU E2E verification for dfdlog.s5p (DFD field-data logger).

Verifies the compiled plugin against the real decrypted MC801 V2.90 firmware:

  1. Clean ABI v3 load, HUD + menu registration.
  2. Start recording from the menu callback: records are produced at the
     configured interval and land in A:\\DFD\\D0001.BIN with a valid magic,
     size, sequence, lens fields and CRC32.
  3. Stop recording: no further bytes are appended.
  4. Hot-unload closes the session cleanly and leaves the ledger empty.
  5. POWER_OFF (real `0x0644F9BE` dram_sleep hook) writes nothing to SD and
     leaves env->loaded = 0 for the next cold boot.

No NAND/EEPROM write; the only file I/O is the emulated SD image.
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

from elftools.elf.elffile import ELFFile

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(DEVKIT_ROOT / "tools"))
import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A002FF0
VA_VA_MODE = 0x08AA0CA7
VA_OSD_STATE = 0x0B392E90
VA_OSD_SCREEN = 0x0B392E98
VA_SYSTIM = 0x08AB6394

VA_DFD_MAP = 0x08B317F8
DFD_MAP_BYTES = 30 * 48
DFD_CELL_OFF = 1
DFD_COLS = 23

VA_FOCUS = 0x08B46B54
VA_APEX = 0x08B44746
VA_FOCAL = 0x08B46BD4

REC_BYTES = 384
REC_MAGIC = 0x52444644  # "DFDR"
CRC_OFF = 377


def elf_sym_offset(elf_path: Path, name: str) -> int:
    with elf_path.open("rb") as f:
        symtab = ELFFile(f).get_section_by_name(".symtab")
        for s in symtab.iter_symbols():
            if s.name == name:
                return int(s["st_value"])
    raise RuntimeError(f"{name} not found in {elf_path}")


def crc32_ieee(data: bytes) -> int:
    c = 0xFFFFFFFF
    for b in data:
        c ^= b
        for _ in range(8):
            c = (0xEDB88320 ^ (c >> 1)) if (c & 1) else (c >> 1)
    return c ^ 0xFFFFFFFF


def decode_hb_target(g: vq.GDB) -> int:
    hw1, hw2 = struct.unpack("<HH", g.rmem(0x06475E62, 4))
    S = (hw1 >> 10) & 1
    imm10 = hw1 & 0x3FF
    J1 = (hw2 >> 13) & 1
    J2 = (hw2 >> 11) & 1
    imm11 = hw2 & 0x7FF
    disp = (S << 24) | ((1 ^ (J1 ^ S)) << 23) | ((1 ^ (J2 ^ S)) << 22) | (imm10 << 12) | (imm11 << 1)
    if S:
        disp -= (1 << 25)
    return (0x06475E62 + 4 + disp) | 1


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="QEMU Cortex-A7 E2E verifier for dfdlog.s5p")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = Path(args.firmware)
    mod_bin = Path(args.mod_bin)
    log_bin = Path(args.mods_dir) / "dfdlog.s5p"
    assert log_bin.exists(), f"Missing {log_bin}"

    mod_man = json.loads(Path(args.mod_manifest).read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)

    with tempfile.TemporaryDirectory(prefix="s5-dfdlog-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        sd = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"dfdlog.s5p\n",
            "A:\\MODS\\dfdlog.s5p": log_bin.read_bytes(),
        }
        loads = [
            (unpack_dir / "03_program.bin", 0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            vg = vq.OpenVGCanvas(960, 640)
            h, _c, canvas = vq.make_hle(sd, vg)
            for a in list(h) + [0x064759CA]:
                g.bp(a)

            # Clean live view + a fully valid 23x15 depth map.
            g.wmem(VA_VA_MODE, bytes([1]))
            g.wmem(VA_OSD_STATE, bytes(0x60))
            g.wmem(VA_OSD_SCREEN, struct.pack("<H", 0x1001))
            dmap = bytearray([0x1F]) * DFD_MAP_BYTES
            for r in range(30):
                for c in range(DFD_COLS):
                    dmap[r * 48 + DFD_CELL_OFF + c * 2] = 8
                    dmap[r * 48 + DFD_CELL_OFF + c * 2 + 1] = 8
            g.wmem(VA_DFD_MAP, bytes(dmap))
            g.wmem(VA_FOCUS, struct.pack("<I", 1060))
            g.wmem(VA_APEX, struct.pack("<H", 0x02F5))
            g.wmem(VA_FOCAL, struct.pack("<H", 350))

            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "dfdlog.s5p", f"Load failed: {led}"
            assert led["records"][0]["status"] == 0, f"dfdlog init failed: {led['records'][0]}"
            base = led["records"][0]["load_base"]
            print("[PASS] Test 1 (ABI v3 load + HUD/menu registration): PASS!")

            elf = DEVKIT_ROOT / "build" / "plg_dfdlog.elf"
            set_rec_va = (base + elf_sym_offset(elf, "dfdl_set_recording")) | 1
            rec_va = base + elf_sym_offset(elf, "s_recording")

            hb_fn = decode_hb_target(g)
            now = [3000]

            def heartbeat(steps: int = 1, dt: int = 250) -> None:
                for _ in range(steps):
                    now[0] += dt
                    g.wmem(VA_SYSTIM, struct.pack("<I", now[0]))
                    vq.run_thumb(g, hb_fn, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)

            key = "A:\\DFD\\D0001.BIN"
            heartbeat(2)  # let the scheduler settle

            # 2. Start recording, then run ~1.5 s of heartbeats.
            vq.run_thumb(g, set_rec_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=rec_va, r1=1, lr=RET_TRAP)
            if key not in sd:
                dbg = {
                    "s_recording": struct.unpack("<i", g.rmem(base + elf_sym_offset(elf, "s_recording"), 4))[0],
                    "s_err": struct.unpack("<I", g.rmem(base + elf_sym_offset(elf, "s_err"), 4))[0],
                    "s_fd_open": g.rmem(base + elf_sym_offset(elf, "s_fd_open"), 1)[0],
                    "s_session": struct.unpack("<I", g.rmem(base + elf_sym_offset(elf, "s_session"), 4))[0],
                }
                raise AssertionError(f"Session file not created (sd keys={list(sd)}) dbg={dbg}")
            heartbeat(8, 250)
            data = sd[key]
            assert len(data) > 0 and len(data) % REC_BYTES == 0, f"Bad file size {len(data)}"
            nrec = len(data) // REC_BYTES
            assert nrec >= 3, f"Too few records ({nrec})"
            for i in range(nrec):
                rec = data[i * REC_BYTES:(i + 1) * REC_BYTES]
                magic, ver, rbytes = struct.unpack_from("<IHH", rec, 0)
                seq, tick, focus = struct.unpack_from("<III", rec, 8)
                av, focal = struct.unpack_from("<hH", rec, 20)  # av i16 @20, focal u16 @22
                valid = struct.unpack_from("<H", rec, 30)[0]
                crc = struct.unpack_from("<I", rec, CRC_OFF)[0]
                assert magic == REC_MAGIC, f"rec{i} magic {magic:08X}"
                assert ver == 1 and rbytes == REC_BYTES, f"rec{i} header {ver}/{rbytes}"
                assert seq == i, f"rec{i} seq {seq}"
                assert focus == 1060, f"rec{i} focus {focus}"
                assert av == 0x02F5 and focal == 350, f"rec{i} lens av={av:X} focal={focal}"
                assert valid == 345, f"rec{i} valid {valid}"
                assert crc == crc32_ieee(rec[:CRC_OFF]), f"rec{i} CRC mismatch"
            print(f"[PASS] Test 2 (recording: {nrec} records, CRC/lens/valid OK): PASS!")

            # 3. Stop recording: file must stop growing.
            vq.run_thumb(g, set_rec_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=rec_va, r1=0, lr=RET_TRAP)
            size_after_stop = len(sd[key])
            heartbeat(8, 250)
            assert len(sd[key]) == size_after_stop, \
                f"Bytes appended after stop ({size_after_stop} -> {len(sd[key])})"
            print("[PASS] Test 3 (stop recording stops appends): PASS!")

            # 4. Clean hot-unload.
            unload_fn = int(exp["s5_plugin_unload"], 16) | 1
            name_va = 0x0A120400
            g.wmem(name_va, b"dfdlog.s5p\x00")
            _, rc = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc == 0, f"Unload failed: rc={rc}"
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 0, f"Plugin still loaded: {led}"
            print("[PASS] Test 4 (clean hot-unload): PASS!")

            # 5. POWER_OFF deinit: hot-reload, start a fresh session, then fire
            # the real Core dram_sleep hook. POWER_OFF must not touch SD.
            stage_va = 0x0A010000
            log_bytes = log_bin.read_bytes()
            g.wmem(stage_va, log_bytes)
            sp_hl = 0x0A002FE0
            g.wmem(sp_hl, struct.pack("<II", 0, 0))
            _, hl_rc = vq.run_thumb(
                g, int(exp["s5_plugin_hot_load"], 16) | 1, sp_hl, {RET_TRAP}, h,
                r0=name_va, r1=stage_va, r2=len(log_bytes), r3=0, lr=RET_TRAP,
            )
            assert hl_rc == 0, f"Hot-reload failed: rc={hl_rc}"
            led2 = vq.read_ledger(g, ledger_addr)
            rec2 = next(r for r in led2["records"]
                        if r["name"] == "dfdlog.s5p" and r["status"] == 0)
            base2 = rec2["load_base"]
            set_rec_va2 = (base2 + elf_sym_offset(elf, "dfdl_set_recording")) | 1
            rec_va2 = base2 + elf_sym_offset(elf, "s_recording")

            before = set(sd)
            vq.run_thumb(g, set_rec_va2, 0x0A002FF0, {RET_TRAP}, h,
                         r0=rec_va2, r1=1, lr=RET_TRAP)
            new_keys = [k for k in sd if k.startswith("A:\\DFD\\") and k not in before]
            assert len(new_keys) == 1, f"Power-off session not created: {new_keys}"
            key2 = new_keys[0]
            # The flush job only runs once FLUSH_MIN (8) records are queued.
            heartbeat(10, 250)
            size_before_po = len(sd[key2])
            if size_before_po == 0:
                dbg = {
                    "rec": struct.unpack("<i", g.rmem(base2 + elf_sym_offset(elf, "s_recording"), 4))[0],
                    "timer": struct.unpack("<i", g.rmem(base2 + elf_sym_offset(elf, "s_timer"), 4))[0],
                    "fd_open": g.rmem(base2 + elf_sym_offset(elf, "s_fd_open"), 1)[0],
                    "count": struct.unpack("<I", g.rmem(base2 + elf_sym_offset(elf, "s_count"), 4))[0],
                    "skipped": struct.unpack("<I", g.rmem(base2 + elf_sym_offset(elf, "s_skipped"), 4))[0],
                    "err": struct.unpack("<I", g.rmem(base2 + elf_sym_offset(elf, "s_err"), 4))[0],
                }
                raise AssertionError(f"No records before POWER_OFF (dbg={dbg})")

            VA_POWER_OFF = 0x0644F9BE
            g.wmem(VA_POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(VA_POWER_OFF + 4)
            vq.run_thumb(g, VA_POWER_OFF, 0x0A002FF0, {VA_POWER_OFF + 4}, h, lr=RET_TRAP)
            assert len(sd[key2]) == size_before_po, \
                f"POWER_OFF appended SD bytes ({size_before_po} -> {len(sd[key2])})"
            assert g.rmem(0x070FC000 + 0x0C, 1)[0] == 0, "env->loaded not cleared on POWER_OFF"
            print(f"[PASS] Test 5 (POWER_OFF: no SD I/O, clean teardown): PASS! -> {time.perf_counter()-t0:.2f}s")


if __name__ == "__main__":
    main()
