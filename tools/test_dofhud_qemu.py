#!/usr/bin/env python3
"""L2 Cortex-A7 QEMU E2E verification for dofhud.s5p (DFD focus map only).

Verifies the real compiled ARMv7 Thumb-2 plugin against real decrypted stock
MC801 V2.90 firmware:

  1. Clean ABI v3 load, pure-RAM registration, HUD handle valid.
  2. Uniform in-focus map: one merged rectangle, no FDL text at all (the DOF
     scale panel has been removed).
  3. Scene map: red near / green focus / blue far, low-texture holes stay
     untouched, the grid reaches the last pixel row and column.
  4. Busy scene stays inside the draw budget.
  5. Native-resolution mode (fine off) still renders.
  6. In-focus-only mode paints green only.
  7. Master toggle suppresses and restores every draw.
  8. All-invalid map (f/11 or featureless wall) draws nothing.
  9. Playback/menu gate suppresses every HUD draw.
 10. Hot-unload leaves no HUD/GPU state behind.
 11. POWER_OFF (real `0x0644F9BE` dram_sleep hook) tears down without drawing
     or touching SD, and clears env->loaded.
 12. A checkerboard forces the 3-band fallback and must not keep band 2/4.

No SD write, no NAND/EEPROM write, no encoder/record path is touched.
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
VA_DFD_MAP = 0x08B317F8
DFD_MAP_BYTES = 30 * 48  # 30 raw rows x 48 bytes: [1F][23 cells x 2B][1F]
DFD_CELL_OFF = 1         # first cell of a row starts at row+1 (0 and 47 are 1F guards)
DFD_COLS = 23


def elf_sym_offset(elf_path: Path, name: str) -> int:
    with elf_path.open("rb") as f:
        symtab = ELFFile(f).get_section_by_name(".symtab")
        for s in symtab.iter_symbols():
            if s.name == name:
                return int(s["st_value"])
    raise RuntimeError(f"{name} not found in {elf_path}")


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="QEMU Cortex-A7 E2E verifier for dofhud.s5p")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = Path(args.firmware)
    mod_bin = Path(args.mod_bin)
    dof_bin = Path(args.mods_dir) / "dofhud.s5p"
    assert dof_bin.exists(), f"Missing {dof_bin}"

    mod_man = json.loads(Path(args.mod_manifest).read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)

    with tempfile.TemporaryDirectory(prefix="s5-dofhud-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        sd = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"dofhud.s5p\n",
            "A:\\MODS\\dofhud.s5p": dof_bin.read_bytes(),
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

            drawn_texts: list[str] = []
            orig_fdl_create = h[0x072A09B6]

            def hle_fdl_create_capture(gdb: vq.GDB) -> None:
                raw = gdb.rmem(gdb.rreg(1), 128).split(b"\x00", 1)[0]
                drawn_texts.append(raw.decode("utf-8", errors="replace"))
                orig_fdl_create(gdb)

            h[0x072A09B6] = hle_fdl_create_capture
            for a in list(h) + [0x064759CA]:
                g.bp(a)

            # Clean live-view context
            g.wmem(VA_VA_MODE, bytes([1]))
            g.wmem(VA_OSD_STATE, bytes(0x60))
            g.wmem(VA_OSD_SCREEN, struct.pack("<H", 0x1001))
            g.wmem(VA_DFD_MAP, bytes([0x1F]) * DFD_MAP_BYTES)

            # 1. Boot Stage-1 -> S5_DK.BIN -> dofhud.s5p
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "dofhud.s5p", f"Load failed: {led}"
            assert led["records"][0]["status"] == 0, f"dofhud init failed: {led['records'][0]}"
            base = led["records"][0]["load_base"]
            elf = DEVKIT_ROOT / "build" / "plg_dofhud.elf"
            set_en_va = (base + elf_sym_offset(elf, "dof_set_enabled")) | 1
            enabled_va = base + elf_sym_offset(elf, "s_enabled")
            set_mode_va = (base + elf_sym_offset(elf, "dof_set_fmap_mode")) | 1
            mode_va = base + elf_sym_offset(elf, "s_fmap_mode")
            set_fine_va = (base + elf_sym_offset(elf, "dof_set_fmap_fine")) | 1
            fine_va = base + elf_sym_offset(elf, "s_fmap_fine")
            print("[PASS] Test 1 (ABI v3 load + HUD registration): PASS!")

            def render() -> tuple[int, int, list[str]]:
                canvas.fb[:, :, :] = (0.0, 0.0, 0.0, 1.0)
                canvas.path_draws = 0
                canvas.fdl_draws = 0
                drawn_texts.clear()
                vg_pre = canvas.snapshot_vg_state()
                vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak!"
                return canvas.path_draws, canvas.fdl_draws, list(drawn_texts)

            def rgb_at(x: int, y: int) -> tuple[float, float, float]:
                px = canvas.fb[y, x, :3]
                return float(px[0]), float(px[1]), float(px[2])

            def write_dfd_map(vals: bytes) -> None:
                g.wmem(VA_DFD_MAP, vals)

            def settle(n: int = 3) -> None:
                for _ in range(n):
                    render()

            # 2. Uniform in-focus map: whole frame green, one merged rect,
            # and no text at all (DOF scale removed).
            uniform = bytearray([0x1F]) * DFD_MAP_BYTES
            for rr in range(30):
                for c in range(DFD_COLS):
                    uniform[rr * 48 + DFD_CELL_OFF + c * 2] = 8
                    uniform[rr * 48 + DFD_CELL_OFF + c * 2 + 1] = 8
            write_dfd_map(bytes(uniform))
            settle(2)
            pd, fd, texts = render()
            assert pd == 1 and fd == 0, f"Expected one rect, no text (pd={pd}, fd={fd}, texts={texts})"
            gm = rgb_at(480, 300)
            assert gm[1] > gm[0] + 0.03 and gm[1] > gm[2] + 0.02, f"Frame not green: {gm}"
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_focusmap_uniform.png", crop=(960, 640))
            print("[PASS] Test 2 (uniform map: 1 rect, no text): PASS!")

            # 3. Scene-like depth ramp + a low-texture hole.
            m = bytearray([0x1F]) * DFD_MAP_BYTES
            for rr in range(30):
                for c in range(DFD_COLS):
                    v = 8 + (c - 11) // 3
                    if 10 <= (rr // 2) <= 13 and 8 <= c <= 15:
                        v = 0x1F
                    m[rr * 48 + DFD_CELL_OFF + c * 2] = v
                    m[rr * 48 + DFD_CELL_OFF + c * 2 + 1] = v
            write_dfd_map(bytes(m))
            settle(6)  # let the 3-frame invalid-cell hold expire
            pd_map, fd_map, _ = render()
            assert pd_map >= 6 and fd_map == 0, f"Focus map not drawn (pd={pd_map}, fd={fd_map})"
            print(f"[INFO] focus map draw calls: {pd_map}")

            rn, gn, bn = rgb_at(80, 300)
            rf, gf, bf = rgb_at(480, 300)
            rr_, gr_, br_ = rgb_at(880, 300)
            assert rn > gn + 0.03 and rn > bn + 0.03, f"Near zone not red: {(rn, gn, bn)}"
            assert gf > rf + 0.03 and gf > bf + 0.03, f"Focus zone not green: {(rf, gf, bf)}"
            assert br_ > rr_ + 0.03 and br_ > gr_ + 0.03, f"Far zone not blue: {(rr_, gr_, br_)}"
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_focusmap.png", crop=(960, 640))

            re_, ge_, be_ = rgb_at(100, 639)
            assert max(re_, ge_, be_) > 0.02, f"Bottom edge not covered: {(re_, ge_, be_)}"
            re_, ge_, be_ = rgb_at(959, 300)
            assert max(re_, ge_, be_) > 0.02, f"Right edge not covered: {(re_, ge_, be_)}"

            rh, gh_, bh_ = rgb_at(400, 460)
            assert max(rh, gh_, bh_) < 0.02, f"Invalid DFD hole was painted: {(rh, gh_, bh_)}"

            colours = set()
            for xx in range(10, 950, 10):
                c = rgb_at(xx, 300)
                if max(c) >= 0.02:
                    colours.add((round(c[0], 1), round(c[1], 1), round(c[2], 1)))
            assert len(colours) >= 4, f"Focus map grid looks too coarse ({len(colours)} colours)"
            print("[PASS] Test 3 (R/G/B zones, edges, hole, 46x30 grid): PASS!")

            # 4. Busy scene: the cost guard keeps the draw count bounded.
            mb = bytearray([0x1F]) * DFD_MAP_BYTES
            for rr2 in range(30):
                for c2 in range(DFD_COLS):
                    v2 = 4 + ((rr2 // 2) + (c2 // 2)) % 9
                    mb[rr2 * 48 + DFD_CELL_OFF + c2 * 2] = v2
                    mb[rr2 * 48 + DFD_CELL_OFF + c2 * 2 + 1] = v2
            write_dfd_map(bytes(mb))
            settle(3)
            pd_busy, _, _ = render()
            assert pd_busy <= 1000, f"Focus map cost guard failed (pd={pd_busy})"
            print(f"[INFO] busy map draw calls: {pd_busy}")
            write_dfd_map(bytes(m))
            settle(3)

            # 5. Native-resolution mode still renders.
            vq.run_thumb(g, set_fine_va, 0x0A002FF0, {RET_TRAP}, h, r0=fine_va, r1=0, lr=RET_TRAP)
            pd_nat, _, _ = render()
            assert pd_nat >= 6, f"Native-resolution map not drawn (pd={pd_nat})"
            vq.run_thumb(g, set_fine_va, 0x0A002FF0, {RET_TRAP}, h, r0=fine_va, r1=1, lr=RET_TRAP)

            # 6. In-focus-only mode paints green only.
            vq.run_thumb(g, set_mode_va, 0x0A002FF0, {RET_TRAP}, h, r0=mode_va, r1=1, lr=RET_TRAP)
            settle(2)
            _, _, _ = render()
            r2, g2, b2 = rgb_at(80, 300)
            r3, g3, b3 = rgb_at(480, 300)
            assert max(r2, g2, b2) < 0.02, f"Near zone leaked in in-focus mode: {(r2, g2, b2)}"
            assert g3 > r3 + 0.03 and g3 > b3 + 0.03, f"Focus zone missing in in-focus mode: {(r3, g3, b3)}"
            vq.run_thumb(g, set_mode_va, 0x0A002FF0, {RET_TRAP}, h, r0=mode_va, r1=0, lr=RET_TRAP)
            print("[PASS] Test 4/5/6 (cost guard, native mode, in-focus-only): PASS!")

            # 7. Master toggle.
            vq.run_thumb(g, set_en_va, 0x0A002FF0, {RET_TRAP}, h, r0=enabled_va, r1=0, lr=RET_TRAP)
            pd_off, fd_off, _ = render()
            assert pd_off == 0 and fd_off == 0, f"Disable toggle must draw 0 (pd={pd_off}, fd={fd_off})"
            vq.run_thumb(g, set_en_va, 0x0A002FF0, {RET_TRAP}, h, r0=enabled_va, r1=1, lr=RET_TRAP)
            pd_on, _, _ = render()
            assert pd_on >= 1, f"Enable toggle did not restore the map (pd={pd_on})"
            print("[PASS] Test 7 (enable toggle): PASS!")

            # 8. All-invalid map draws nothing.
            write_dfd_map(bytes([0x1F]) * DFD_MAP_BYTES)
            settle(2)
            pd_none, fd_none, _ = render()
            assert pd_none == 0 and fd_none == 0, f"All-invalid map drew overlay (pd={pd_none}, fd={fd_none})"
            rn0, gn0, bn0 = rgb_at(480, 300)
            assert max(rn0, gn0, bn0) < 0.02, f"All-invalid map painted pixels: {(rn0, gn0, bn0)}"
            write_dfd_map(bytes(m))
            settle(2)
            print("[PASS] Test 8 (all-invalid map: 0 draws): PASS!")

            # 12. Checkerboard forces >260 rectangles: 3-band fallback must not
            # let the 5-band hysteresis restore the old 2/4 edge classes.
            mc = bytearray([0x1F]) * DFD_MAP_BYTES
            for rr3 in range(30):
                for c3 in range(DFD_COLS):
                    v3 = 4 if (((rr3 // 2) + c3) & 1) == 0 else 12
                    mc[rr3 * 48 + DFD_CELL_OFF + c3 * 2] = v3
                    mc[rr3 * 48 + DFD_CELL_OFF + c3 * 2 + 1] = v3
            write_dfd_map(bytes(mc))
            settle(2)
            render()
            bands_va = base + elf_sym_offset(elf, "s_pipe_bands")
            band_va = base + elf_sym_offset(elf, "s_fmap_band")
            used_bands = g.rmem(bands_va, 1)[0]
            assert used_bands == 3, f"Checkerboard did not trigger 3-band fallback: {used_bands}"
            band_map = g.rmem(band_va, 46 * 30)
            assert 2 not in band_map and 4 not in band_map, \
                "3-band fallback still contains edge band 2/4"
            write_dfd_map(bytes(m))
            settle(2)
            print("[PASS] Test 12 (3-band fallback keeps bands 1/3/5): PASS!")

            # 13. Stable mode (experimental): reject an unexplained global jump,
            # accept after a second consistent frame, and accept a shift that
            # matches the focus-distance telemetry immediately.
            def uniform_map(code: int) -> bytes:
                u = bytearray([0x1F]) * DFD_MAP_BYTES
                for rr4 in range(30):
                    for c4 in range(DFD_COLS):
                        u[rr4 * 48 + DFD_CELL_OFF + c4 * 2] = code
                        u[rr4 * 48 + DFD_CELL_OFF + c4 * 2 + 1] = code
                return bytes(u)

            VA_LENS_FOCUS = 0x08B46B54
            VA_LENS_APEX = 0x08B44746
            VA_LENS_FOCAL = 0x08B46BD4
            g.wmem(VA_LENS_FOCUS, struct.pack("<I", 2000))
            g.wmem(VA_LENS_FOCAL, struct.pack("<H", 500))  # 50.0 mm
            g.wmem(VA_LENS_APEX, struct.pack("<h", 0))      # f/1.0
            set_stable_va = (base + elf_sym_offset(elf, "dof_set_stable_mode")) | 1
            stable_va = base + elf_sym_offset(elf, "s_stable_mode")

            def set_stable(v: int) -> None:
                vq.run_thumb(g, set_stable_va, 0x0A002FF0, {RET_TRAP}, h,
                             r0=stable_va, r1=v, lr=RET_TRAP)

            set_stable(1)

            write_dfd_map(uniform_map(8))
            render()
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert g13 > r13 + 0.03 and g13 > b13 + 0.03, f"stable: green seed failed {(r13, g13, b13)}"
            dedup_va = base + elf_sym_offset(elf, "s_dedup_skips")
            dedup_after = struct.unpack("<I", g.rmem(dedup_va, 4))[0]
            assert dedup_after == 1, f"stable: identical snapshot was not deduped ({dedup_after})"

            # Unexplained global jump 8 -> 4 codes with focus unchanged: reject.
            write_dfd_map(uniform_map(4))
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert g13 > r13 + 0.03, f"stable: unexplained jump was not held {(r13, g13, b13)}"
            # Second consistent frame is accepted by the gate; the 5-frame
            # temporal median needs two more frames to converge to the new code.
            render()
            render()
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert r13 > g13 + 0.03 and r13 > b13 + 0.03, f"stable: debounce did not accept {(r13, g13, b13)}"

            # Focus halves (2000 -> 1000 mm): a +4.5 code shift is expected, so a
            # +4 code map change (4 -> 8) is accepted by the gate on the first
            # frame (the temporal median still needs one more frame to follow).
            rej_va = base + elf_sym_offset(elf, "s_gate_rejected")
            rej_before = struct.unpack("<I", g.rmem(rej_va, 4))[0]
            g.wmem(VA_LENS_FOCUS, struct.pack("<I", 1000))
            write_dfd_map(uniform_map(8))
            render()
            rej_after = struct.unpack("<I", g.rmem(rej_va, 4))[0]
            assert rej_after == rej_before, \
                f"stable: focus-explained shift was rejected ({rej_before}->{rej_after})"
            render()
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert g13 > r13 + 0.03, f"stable: focus-explained shift did not render {(r13, g13, b13)}"

            # A menu/band parameter change must bypass snapshot dedup even when
            # the DFD snapshot is unchanged (v4 cache-refresh fix).
            set_anchor_va = (base + elf_sym_offset(elf, "dof_set_fmap_anchor")) | 1
            anchor_va = base + elf_sym_offset(elf, "s_fmap_anchor")
            vq.run_thumb(g, set_anchor_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=anchor_va, r1=12, lr=RET_TRAP)
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert r13 > g13 + 0.03 and r13 > b13 + 0.03, \
                f"stable: anchor change did not refresh cached map {(r13, g13, b13)}"
            vq.run_thumb(g, set_anchor_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=anchor_va, r1=8, lr=RET_TRAP)
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert g13 > r13 + 0.03 and g13 > b13 + 0.03, \
                f"stable: anchor restore did not refresh cached map {(r13, g13, b13)}"

            # +/-1 code anchor change must clear the hysteresis history, not be
            # swallowed by the stable-mode 1-code margin (P2-1).
            set_stable(0)
            set_stable(1)
            g.wmem(VA_LENS_FOCUS, struct.pack("<I", 2000))
            g.wmem(VA_LENS_FOCAL, struct.pack("<H", 500))
            g.wmem(VA_LENS_APEX, struct.pack("<h", 0))
            write_dfd_map(uniform_map(9))
            render()
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert g13 > r13 + 0.03 and g13 > b13 + 0.03, \
                f"stable: anchor-8 baseline not green {(r13, g13, b13)}"
            vq.run_thumb(g, set_anchor_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=anchor_va, r1=7, lr=RET_TRAP)
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert b13 > g13 + 0.03, \
                f"stable: +/-1 anchor change swallowed by hysteresis {(r13, g13, b13)}"
            vq.run_thumb(g, set_anchor_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=anchor_va, r1=8, lr=RET_TRAP)
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert g13 > r13 + 0.03 and g13 > b13 + 0.03, \
                f"stable: anchor-8 restore did not reclassify {(r13, g13, b13)}"

            # Physical-band change (aperture f/1 -> f/16) must bypass dedup even
            # when the DFD snapshot is unchanged and forced_done is set (P1-1).
            set_stable(0)
            set_stable(1)
            g.wmem(VA_LENS_FOCUS, struct.pack("<I", 2000))
            g.wmem(VA_LENS_FOCAL, struct.pack("<H", 500))
            g.wmem(VA_LENS_APEX, struct.pack("<h", 0))
            write_dfd_map(uniform_map(10))
            for _ in range(4):
                render()
            r13, g13, b13 = rgb_at(480, 300)
            assert b13 > g13 + 0.03, \
                f"stable: far-edge blue expected before aperture change {(r13, g13, b13)}"
            g.wmem(VA_LENS_APEX, struct.pack("<h", 2048))  # f/16
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert g13 > r13 + 0.03 and g13 > b13 + 0.03, \
                f"stable: physical band not refreshed under dedup {(r13, g13, b13)}"
            g.wmem(VA_LENS_APEX, struct.pack("<h", 0))

            # Isolated glitch 8 -> 4(reject) -> 8(dedup skip) -> 4(reject):
            # the dedup-skipped frame must clear pending candidates (P1-2).
            set_stable(0)
            set_stable(1)
            g.wmem(VA_LENS_FOCUS, struct.pack("<I", 2000))
            g.wmem(VA_LENS_FOCAL, struct.pack("<H", 500))
            g.wmem(VA_LENS_APEX, struct.pack("<h", 0))
            write_dfd_map(uniform_map(8))
            render()
            render()
            rej_before = struct.unpack("<I", g.rmem(rej_va, 4))[0]
            write_dfd_map(uniform_map(4))
            render()
            assert struct.unpack("<I", g.rmem(rej_va, 4))[0] == rej_before + 1, \
                "stable: first glitch frame was not rejected"
            write_dfd_map(uniform_map(8))   # same as last accepted raw -> dedup skip
            render()
            rej_mid = struct.unpack("<I", g.rmem(rej_va, 4))[0]
            assert rej_mid == rej_before + 1, "stable: recovery frame was not a clean dedup skip"
            write_dfd_map(uniform_map(4))
            render()
            rej_after = struct.unpack("<I", g.rmem(rej_va, 4))[0]
            assert rej_after == rej_before + 2, \
                f"stable: stale gate_pend bypassed debounce ({rej_before}->{rej_mid}->{rej_after})"

            # Off again: the same kind of unexplained jump renders immediately.
            set_stable(0)
            write_dfd_map(uniform_map(1))
            render()
            render()
            r13, g13, b13 = rgb_at(480, 300)
            assert r13 > g13 + 0.03, f"stable: off-state did not follow the map {(r13, g13, b13)}"
            print("[PASS] Test 13 (stable mode gate + debounce + focus-predicted shift): PASS!")

            # 14. Per-cell gate (introduced in stable mode v2; active in v4):
            # a local 5x5 block jump that the global median does not see is held
            # for one frame, then confirmed.
            g.wmem(VA_LENS_FOCUS, struct.pack("<I", 2000))
            g.wmem(VA_LENS_FOCAL, struct.pack("<H", 500))
            g.wmem(VA_LENS_APEX, struct.pack("<h", 0))
            vq.run_thumb(g, set_stable_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=stable_va, r1=1, lr=RET_TRAP)
            write_dfd_map(uniform_map(8))
            render()
            render()
            r14, g14, b14 = rgb_at(480, 300)
            assert g14 > r14 + 0.03 and g14 > b14 + 0.03, f"per-cell: seed failed {(r14, g14, b14)}"
            cell_rej_va = base + elf_sym_offset(elf, "s_cell_rejected")
            cell_before = struct.unpack("<I", g.rmem(cell_rej_va, 4))[0]
            mb2 = bytearray(uniform_map(8))
            for rr5 in range(10, 20):          # source rows 5..9 (both raw rows)
                for c5 in range(9, 14):        # source cols 9..13
                    mb2[rr5 * 48 + DFD_CELL_OFF + c5 * 2] = 4
                    mb2[rr5 * 48 + DFD_CELL_OFF + c5 * 2 + 1] = 4
            write_dfd_map(bytes(mb2))
            render()
            r14, g14, b14 = rgb_at(480, 300)
            assert g14 > r14 + 0.03, f"per-cell: block jump was not held {(r14, g14, b14)}"
            cell_mid = struct.unpack("<I", g.rmem(cell_rej_va, 4))[0]
            assert cell_mid > cell_before, "per-cell: no cell was rejected"
            render()
            render()
            render()
            r14, g14, b14 = rgb_at(480, 300)
            assert r14 > g14 + 0.03 and r14 > b14 + 0.03, \
                f"per-cell: block was not confirmed {(r14, g14, b14)}"
            vq.run_thumb(g, set_stable_va, 0x0A002FF0, {RET_TRAP}, h,
                         r0=stable_va, r1=0, lr=RET_TRAP)
            write_dfd_map(uniform_map(8))
            render()
            render()
            print("[PASS] Test 14 (per-cell gate: local block held + confirmed): PASS!")

            # 9. Playback / dirty OSD gate -> zero draw.
            g.wmem(VA_VA_MODE, bytes([2]))
            pd_play, fd_play, _ = render()
            assert pd_play == 0 and fd_play == 0, f"Playback gate leaked draws (pd={pd_play}, fd={fd_play})"
            g.wmem(VA_VA_MODE, bytes([1]))
            g.wmem(VA_OSD_STATE + 0x43, bytes([1]))
            pd_menu, fd_menu, _ = render()
            assert pd_menu == 0 and fd_menu == 0, f"OSD menu gate leaked draws (pd={pd_menu}, fd={fd_menu})"
            g.wmem(VA_OSD_STATE + 0x43, bytes([0]))
            print("[PASS] Test 9 (playback/menu gate: 0 HUD draws): PASS!")

            # 10. Clean hot-unload.
            unload_fn = int(exp["s5_plugin_unload"], 16) | 1
            name_va = 0x0A120400
            g.wmem(name_va, b"dofhud.s5p\x00")
            _, rc = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc == 0, f"Unload failed: rc={rc}"
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 0, f"Plugin still loaded: {led}"
            print("[PASS] Test 10 (clean hot-unload, 0 loaded): PASS!")

            # 11. POWER_OFF deinit: hot-reload, draw once, then fire the real
            # Core dram_sleep hook. on_deinit(POWER_OFF) must be pure RAM.
            stage_va = 0x0A010000
            dof_bytes = dof_bin.read_bytes()
            g.wmem(stage_va, dof_bytes)
            sp_hl = 0x0A002FE0
            g.wmem(sp_hl, struct.pack("<II", 0, 0))
            _, hl_rc = vq.run_thumb(
                g, int(exp["s5_plugin_hot_load"], 16) | 1, sp_hl, {RET_TRAP}, h,
                r0=name_va, r1=stage_va, r2=len(dof_bytes), r3=0, lr=RET_TRAP,
            )
            assert hl_rc == 0, f"Hot-reload failed: rc={hl_rc}"
            led2 = vq.read_ledger(g, ledger_addr)
            rec2 = next(r for r in led2["records"]
                        if r["name"] == "dofhud.s5p" and r["status"] == 0)
            assert rec2["load_base"] != 0
            settle(2)
            pd_po, _, _ = render()
            assert pd_po >= 1, f"Reloaded HUD did not draw (pd={pd_po})"

            VA_POWER_OFF = 0x0644F9BE
            g.wmem(VA_POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(VA_POWER_OFF + 4)
            vq.run_thumb(g, VA_POWER_OFF, 0x0A002FF0, {VA_POWER_OFF + 4}, h, lr=RET_TRAP)
            assert g.rmem(0x070FC000 + 0x0C, 1)[0] == 0, "env->loaded not cleared on POWER_OFF"
            print(f"[PASS] Test 11 (POWER_OFF: pure-RAM HUD teardown): PASS! -> {time.perf_counter()-t0:.2f}s")


if __name__ == "__main__":
    main()
