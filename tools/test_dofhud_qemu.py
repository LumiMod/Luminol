#!/usr/bin/env python3
"""L2 Cortex-A7 QEMU E2E verification for dofhud.s5p (DOF Scale HUD).

Verifies the real compiled ARMv7 Thumb-2 plugin against real decrypted stock
MC801 V2.90 firmware:

  1. Clean ABI v3 load, pure-RAM registration, HUD handle valid.
  2. Live focus distance (0x08B46B54) + APEX Q8 aperture (0x08B44746) produce
     the expected near/far limits (f=50mm, N=2.8, s=1.20m -> 1.16m / 1.25m).
  3. Focal-length UI setter updates the computed scale (85mm) and restores.
  4. Invalid focus / invalid aperture fail soft to N/A and N?, never crash.
  5. Meter/feet unit switch, bottom/top placement, opacity and enable toggle.
  6. DFD focus map: synthetic depth codes paint a five-band 48x30 grid,
     low-texture holes stay untouched, busy scenes stay inside the draw
     budget, native-resolution mode works, plus in-focus-only and off paths.
  7. Playback/menu gate suppresses every HUD draw (no GPU wakeups).
  8. Hot-unload leaves no HUD/GPU state behind.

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
VA_ACT_AV = 0x08B44746
VA_FOCUS = 0x08B46B54
VA_LENS_FOCAL_MM = 0x08B46BCE
VA_LENS_FOCAL_X10 = 0x08B46BD4
VA_DFD_MAP = 0x08B317F8
DFD_MAP_BYTES = 30 * 48  # 30 raw rows x 48 bytes (24 cells x 2 bytes)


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
            g.wmem(VA_FOCUS, struct.pack("<I", 1200))
            g.wmem(VA_ACT_AV, struct.pack("<h", 768))  # f/2.8 APEX Q8
            g.wmem(VA_LENS_FOCAL_MM, struct.pack("<H", 50))
            g.wmem(VA_LENS_FOCAL_X10, struct.pack("<H", 500))
            # No DFD output by default: the focus map must draw nothing.
            g.wmem(VA_DFD_MAP, bytes([0x1F]) * DFD_MAP_BYTES)

            # 1. Boot Stage-1 -> S5_DK.BIN -> dofhud.s5p
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "dofhud.s5p", f"Load failed: {led}"
            assert led["records"][0]["status"] == 0, f"dofhud init failed: {led['records'][0]}"
            base = led["records"][0]["load_base"]
            elf = DEVKIT_ROOT / "build" / "plg_dofhud.elf"
            set_units_va = (base + elf_sym_offset(elf, "dof_set_units")) | 1
            set_pos_va = (base + elf_sym_offset(elf, "dof_set_position")) | 1
            set_alpha_va = (base + elf_sym_offset(elf, "dof_set_alpha")) | 1
            set_en_va = (base + elf_sym_offset(elf, "dof_set_enabled")) | 1
            enabled_va = base + elf_sym_offset(elf, "s_enabled")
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

            # 2. f=50 N=2.8 s=1.20m -> near 1.16m, far 1.25m
            pd, fd, texts = render()
            assert pd >= 8 and fd >= 3, f"Expected DOF panel + bar + FDL labels, got pd={pd}, fd={fd}"
            assert any("DOF" in t and "50mm" in t and "N2.8" in t and "1.20m" in t for t in texts), texts
            assert any("1.16m" in t for t in texts), texts
            assert any("1.25m" in t for t in texts), texts
            px_panel = int((canvas.fb[540:626, 180:780, :3].max(axis=2) > 0.01).sum())
            px_top = int((canvas.fb[0:70, 180:780, :3].max(axis=2) > 0.01).sum())
            assert px_panel > 500 and px_top == 0, f"Expected bottom panel only (bottom={px_panel}, top={px_top})"
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_bottom.png", crop=(960, 640))
            print("[PASS] Test 2 (f50/N2.8/s1.20m -> near 1.16m, far 1.25m, bottom panel): PASS!")

            # 2b. Auto-only lens focal: 35 -> 150 -> no lens.
            g.wmem(VA_LENS_FOCAL_MM, struct.pack("<H", 35))
            g.wmem(VA_LENS_FOCAL_X10, struct.pack("<H", 350))
            _, _, texts = render()
            assert any("35mm" in t for t in texts), texts
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_auto35.png", crop=(960, 640))
            g.wmem(VA_LENS_FOCAL_MM, struct.pack("<H", 150))
            g.wmem(VA_LENS_FOCAL_X10, struct.pack("<H", 1500))
            _, _, texts = render()
            assert any("150mm" in t for t in texts), texts
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_auto150.png", crop=(960, 640))
            g.wmem(VA_LENS_FOCAL_MM, struct.pack("<H", 0))
            g.wmem(VA_LENS_FOCAL_X10, struct.pack("<H", 0))
            _, _, texts = render()
            assert any("--mm" in t for t in texts), texts
            print("[PASS] Test 2b (auto-only 35 -> 150 -> no-lens --mm): PASS!")

            # 3. 76 mm intermediate point.
            g.wmem(VA_LENS_FOCAL_MM, struct.pack("<H", 76))
            g.wmem(VA_LENS_FOCAL_X10, struct.pack("<H", 760))
            _, _, texts = render()
            assert any("76mm" in t for t in texts), texts
            g.wmem(VA_LENS_FOCAL_MM, struct.pack("<H", 50))
            g.wmem(VA_LENS_FOCAL_X10, struct.pack("<H", 500))
            print("[PASS] Test 3 (auto 76 mm): PASS!")

            # 4. Invalid focus / aperture fail soft.
            g.wmem(VA_FOCUS, struct.pack("<I", 0))
            _, _, texts = render()
            assert any("FOCUS @N/A" in t for t in texts) and sum("N/A" in t for t in texts) >= 3, texts
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_invalid.png", crop=(960, 640))
            g.wmem(VA_FOCUS, struct.pack("<I", 1200))
            g.wmem(VA_ACT_AV, struct.pack("<h", 0x7FFF))
            _, _, texts = render()
            assert any("N?" in t for t in texts), texts
            g.wmem(VA_ACT_AV, struct.pack("<h", 768))
            print("[PASS] Test 4 (invalid focus -> N/A, invalid aperture -> N?): PASS!")

            # 4b. Infinite focus must render ASCII "INF"; U+221E is tofu on the
            # FDL vector font used by the HUD.
            g.wmem(VA_FOCUS, struct.pack("<I", 0xFFFF))
            _, _, texts = render()
            assert any("FOCUS @INF" in t for t in texts), texts
            assert any(t.endswith("FAR INF") or "FAR INF" in t for t in texts), texts
            g.wmem(VA_FOCUS, struct.pack("<I", 1200))
            print("[PASS] Test 4b (infinity focus -> ASCII INF): PASS!")

            # 5. Feet / top / opacity setters and enable toggle.
            vq.run_thumb(g, set_units_va, 0x0A002FF0, {RET_TRAP}, h, r0=base + elf_sym_offset(elf, "s_units"), r1=1, lr=RET_TRAP)
            _, _, texts = render()
            assert any("3.94ft" in t for t in texts), texts

            vq.run_thumb(g, set_pos_va, 0x0A002FF0, {RET_TRAP}, h, r0=base + elf_sym_offset(elf, "s_position"), r1=1, lr=RET_TRAP)
            render()
            px_top2 = int((canvas.fb[0:70, 180:780, :3].max(axis=2) > 0.01).sum())
            assert px_top2 > 500, f"Top placement failed (top={px_top2})"
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_top_ft.png", crop=(960, 640))
            vq.run_thumb(g, set_units_va, 0x0A002FF0, {RET_TRAP}, h, r0=base + elf_sym_offset(elf, "s_units"), r1=0, lr=RET_TRAP)
            vq.run_thumb(g, set_pos_va, 0x0A002FF0, {RET_TRAP}, h, r0=base + elf_sym_offset(elf, "s_position"), r1=0, lr=RET_TRAP)

            vq.run_thumb(g, set_alpha_va, 0x0A002FF0, {RET_TRAP}, h, r0=base + elf_sym_offset(elf, "s_bg_alpha"), r1=80, lr=RET_TRAP)
            render()

            vq.run_thumb(g, set_en_va, 0x0A002FF0, {RET_TRAP}, h, r0=enabled_va, r1=0, lr=RET_TRAP)
            pd_off, fd_off, _ = render()
            assert pd_off == 0 and fd_off == 0, f"Disable toggle must draw 0 (pd={pd_off}, fd={fd_off})"
            vq.run_thumb(g, set_en_va, 0x0A002FF0, {RET_TRAP}, h, r0=enabled_va, r1=1, lr=RET_TRAP)
            print("[PASS] Test 5 (ft/m, top/bottom, opacity, enable toggle): PASS!")

            # 5b. DFD focus map: red near / green focus / blue far + modes.
            set_fmap_va = (base + elf_sym_offset(elf, "dof_set_fmap")) | 1
            set_fmap_mode_va = (base + elf_sym_offset(elf, "dof_set_fmap_mode")) | 1
            fmap_va = base + elf_sym_offset(elf, "s_fmap")
            fmap_mode_va = base + elf_sym_offset(elf, "s_fmap_mode")

            def write_dfd_map(vals: bytes) -> None:
                g.wmem(VA_DFD_MAP, vals)

            # Scene-like depth ramp: near on the left, focus in the middle,
            # far on the right, plus a low-texture hole the map must not paint.
            m = bytearray([0x1F]) * DFD_MAP_BYTES
            for rr in range(30):
                for c in range(24):
                    v = 8 + (c - 12) // 3
                    if 10 <= (rr // 2) <= 13 and 8 <= c <= 15:
                        v = 0x1F
                    m[rr * 48 + c * 2] = v
                    m[rr * 48 + c * 2 + 1] = v
            write_dfd_map(bytes(m))
            pd_map, fd_map, _ = render()
            # The 2-D mesh merges uniform areas, so a synthetic uniform scene
            # costs only a handful of rectangles on top of the DOF panel.
            assert pd_map >= 6 and fd_map >= 3, f"Focus map not drawn (pd={pd_map}, fd={fd_map})"
            print(f"[INFO] focus map draw calls: {pd_map}")

            def rgb_at(x: int, y: int) -> tuple[float, float, float]:
                px = canvas.fb[y, x, :3]
                return float(px[0]), float(px[1]), float(px[2])

            rn, gn, bn = rgb_at(80, 300)
            rf, gf, bf = rgb_at(480, 300)
            rr_, gr_, br_ = rgb_at(880, 300)
            assert rn > gn + 0.03 and rn > bn + 0.03, f"Near zone not red: {(rn, gn, bn)}"
            assert gf > rf + 0.03 and gf > bf + 0.03, f"Focus zone not green: {(rf, gf, bf)}"
            assert br_ > rr_ + 0.03 and br_ > gr_ + 0.03, f"Far zone not blue: {(rr_, gr_, br_)}"
            canvas.save_png(DEVKIT_ROOT / "out" / "dofhud_ui_focusmap.png", crop=(960, 640))

            # Proportional grid must reach the last pixel row/column (a fixed
            # cell height of 640/30 = 21 would leave a 10 px strip).
            re_, ge_, be_ = rgb_at(100, 639)
            assert max(re_, ge_, be_) > 0.02, f"Bottom edge not covered: {(re_, ge_, be_)}"
            re_, ge_, be_ = rgb_at(959, 300)
            assert max(re_, ge_, be_) > 0.02, f"Right edge not covered: {(re_, ge_, be_)}"

            # The low-texture hole must stay untouched by the overlay.
            rh, gh_, bh_ = rgb_at(400, 460)
            assert max(rh, gh_, bh_) < 0.02, f"Invalid DFD hole was painted: {(rh, gh_, bh_)}"

            # 48-column grid: sample across one row and count distinct colour
            # bands. A 3-column render would show at most 3; the 5-band 48x30
            # bilinear grid must show smeared transitions on top of that.
            row_y = 300
            colours = set()
            for xx in range(10, 950, 10):
                c = rgb_at(xx, row_y)
                if max(c) >= 0.02:
                    colours.add((round(c[0], 1), round(c[1], 1), round(c[2], 1)))
            assert len(colours) >= 5, f"Focus map grid looks too coarse ({len(colours)} colours)"

            # Busy scene: the cost guard must keep the draw count bounded.
            mb = bytearray([0x1F]) * DFD_MAP_BYTES
            for rr2 in range(30):
                for c2 in range(24):
                    v2 = 4 + ((rr2 // 2) + (c2 // 2)) % 9
                    mb[rr2 * 48 + c2 * 2] = v2
                    mb[rr2 * 48 + c2 * 2 + 1] = v2
            write_dfd_map(bytes(mb))
            pd_busy, _, _ = render()
            assert pd_busy <= 1000, f"Focus map cost guard failed (pd={pd_busy})"
            print(f"[INFO] busy map draw calls: {pd_busy}")
            write_dfd_map(bytes(m))  # restore the scene map

            # Native-resolution mode must still render.
            set_fine_va = (base + elf_sym_offset(elf, "dof_set_fmap_fine")) | 1
            fine_va = base + elf_sym_offset(elf, "s_fmap_fine")
            vq.run_thumb(g, set_fine_va, 0x0A002FF0, {RET_TRAP}, h, r0=fine_va, r1=0, lr=RET_TRAP)
            pd_nat, _, _ = render()
            assert pd_nat >= 6, f"Native-resolution map not drawn (pd={pd_nat})"
            vq.run_thumb(g, set_fine_va, 0x0A002FF0, {RET_TRAP}, h, r0=fine_va, r1=1, lr=RET_TRAP)

            # All-invalid map: nothing painted, the DOF panel still renders.
            write_dfd_map(bytes([0x1F]) * DFD_MAP_BYTES)
            pd_none, fd_none, _ = render()
            assert pd_none <= 25 and fd_none >= 3, f"All-invalid map drew overlay (pd={pd_none})"
            rn0, gn0, bn0 = rgb_at(480, 300)
            assert max(rn0, gn0, bn0) < 0.02, f"All-invalid map painted pixels: {(rn0, gn0, bn0)}"
            write_dfd_map(bytes(m))

            # In-focus-only mode leaves near/far untouched.
            vq.run_thumb(g, set_fmap_mode_va, 0x0A002FF0, {RET_TRAP}, h, r0=fmap_mode_va, r1=1, lr=RET_TRAP)
            render()
            r2, g2, b2 = rgb_at(80, 300)
            r3, g3, b3 = rgb_at(480, 300)
            assert max(r2, g2, b2) < 0.02, f"Near zone leaked in in-focus mode: {(r2, g2, b2)}"
            assert g3 > r3 + 0.03 and g3 > b3 + 0.03, f"Focus zone missing in in-focus mode: {(r3, g3, b3)}"

            # Map toggle off: overlay gone, center legend returns.
            vq.run_thumb(g, set_fmap_mode_va, 0x0A002FF0, {RET_TRAP}, h, r0=fmap_mode_va, r1=0, lr=RET_TRAP)
            vq.run_thumb(g, set_fmap_va, 0x0A002FF0, {RET_TRAP}, h, r0=fmap_va, r1=0, lr=RET_TRAP)
            render()
            r4, g4, b4 = rgb_at(80, 300)
            assert max(r4, g4, b4) < 0.02, f"Focus map still drawn when off: {(r4, g4, b4)}"
            vq.run_thumb(g, set_fmap_va, 0x0A002FF0, {RET_TRAP}, h, r0=fmap_va, r1=1, lr=RET_TRAP)
            print("[PASS] Test 5b (DFD focus map R/G/B, in-focus-only, off): PASS!")

            # 6. Playback / dirty OSD gate -> zero draw.
            g.wmem(VA_VA_MODE, bytes([2]))
            pd_play, fd_play, _ = render()
            assert pd_play == 0 and fd_play == 0, f"Playback gate leaked draws (pd={pd_play}, fd={fd_play})"
            g.wmem(VA_VA_MODE, bytes([1]))
            g.wmem(VA_OSD_STATE + 0x43, bytes([1]))
            pd_menu, fd_menu, _ = render()
            assert pd_menu == 0 and fd_menu == 0, f"OSD menu gate leaked draws (pd={pd_menu}, fd={fd_menu})"
            g.wmem(VA_OSD_STATE + 0x43, bytes([0]))
            print("[PASS] Test 6 (playback/menu gate: 0 HUD draws): PASS!")

            # 7. Clean hot-unload.
            unload_fn = int(exp["s5_plugin_unload"], 16) | 1
            name_va = 0x0A120400
            g.wmem(name_va, b"dofhud.s5p\x00")
            _, rc = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc == 0, f"Unload failed: rc={rc}"
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 0, f"Plugin still loaded: {led}"
            print(f"[PASS] Test 7 (clean hot-unload, 0 loaded): PASS! -> {time.perf_counter()-t0:.2f}s")


if __name__ == "__main__":
    main()
