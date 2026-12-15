#!/usr/bin/env python3
"""L2 QEMU check for the optional merged v_patch + nroff variant.

This tests v_patch.s5p carrying the 12-halfword nroff patch via
plugins/nroff_inc/nroff_core.h, with a boot-time-only UI switch in the
existing "视频解锁" tab.
"""
from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from elftools.elf.elffile import ELFFile

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A003F00
TRIGGER = 0x0A003000
PROG_BASE = 0x06280000
DATA_ROM_VA = 0x070879B8
DATA_RAM_VA = 0x08A67000
DATA_LEN = 0x00054FA4

MODEL_VA = 0x0647F5DC
ADDR_OSD_MOVIE_REC = 0x0B3939D8
VA_GUI_SCREEN_ID = 0x08A9288C
VA_GUI_LV_ACTIVE = 0x08A928B4
VA_GUI_DISP_EN = 0x08AA0F96
VA_GUI_DISP_SUPP = 0x08AA0FF8
VA_UI_MODE_REC = 0x08AA1110
VA_UI_MODE_BUSY = 0x08AA1120
VA_LV_DISP_MODE = 0x08AA0CA7
GUI_SCREEN_LIVEVIEW = 0x1001

SITES = [
    (0x06514FBC, [0xD006], [0xE006]),
    (0x0652DA84, [0x201D], [0x200B]),
    (0x067CD284, [0x201E], [0x200B]),
    (0x065256B4, [0x4879, 0xF24D, 0x433C], [0x2301, 0xE7F9, 0xBF00]),
    (0x067C936A, [0x488B, 0xF64D, 0x734E], [0x2001, 0xE0B5, 0xBF00]),
    (0x06524AA8, [0x4891, 0xF64E, 0x61F4], [0x2001, 0xE006, 0xBF00]),
]


def elf_syms(path: Path) -> dict[str, int]:
    out: dict[str, int] = {}
    with path.open("rb") as f:
        ef = ELFFile(f)
        st = ef.get_section_by_name(".symtab")
        if st:
            for sym in st.iter_symbols():
                if sym.name:
                    out[sym.name] = int(sym["st_value"])
    return out


def assert_stock(g: vq.GDB, label: str) -> None:
    for idx, (va, stock, _patch) in enumerate(SITES):
        got = list(struct.unpack("<" + "H" * len(stock), g.rmem(va, len(stock) * 2)))
        assert got == stock, f"{label}: site {idx} @0x{va:08X} is {got}, expected stock {stock}"


def assert_patched(g: vq.GDB, label: str) -> None:
    for idx, (va, _stock, patch) in enumerate(SITES):
        got = list(struct.unpack("<" + "H" * len(patch), g.rmem(va, len(patch) * 2)))
        assert got == patch, f"{label}: site {idx} @0x{va:08X} is {got}, expected patch {patch}"


def kv_dirty_flag(g: vq.GDB, va: int) -> int:
    raw = g.rmem(va, 40)
    return raw[7]


def kv_entry_count(g: vq.GDB, va: int) -> int:
    raw = g.rmem(va, 40)
    return struct.unpack_from("<I", raw, 16)[0]


def kv_flush_count(g: vq.GDB, va: int) -> int:
    raw = g.rmem(va, 40)
    return struct.unpack_from("<I", raw, 28)[0]


def set_live_view_state(g: vq.GDB, active: bool) -> None:
    if active:
        g.wmem(VA_GUI_SCREEN_ID, struct.pack("<H", GUI_SCREEN_LIVEVIEW))
        g.wmem(VA_GUI_LV_ACTIVE, struct.pack("<I", 1))
        g.wmem(VA_GUI_DISP_EN, b"\x01")
        g.wmem(VA_GUI_DISP_SUPP, struct.pack("<I", 0))
        g.wmem(VA_UI_MODE_REC, struct.pack("<I", 1))
        g.wmem(VA_UI_MODE_BUSY, struct.pack("<I", 0))
        g.wmem(VA_LV_DISP_MODE, b"\x00")
    else:
        g.wmem(VA_GUI_SCREEN_ID, struct.pack("<H", 0))
        g.wmem(VA_GUI_LV_ACTIVE, struct.pack("<I", 0))
        g.wmem(VA_GUI_DISP_EN, b"\x00")
        g.wmem(VA_UI_MODE_REC, struct.pack("<I", 0))


def setup_box(qb: vq.QemuBox, vsd: dict[str, bytes]):
    g = qb.gdb
    g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
    g.wmem(0x064C1120, bytes.fromhex("0120bde8f087"))
    g.wmem(0x064C33F2, bytes.fromhex("0120bde8f087"))
    g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
    g.bp(RET_TRAP)
    vq.enable_normal_mmu(g, trap=RET_TRAP)
    h, c, _ = vq.make_hle(vsd)
    for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, 0x06475E66]:
        g.bp(a)
    return g, h, c


def main() -> None:
    ap = argparse.ArgumentParser(description="L2 QEMU check for merged v_patch+nroff")
    ap.add_argument("--firmware", type=Path, required=True)
    ap.add_argument("--mod-bin", type=Path, required=True)
    ap.add_argument("--mods-dir", type=Path, required=True)
    ap.add_argument("--mod-manifest", type=Path, required=True)
    ap.add_argument("--qemu", type=Path, default=None)
    args = ap.parse_args()

    manifest = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    core_syms = manifest["exported_symbols"]
    ledger_addr = int(core_syms["g_plugin_ledger"], 16)
    kv_state_addr = int(core_syms["g_kv_state"], 16)
    ui_state_addr = int(core_syms["g_ui_state"], 16)
    vpatch_s5p = args.mods_dir / "v_patch.s5p"
    vpatch_elf = DEVKIT_ROOT / "build" / "plg_v_patch.elf"
    assert vpatch_s5p.is_file(), f"Missing {vpatch_s5p}"
    plg = elf_syms(vpatch_elf)
    for name in ("s_nroff_enabled", "s_nroff_applied", "s_nroff_ready", "s_nroff_core",
                 "vp_nroff_set_enabled", "vp_nroff_restore", "vp_on_config_ready"):
        assert name in plg, f"Missing merged nroff symbol {name} in {vpatch_elf}"

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    with tempfile.TemporaryDirectory(prefix="s5-vpatch-nroff-qemu-") as td:
        tdp = Path(td)
        unpacked = tdp / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpacked), "--indices", "3,5,7",
        ], check=True)
        prog = unpacked / "03_program.bin"
        prog_bytes = prog.read_bytes()
        data_bin = tdp / "03_data_ram.bin"
        data_bin.write_bytes(prog_bytes[DATA_ROM_VA - PROG_BASE: DATA_ROM_VA - PROG_BASE + DATA_LEN])

        loads = [
            (prog, PROG_BASE),
            (unpacked / "05_postboot1.bin", 0x07267000),
            (unpacked / "07_postboot3.bin", 0x07707000),
            (data_bin, DATA_RAM_VA),
        ]
        sd = {
            "A:\\S5_DK.BIN": args.mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_s5p.read_bytes(),
        }

        with vq.QemuBox(qemu_bin, "3G", loads, tdp / "run") as qb:
            g, h, _c = setup_box(qb, sd)
            g.wmem(TRIGGER, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, RET_TRAP, {0x064759CA}, h, r0=TRIGGER)

            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["failed_count"] == 0, led
            rec = led["records"][0]
            assert rec["name"] == "v_patch.s5p" and rec["status"] == 0 and rec["init_rc"] == 0, rec
            base = rec["load_base"]
            set_en_va = (base + plg["vp_nroff_set_enabled"]) | 1
            ready_va = (base + plg["vp_on_config_ready"]) | 1
            restore_va = (base + plg["vp_nroff_restore"]) | 1
            applied_va = base + plg["s_nroff_applied"]
            ready_flag_va = base + plg["s_nroff_ready"]

            # Boot default OFF: merged nroff must not touch the 12 halfwords.
            assert g.rmem(applied_va, 1) == b"\x00"
            assert_stock(g, "merged boot default OFF")
            print("[PASS] 1. Merged v_patch boot: nroff default OFF, 12/12 stock")

            # on_config_ready() completes the boot; a later user toggle stages
            # the request in RAM KV (dirty=1, 0 synchronous SD flush in uiTSK),
            # and the next boot applies it.
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert g.rmem(ready_flag_va, 1) == b"\x01"
            assert_stock(g, "merged config ready disabled")
            kv_before = kv_entry_count(g, kv_state_addr)
            flush_before = kv_flush_count(g, kv_state_addr)
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=1, lr=RET_TRAP)
            kv_after = kv_entry_count(g, kv_state_addr)
            assert kv_after > kv_before, (
                f"merged nroff toggle did not stage to KV: {kv_before} -> {kv_after}"
            )
            assert kv_dirty_flag(g, kv_state_addr) == 1, "merged nroff toggle did not mark KV dirty"
            assert kv_flush_count(g, kv_state_addr) == flush_before, (
                "merged nroff toggle synchronously flushed 48 KiB KV to SD inside UI callback"
            )
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert g.rmem(applied_va, 1) == b"\x01"
            assert_patched(g, "merged enabled")
            print("[PASS] 2. Merged nroff enabled: RAM KV staged (no sync SD flush), exact 12-halfword patch applied")

            # Disable + boot-time restore hook.
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=0, lr=RET_TRAP)
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert g.rmem(applied_va, 1) == b"\x00"
            assert_stock(g, "merged disabled")
            print("[PASS] 3. Merged nroff disabled: 12/12 stock restored")

            # Anchor fail-closed: corrupt one halfword, enable, no write anywhere.
            g.wmem(SITES[0][0], b"\x00\x00")
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=1, lr=RET_TRAP)
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert list(struct.unpack("<H", g.rmem(SITES[0][0], 2))) == [0x0000]
            for idx, (va, stock, _patch) in enumerate(SITES[1:], start=1):
                got = list(struct.unpack("<" + "H" * len(stock), g.rmem(va, len(stock) * 2)))
                assert got == stock, f"anchor failure wrote site {idx}: {got}"
            print("[PASS] 4. Merged nroff anchor mismatch: fail-closed, 0 writes")
            g.wmem(SITES[0][0], struct.pack("<H", SITES[0][1][0]))

            # Wrong model fail-closed: corrupt "MC801\0", enable, no write anywhere.
            orig_model = g.rmem(MODEL_VA, 6)
            g.wmem(MODEL_VA, b"MC999\x00")
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_stock(g, "wrong model fail-closed")
            g.wmem(MODEL_VA, orig_model)
            print("[PASS] 5. Wrong model string: fail-closed, 0 writes")

            # Recording lock (0x0B3939D8 = 1): blocks set_enabled, on_config_ready,
            # and restore(UNLOAD & POWER_OFF).
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x01")
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_stock(g, "recording blocks apply in on_config_ready")
            en_va = base + plg["s_nroff_enabled"]
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=0, lr=RET_TRAP)
            assert struct.unpack("<i", g.rmem(en_va, 4))[0] == 1, "recording did not block set_enabled"
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x00")
            # Apply outside recording, then verify recording blocks restore (UNLOAD & POWER_OFF).
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_patched(g, "apply outside recording")
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x01")
            vq.run_thumb(g, restore_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_patched(g, "recording blocks UNLOAD restore")
            vq.run_thumb(g, restore_va, RET_TRAP, {RET_TRAP}, h, r0=1, lr=RET_TRAP)
            assert_patched(g, "recording blocks POWER_OFF restore")
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x00")
            print("[PASS] 6. Recording active: blocks set_enabled, on_config_ready & UNLOAD/POWER_OFF restore")

            # DevLink hot-reload / runtime gate: while Luminol panel is open or Live View
            # is active, BOTH restore(UNLOAD) and on_config_ready() skip code writes while
            # keeping s_nroff_applied synced to live RAM.
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=0, lr=RET_TRAP)
            g.wmem(ui_state_addr + 4, b"\x01")  # g_ui_state.visible
            vq.run_thumb(g, restore_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_patched(g, "panel-open unload skip")
            g.wmem(applied_va, b"\x00")
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_patched(g, "panel-open hot-reload on_config_ready skip")
            assert g.rmem(applied_va, 1) == b"\x01", "on_config_ready did not sync s_nroff_applied on skip"
            g.wmem(ui_state_addr + 4, b"\x00")
            set_live_view_state(g, True)
            vq.run_thumb(g, restore_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_patched(g, "Live View unload skip")
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_patched(g, "Live View hot-reload on_config_ready skip")
            print("[PASS] 7. Panel-open & Live View gates block both UNLOAD and hot-reload on_config_ready")

            # S5_DEINIT_POWER_OFF (r0=1) restores 12/12 stock even if Live View flags are still set.
            vq.run_thumb(g, restore_va, RET_TRAP, {RET_TRAP}, h, r0=1, lr=RET_TRAP)
            assert g.rmem(applied_va, 1) == b"\x00"
            assert_stock(g, "POWER_OFF restore while LV flags set")
            set_live_view_state(g, False)
            print("[PASS] 8. S5_DEINIT_POWER_OFF restores 12/12 stock cleanly")

            # Re-apply outside Live View, then verify clean UNLOAD restore once panel & LV are closed.
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=1, lr=RET_TRAP)
            vq.run_thumb(g, ready_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert_patched(g, "re-apply before clean UNLOAD")
            vq.run_thumb(g, restore_va, RET_TRAP, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert g.rmem(applied_va, 1) == b"\x00"
            assert_stock(g, "clean UNLOAD restore")
            print("[PASS] 9. Clean UNLOAD restore succeeds when panel & Live View closed")

            # Boot-replay set_val (s_nroff_ready=0) must not write/dirty/flush the KV
            # store: s5_ui_finalize_boot() calls set_val() before on_config_ready().
            g.wmem(ready_flag_va, struct.pack("<i", 0))
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=0, lr=RET_TRAP)
            g.wmem(kv_state_addr + 7, b"\x00")  # clear g_kv_state.dirty
            flush0 = kv_flush_count(g, kv_state_addr)
            entries0 = kv_entry_count(g, kv_state_addr)
            vq.run_thumb(g, set_en_va, RET_TRAP, {RET_TRAP}, h, r0=0, r1=1, lr=RET_TRAP)
            assert kv_dirty_flag(g, kv_state_addr) == 0, \
                "boot-replay set_val dirtied the KV store"
            assert kv_flush_count(g, kv_state_addr) == flush0, \
                "boot-replay set_val flushed the KV wire image to SD"
            assert kv_entry_count(g, kv_state_addr) == entries0, \
                "boot-replay set_val wrote a KV entry"
            g.wmem(ready_flag_va, struct.pack("<i", 1))
            print("[PASS] 10. Boot-replay set_val makes no KV write/dirty/flush")

    print("ALL 10 MERGED V_PATCH+NROFF QEMU TESTS PASSED!")


if __name__ == "__main__":
    main()
