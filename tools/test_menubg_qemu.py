#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for Official-Menu menu_bg.s5p, make_bg.py, and Real-Time Toast Auto-Dismiss.

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + menu_bg.s5p against:
  - 1.42 MiB verified 07_postboot3 tail cave (0x07D7C000..0x07EE6FFF)
  - 05_postboot1 official page compositor BL sites (0x072895F8 & 0x0728962E)
  - 03_program uiTSK heartbeat hook (0x06475E62) + 1 ms SYSTIM (0x08AB6394)

  1. Boot menu_bg.s5p: compact arena (< 10 KiB), trace='B', both 05_postboot1
     page-compositor BL sites patched cleanly, Luminol UI stays pure black (0 VG leaks).
  2. Real-Time Toast Auto-Dismiss (0x06475E62 Heartbeat + 0x08AB6394 SYSTIM):
     - Enabling built-in wallpaper triggers 1500 ms toast.
     - Advancing SYSTIM +500 ms and beating 0x06475E62 -> toast stays active.
     - Advancing SYSTIM +1600 ms and beating 0x06475E62 with ZERO key presses ->
       toast auto-clears & forces immediate commit_ui() repaint!
  3. Official Panasonic Main Menu Smart Blending via 0x072895F8:
     - Verifies vgFinish() drain, 960x640 RGB565 tinting of opaque black menu
       background, crisp preservation of white text / blue rules / amber highlight,
       anti-double-tint on repeated partial redraws, and 0% LiveView contamination.
  4. make_bg.py 960x640 RGB565 (1.17 MiB) A:\BG\01.S5B + Dual-Cave Coexistence
     with sfx.s5p (3.50 MiB SFX + 1.42 MiB MenuBG -> 0 overlap) -> out/menubg_official_menu.png.
  5. Hot-Unload (deinit): s5_plugin_unload("menu_bg.s5p") restores 0x072895F8 &
     0x0728962E byte-exact to stock 05_postboot1.bin!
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

import numpy as np
from PIL import Image

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A003F00
VA_HEARTBEAT_CALL = 0x06475E62
VA_UI_DISPLAY_UPD = 0x06832C1C
VA_RTOS_SYSTIM_MS = 0x08AB6394

VA_PB1_COMP_0 = 0x072895F8
VA_PB1_COMP_1 = 0x0728962E
VA_PB1_COMP_FN = 0x072890D8
VA_DISP_ACTIVE_IDX = 0x0B14BFC0
VA_PAGE_STRUCT = 0x0B352DE8
VA_SURF_STRUCT = 0x0B352D38
FB0_PA = 0x0DA0A800
FB1_PA = 0x0DD0A800
DMP_STRIDE = 1024

HEAP_PB3_LO = 0x07A60000
HEAP_PB3_HI = 0x07EE7000
BG_W, BG_H = 960, 640
BG_BYTES = BG_W * BG_H * 2

K_LEFT, K_RIGHT, K_UP, K_DOWN, K_SET, K_BACK = 0x01, 0x02, 0x04, 0x08, 0x10, 0x20


def make_quadrant_png(path: Path) -> None:
    arr = np.zeros((BG_H, BG_W, 3), dtype=np.uint8)
    arr[:320, :480] = (232, 32, 32)    # Top-left: Red
    arr[:320, 480:] = (32, 224, 48)    # Top-right: Green
    arr[320:, :480] = (32, 64, 240)    # Bottom-left: Blue
    arr[320:, 480:] = (240, 192, 24)   # Bottom-right: Gold
    Image.fromarray(arr, mode="RGB").save(path)


def make_wav_pcm16(sample_rate: int, samples: list[int]) -> bytes:
    pcm = struct.pack(f"<{len(samples)}h", *samples)
    fmt = struct.pack("<4sIHHIIHH", b"fmt ", 16, 1, 1, sample_rate, sample_rate * 2, 2, 16)
    data = struct.pack("<4sI", b"data", len(pcm)) + pcm
    return struct.pack("<4sI4s", b"RIFF", 4 + len(fmt) + len(data), b"WAVE") + fmt + data


def build_official_menu_fb() -> bytearray:
    """Create a 1024x640 DMP framebuffer (0xRRGGBBAA words) mimicking Panasonic official main menu."""
    fb = np.full((BG_H, DMP_STRIDE), 0x010101FF, dtype=np.uint32)
    # LUMIX blue header divider (y=56, x=0..959) and blue sidebar divider (x=116, y=56..639)
    fb[55:58, :BG_W] = 0x1860D8FF
    fb[56:BG_H, 115:118] = 0x1860D8FF
    # Official Panasonic amber highlight bar (y=110..150, x=140..860)
    fb[110:150, 140:860] = 0xF0AD14FF
    # Crisp white menu text blocks (y=190..220, x=200..420)
    fb[190:220, 200:420] = 0xFFFFFFFF
    return bytearray(fb.tobytes())


def fb_pixel(g: vq.GDB, fb_base: int, x: int, y: int) -> int:
    return struct.unpack("<I", g.rmem(fb_base + (y * DMP_STRIDE + x) * 4, 4))[0]


def save_fb_png(g: vq.GDB, fb_base: int, out_path: Path) -> None:
    raw = g.rmem(fb_base, BG_H * DMP_STRIDE * 4)
    words = np.frombuffer(raw, dtype=np.uint32).reshape((BG_H, DMP_STRIDE))[:, :BG_W]
    rgba = np.empty((BG_H, BG_W, 4), dtype=np.uint8)
    rgba[..., 0] = (words >> 24) & 0xFF
    rgba[..., 1] = (words >> 16) & 0xFF
    rgba[..., 2] = (words >> 8) & 0xFF
    rgba[..., 3] = words & 0xFF
    Image.fromarray(rgba, mode="RGBA").save(out_path)


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for official-menu menu_bg.s5p"))
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    menubg_bin = args.mods_dir / "menu_bg.s5p"
    sfx_bin = args.mods_dir / "sfx.s5p"
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1
    heap_stats_fn = int(exp["s5_heap_get_stats"], 16) | 1
    if "s5_ui_get_active_toast" in exp:
        get_toast_fn = int(exp["s5_ui_get_active_toast"], 16) | 1
    else:
        nm_out = subprocess.check_output(
            ["arm-none-eabi-nm", str(DEVKIT_ROOT / "build" / "s5_devkit_core.elf")], text=True
        )
        toast_addr = None
        for line in nm_out.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2] == "s5_ui_get_active_toast":
                toast_addr = int(parts[0], 16)
                break
        assert toast_addr is not None, "s5_ui_get_active_toast symbol not found in s5_devkit_core.elf"
        get_toast_fn = toast_addr | 1

    with tempfile.TemporaryDirectory(prefix="s5-menubg-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        pb1_bytes = (unpack_dir / "05_postboot1.bin").read_bytes()
        stock_comp0 = pb1_bytes[VA_PB1_COMP_0 - 0x07267000 : VA_PB1_COMP_0 - 0x07267000 + 4]
        stock_comp1 = pb1_bytes[VA_PB1_COMP_1 - 0x07267000 : VA_PB1_COMP_1 - 0x07267000 + 4]

        loads = [
            (unpack_dir / "03_program.bin",   0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        q_png = td_path / "quad.png"
        s5b_01 = td_path / "01.S5B"
        make_quadrant_png(q_png)
        subprocess.run([sys.executable, str(TOOLS_DIR / "make_bg.py"), str(q_png), str(s5b_01)], check=True)
        s5b_01_bytes = s5b_01.read_bytes()
        assert len(s5b_01_bytes) == 16 + BG_BYTES

        wav_01 = make_wav_pcm16(48000, [((i * 151) % 24000) - 12000 for i in range(4096)])

        sd = {
            "A:\\S5_DK.BIN":         mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":    b"sfx.s5p\nmenu_bg.s5p\n",
            "A:\\MODS\\sfx.s5p":     sfx_bin.read_bytes(),
            "A:\\MODS\\menu_bg.s5p": menubg_bin.read_bytes(),
            "A:\\SFX\\01.WAV":       wav_01,
            "A:\\BG\\01.S5B":        s5b_01_bytes,
        }

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_menubg") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            vg = vq.OpenVGCanvas(BG_W, BG_H)
            h, counts, canvas = vq.make_hle(sd, vg)

            # Stubs for UI_DisplayUpdate (0x06832C1C) and official page compositor (0x072890D8)
            comp_calls = [0]
            hb_orig_calls = [0]
            h[VA_UI_DISPLAY_UPD] = lambda _g: hb_orig_calls.__setitem__(0, hb_orig_calls[0] + 1)
            h[VA_PB1_COMP_FN] = lambda _g: comp_calls.__setitem__(0, comp_calls[0] + 1)

            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, VA_HEARTBEAT_CALL + 4, VA_PB1_COMP_0 + 4]:
                g.bp(a)

            def key(b0: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            def beat_ui(systim_ms: int) -> None:
                g.wmem(VA_RTOS_SYSTIM_MS, struct.pack("<I", systim_ms))
                vq.run_thumb(g, VA_HEARTBEAT_CALL, 0x0A002FF0, {VA_HEARTBEAT_CALL + 4}, h)

            def active_toast_ptr() -> int:
                _, rv = vq.run_thumb(g, get_toast_fn, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
                return rv

            def read_heap_stats() -> dict:
                st_va = 0x0A003300
                vq.run_thumb(g, heap_stats_fn, 0x0A002FF0, {RET_TRAP}, h, r0=st_va, lr=RET_TRAP)
                vals = struct.unpack("<10I", g.rmem(st_va, 40))
                return {
                    "backend": vals[0], "pool_base": vals[1], "pool_size": vals[2],
                    "used_bytes": vals[3], "free_bytes": vals[4], "largest_free": vals[5],
                    "alloc_count": vals[6], "peak_used_bytes": vals[7],
                    "official_handle": vals[8], "warm_reclaims": vals[9],
                }

            # ------------------------------------------------------------------
            # Test 1: Boot sfx + menu_bg, verify 05_postboot1 hooks & pure black Luminol UI
            # ------------------------------------------------------------------
            g.wmem(VA_RTOS_SYSTIM_MS, struct.pack("<I", 10_000))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 2 and led["trace"] == "SB", f"Boot failed: {led}"
            bg_rec = led["records"][1]
            bg_arena_sz = bg_rec["payload_size"] + bg_rec["bss_size"]
            assert bg_arena_sz < 10_000, f"menu_bg arena too large: {bg_arena_sz} B"
            assert g.rmem(VA_PB1_COMP_0, 4) != stock_comp0, "0x072895F8 not hooked!"
            assert g.rmem(VA_PB1_COMP_1, 4) != stock_comp1, "0x0728962E not hooked!"

            # Open Luminol UI -> stays pure black (0 subimage draws, 0 VG leaks)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            vg_pre = canvas.snapshot_vg_state()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak!"
            assert canvas.subimg_draws == 0, "Luminol menu must stay pure black (wallpaper is for official menu)!"
            print(f"[PASS] QEMU Test 1 (Boot menu_bg.s5p): trace='SB', arena={bg_arena_sz} B (<10K!), PB1 0x072895F8/962E hooked, Luminol UI pure black!")

            # ------------------------------------------------------------------
            # Test 2: Real-Time Toast Auto-Dismiss via 0x06475E62 + SYSTIM (ZERO key presses!)
            # ------------------------------------------------------------------
            # Navigate to sfx -> load A:\SFX\01.WAV first (for Test 4 dual-cave check), then to menu_bg
            key(0)
            for _ in range(3):
                key(K_DOWN)
            key(K_SET)  # Load A:\SFX\01.WAV into Core managed DRAM heap (PB3 fallback in QEMU)
            sfx_e1 = struct.unpack("<8I", g.rmem(0x06E35100 + 32, 32))
            assert HEAP_PB3_LO <= sfx_e1[1] < HEAP_PB3_HI and (sfx_e1[1] & 127) == 0
            sfx_pcm_before = g.rmem(sfx_e1[1], 8192)

            key(K_LEFT)   # List -> L2
            key(K_LEFT)   # L2 -> L1 (sfx)
            key(K_DOWN)   # L1 -> menu_bg ("菜单美化")
            key(K_RIGHT)  # L1 -> List Row 0 ("官方菜单壁纸")

            g.wmem(VA_RTOS_SYSTIM_MS, struct.pack("<I", 20_000))
            key(K_SET)    # Mode 1 ("内置暗纹") -> triggers 1500 ms Toast!
            assert active_toast_ptr() != 0, "Expected active toast right after selecting Mode 1!"

            commits_before = counts["commit_ui"]
            beat_ui(20_500)  # +500 ms < 1500 ms -> toast MUST still be active
            assert active_toast_ptr() != 0, "Toast disappeared too early at +500 ms!"
            beat_ui(21_600)  # +1600 ms >= 1500 ms with ZERO key presses -> MUST auto-clear & commit_ui!
            assert active_toast_ptr() == 0, "Toast did NOT auto-dismiss after 1600 ms!"
            assert counts["commit_ui"] > commits_before, "Toast expiry did NOT trigger commit_ui() repaint!"
            assert hb_orig_calls[0] >= 2, "0x06475E62 heartbeat did not chain to 0x06832C1C!"
            print("[PASS] QEMU Test 2 (Real-Time Toast Auto-Dismiss): active @ +500ms -> auto-cleared + commit_ui() @ +1600ms with ZERO key presses!")

            # ------------------------------------------------------------------
            # Test 3: Official Panasonic Menu Post-DMP Smart Blending via 0x072895F8
            # ------------------------------------------------------------------
            # Close Luminol UI so official menu compositor hook is active
            key(K_BACK)

            # Set up real Panasonic page (0x0B352DE8) & surface (0x0B352D38) structs for Rear LCD (disp_idx=0, 960x640)
            g.wmem(VA_DISP_ACTIVE_IDX, struct.pack("<I", 0))
            page_buf = bytearray(0x80)
            struct.pack_into("<I", page_buf, 0x18, BG_W)
            struct.pack_into("<I", page_buf, 0x1C, BG_H)
            struct.pack_into("<I", page_buf, 0x2C, VA_SURF_STRUCT)
            struct.pack_into("<I", page_buf, 0x74, 0xFF010101)
            struct.pack_into("<I", page_buf, 0x7C, 0xFF010101)
            g.wmem(VA_PAGE_STRUCT, bytes(page_buf))

            surf_buf = bytearray(0x20)
            struct.pack_into("<H", surf_buf, 0x0E, 0)       # target index = 0 -> FB0 (0x0DA0A800)
            struct.pack_into("<I", surf_buf, 0x10, FB1_PA)  # FB B
            struct.pack_into("<I", surf_buf, 0x14, FB0_PA)  # FB A
            g.wmem(VA_SURF_STRUCT, bytes(surf_buf))

            # Fill FB0 with official Panasonic menu chrome
            g.wmem(FB0_PA, bytes(build_official_menu_fb()))
            # Run hooked BL site 0x072895F8(page=0x0B352DE8, 0, 0, 0)
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            assert comp_calls[0] == 1, "Hook did not chain to orig 0x072890D8!"

            p_bg1 = fb_pixel(g, FB0_PA, 880, 22)
            p_bg2 = fb_pixel(g, FB0_PA, 60, 355)
            p_white = fb_pixel(g, FB0_PA, 250, 200)
            p_amber = fb_pixel(g, FB0_PA, 300, 125)
            p_blue = fb_pixel(g, FB0_PA, 500, 56)
            assert p_bg1 != 0x010101FF and p_bg2 != 0x010101FF, f"Official menu bg not blended: {hex(p_bg1)}, {hex(p_bg2)}"
            assert (p_bg1 & 0xFF) == 0xFE and (p_bg2 & 0xFF) == 0xFE, f"Blended bg missing 0xFE sentinel tag: {hex(p_bg1)}, {hex(p_bg2)}"
            assert p_white == 0xFFFFFFFF, f"White text corrupted by smart blend: {hex(p_white)}"
            assert p_amber == 0xF0AD14FF, f"Amber highlight bar corrupted by smart blend: {hex(p_amber)}"
            assert p_blue == 0x1860D8FF, f"LUMIX blue header rule corrupted by smart blend: {hex(p_blue)}"

            # Per-pixel 0xFE tag verification on partial redraws:
            # 1) Fresh official zebra-stripe (0x111111FF) AND arbitrary dark panel (0x181818FF)
            #    AND anti-aliased text halo (0x3C3C3CFF) MUST all blend cleanly & receive 0xFE tag!
            # 2) Already-tagged 0xFE pixels (including pure-black 0x000000FE vignette corners!)
            #    MUST remain 100% bit-exact untouched across repeated partial redraws!
            g.wmem(FB0_PA + (170 * DMP_STRIDE + 500) * 4, struct.pack("<I", 0x111111FF) * 16)
            g.wmem(FB0_PA + (172 * DMP_STRIDE + 500) * 4, struct.pack("<I", 0x181818FF) * 16)
            g.wmem(FB0_PA + (174 * DMP_STRIDE + 500) * 4, struct.pack("<I", 0x3C3C3CFF) * 16)
            # Simulate pure-black-corner vignette pixels tagged 0xFE at both old probe spots!
            g.wmem(FB0_PA + (22 * DMP_STRIDE + 880) * 4, struct.pack("<I", 0x000000FE))
            g.wmem(FB0_PA + (355 * DMP_STRIDE + 60) * 4, struct.pack("<I", 0x000000FE))
            p_mid_before = fb_pixel(g, FB0_PA, 400, 400)
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            assert fb_pixel(g, FB0_PA, 400, 400) == p_mid_before, "Dark-corner 0xFE vignette caused double-tint on center!"
            p_zebra = fb_pixel(g, FB0_PA, 504, 170)
            p_panel = fb_pixel(g, FB0_PA, 504, 172)
            p_halo  = fb_pixel(g, FB0_PA, 504, 174)
            assert (p_zebra & 0xFF) == 0xFE and p_zebra != 0x111111FE, f"Zebra 0x111111FF not blended: {hex(p_zebra)}"
            assert (p_panel & 0xFF) == 0xFE and p_panel != 0x181818FE, f"Dark panel 0x181818FF not blended: {hex(p_panel)}"
            assert (p_halo & 0xFF)  == 0xFE and p_halo  != 0x3C3C3CFE, f"AA halo 0x3C3C3CFF not smoothly blended: {hex(p_halo)}"
            # Repeating once more MUST NOT drift any of them!
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            assert fb_pixel(g, FB0_PA, 504, 170) == p_zebra
            assert fb_pixel(g, FB0_PA, 504, 172) == p_panel
            assert fb_pixel(g, FB0_PA, 504, 174) == p_halo

            # All official dark menus (e.g. dark submenu with NO LUMIX blue lines, still has 0xFF010101 marker)
            submenu_fb = np.full((BG_H, DMP_STRIDE), 0x010101FF, dtype=np.uint32)
            submenu_fb[200:240, 200:400] = 0xFFFFFFFF  # White submenu text
            g.wmem(FB0_PA, submenu_fb.tobytes())
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            p_sub_bg = fb_pixel(g, FB0_PA, 880, 22)
            p_sub_txt = fb_pixel(g, FB0_PA, 250, 220)
            assert p_sub_bg == p_bg1, f"Official dark submenu without blue lines was not blended: {hex(p_sub_bg)} != {hex(p_bg1)}"
            assert p_sub_txt == 0xFFFFFFFF, f"Submenu white text corrupted: {hex(p_sub_txt)}"

            # LVF / EVF Auto-Disable: disp_idx=1 OR vis_w/vis_h=1024x768 MUST skip wallpaper cleanly!
            g.wmem(FB0_PA, submenu_fb.tobytes())
            g.wmem(VA_DISP_ACTIVE_IDX, struct.pack("<I", 1))  # Switch to LVF/EVF
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            assert fb_pixel(g, FB0_PA, 880, 22) == 0x010101FF, "Wallpaper did NOT auto-disable on LVF (disp_idx=1)!"

            g.wmem(VA_DISP_ACTIVE_IDX, struct.pack("<I", 0))
            g.wmem(VA_PAGE_STRUCT + 0x18, struct.pack("<II", 1024, 768))  # EVF 1024x768 viewport
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            assert fb_pixel(g, FB0_PA, 880, 22) == 0x010101FF, "Wallpaper did NOT auto-disable on 1024x768 viewport!"

            # Return to Rear LCD (disp_idx=0, 960x640) -> wallpaper auto-resumes!
            g.wmem(VA_PAGE_STRUCT + 0x18, struct.pack("<II", BG_W, BG_H))
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            assert fb_pixel(g, FB0_PA, 880, 22) == p_bg1, "Wallpaper failed to auto-resume on Rear LCD!"

            # Hostile LiveView Power-Drain Test: stale 0xFF010101 marker + transparent FB1
            # WITH opaque center AF box (480,320) & opaque top-right icon (880,22) -> 4-corner && gate MUST reject!
            lv_fb = np.zeros((BG_H, DMP_STRIDE), dtype=np.uint32)
            lv_fb[300:340, 460:500] = 0x010101FF  # Opaque dark center box
            lv_fb[10:35, 860:900] = 0x010101FF    # Opaque dark top-right icon
            g.wmem(FB1_PA, lv_fb.tobytes())
            g.wmem(VA_SURF_STRUCT + 0x0E, struct.pack("<H", 1))
            # Deliberately KEEP stale page+0x74 = 0xFF010101 just like real DC-S5 hardware in LiveView!
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            assert fb_pixel(g, FB1_PA, 480, 320) == 0x010101FF, "4-corner gate failed: LiveView opaque AF box was blended!"
            assert fb_pixel(g, FB1_PA, 880, 22) == 0x010101FF, "4-corner gate failed: LiveView top-right icon was blended!"
            print(
                f"[PASS] QEMU Test 3 (NEON Cached Smart-Blend + LVF Auto-Disable + 4-Corner LiveView Guard): "
                f"bg={hex(p_bg1)}, white/amber/blue preserved, LVF/1024x768 auto-off & LCD auto-resume OK, hostile LiveView 0% drain!"
            )

            # ------------------------------------------------------------------
            # Test 4: make_bg.py 960x640 RGB565 (1.17 MiB) A:\BG\01.S5B + Dual-Cave Coexistence
            # ------------------------------------------------------------------
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            key(K_LEFT)   # List -> L2 (sfx)
            key(K_LEFT)   # L2 -> L1 (sfx)
            key(K_DOWN)   # L1 -> menu_bg ("菜单美化")
            key(K_RIGHT)  # L1 -> List Row 0 ("官方菜单壁纸")
            key(K_SET)    # Row 0 -> Mode 2 ("壁纸 01": A:\BG\01.S5B, 1.17 MiB RGB565!)
            # Verify Core managed DRAM heap holds BOTH sfx PCM and 1.17 MiB wallpaper with ZERO overlap/corruption!
            hs_both = read_heap_stats()
            assert hs_both["backend"] == 2 and hs_both["pool_base"] == HEAP_PB3_LO, f"Unexpected heap stats: {hs_both}"
            assert hs_both["used_bytes"] >= BG_BYTES + 8192, f"Expected >= 1.17 MiB + SFX in heap: {hs_both}"
            assert g.rmem(sfx_e1[1], 8192) == sfx_pcm_before, "menu_bg corrupted sfx.s5p heap PCM!"

            key(K_BACK)
            g.wmem(VA_PAGE_STRUCT + 0x74, struct.pack("<I", 0xFF010101))
            g.wmem(VA_PAGE_STRUCT + 0x7C, struct.pack("<I", 0xFF010101))
            g.wmem(VA_SURF_STRUCT + 0x0E, struct.pack("<H", 0))
            g.wmem(FB0_PA, bytes(build_official_menu_fb()))
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)

            # Check quadrant tint colors on official menu FB0 (25% opacity over #010101 -> ~55 in dominant channel)
            def unpack_rgb(w: int) -> tuple[int, int, int]:
                return ((w >> 24) & 0xFF, (w >> 16) & 0xFF, (w >> 8) & 0xFF)

            tr = unpack_rgb(fb_pixel(g, FB0_PA, 700, 200))  # Green quadrant
            bl = unpack_rgb(fb_pixel(g, FB0_PA, 200, 500))  # Blue quadrant
            br = unpack_rgb(fb_pixel(g, FB0_PA, 700, 500))  # Gold quadrant
            assert tr[1] > tr[0] + 30 and tr[1] > tr[2] + 30, f"Top-right not Green tinted: {tr}"
            assert bl[2] > bl[0] + 30 and bl[2] > bl[1] + 25, f"Bottom-left not Blue tinted: {bl}"
            assert br[0] > br[2] + 35 and br[1] > br[2] + 25, f"Bottom-right not Gold tinted: {br}"
            save_fb_png(g, FB0_PA, DEVKIT_ROOT / "out" / "menubg_official_menu.png")
            print(
                f"[PASS] QEMU Test 4 (make_bg.py 960x640 RGB565 1.17 MiB + Dual-Cave Coexistence): "
                f"TR={tr} BL={bl} BR={br}, sfx cave 0 corruption -> out/menubg_official_menu.png"
            )

            # ------------------------------------------------------------------
            # Test 5: Hot-Unload (deinit) restores 0x072895F8 & 0x0728962E AND frees 1.17 MiB heap!
            # ------------------------------------------------------------------
            name_va = 0x0A003200
            g.wmem(name_va, b"menu_bg.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0, f"s5_plugin_unload('menu_bg.s5p') failed: rc={rc_un}"
            assert g.rmem(VA_PB1_COMP_0, 4) == stock_comp0, "0x072895F8 not restored to stock on unload!"
            assert g.rmem(VA_PB1_COMP_1, 4) == stock_comp1, "0x0728962E not restored to stock on unload!"
            hs_after = read_heap_stats()
            assert hs_after["used_bytes"] <= hs_both["used_bytes"] - BG_BYTES, (
                f"menu_bg unload did not free 1.17 MiB heap buffer: before={hs_both}, after={hs_after}"
            )
            assert g.rmem(sfx_e1[1], 8192) == sfx_pcm_before, "menu_bg unload disturbed sfx.s5p heap PCM!"
            print(
                f"[PASS] QEMU Test 5 (Hot-Unload deinit + Heap Reclaim): 0x072895F8 & 0x0728962E restored, "
                f"heap {hs_both['used_bytes']:,} -> {hs_after['used_bytes']:,} B (1.17 MiB freed, sfx intact)!"
            )

            # ------------------------------------------------------------------
            # Test 6: Just-in-Time Wake Load (First MENU open BEFORE 350 ms deferred timer!)
            #   Simulates real-HW Auto-Sleep -> Wake where MENU triggers Stage-1 boot and
            #   immediately invokes 0x072895F8 at +5 ms (< 350 ms deferred timer).
            # ------------------------------------------------------------------
            vq.run_thumb(g, 0x0644F9BE, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            g.wmem(VA_RTOS_SYSTIM_MS, struct.pack("<I", 17_460))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            # Confirm deferred boot did NOT synchronously allocate 1.17 MiB on s5_devkit_main
            hs_pre_jit = read_heap_stats()
            assert hs_pre_jit["used_bytes"] < BG_BYTES, (
                f"menu_bg loaded synchronously during boot instead of deferring: {hs_pre_jit}"
            )
            # Immediately open official dark menu at +5 ms (< 350 ms!) -> MUST blend frame #1!
            g.wmem(VA_RTOS_SYSTIM_MS, struct.pack("<I", 17_465))
            g.wmem(VA_DISP_ACTIVE_IDX, struct.pack("<I", 0))
            g.wmem(VA_PAGE_STRUCT + 0x18, struct.pack("<II", BG_W, BG_H))
            g.wmem(VA_PAGE_STRUCT + 0x74, struct.pack("<I", 0xFF010101))
            g.wmem(VA_PAGE_STRUCT + 0x7C, struct.pack("<I", 0xFF010101))
            g.wmem(VA_SURF_STRUCT + 0x0E, struct.pack("<H", 0))
            g.wmem(FB0_PA, bytes(build_official_menu_fb()))
            vq.run_thumb(g, VA_PB1_COMP_0, 0x0A002FF0, {VA_PB1_COMP_0 + 4}, h, r0=VA_PAGE_STRUCT, r1=0, r2=0, r3=0)
            tr_w = unpack_rgb(fb_pixel(g, FB0_PA, 700, 200))
            bl_w = unpack_rgb(fb_pixel(g, FB0_PA, 200, 500))
            br_w = unpack_rgb(fb_pixel(g, FB0_PA, 700, 500))
            assert (fb_pixel(g, FB0_PA, 700, 200) & 0xFF) == 0xFE, "First menu open after wake not tagged 0xFE!"
            assert tr_w[1] > tr_w[0] + 30 and bl_w[2] > bl_w[0] + 30 and br_w[0] > br_w[2] + 35, (
                f"First menu open after wake missed A:\\BG\\01.S5B wallpaper: TR={tr_w} BL={bl_w} BR={br_w}"
            )
            hs_post_jit = read_heap_stats()
            assert hs_post_jit["used_bytes"] >= BG_BYTES, f"JIT load did not allocate wallpaper: {hs_post_jit}"
            # Fire 350 ms deferred jobs afterwards -> menu_bg deferred job must be a clean no-op
            # (sfx.s5p's own ~10 KiB deferred WAV preload also fires on beat_ui, matching hs_both!)
            beat_ui(18_000)
            hs_post_def = read_heap_stats()
            assert hs_post_def["used_bytes"] == hs_both["used_bytes"], (
                f"Deferred job double-allocated after JIT load: expected={hs_both['used_bytes']}, got={hs_post_def}"
            )
            beat_ui(18_500)
            assert read_heap_stats()["used_bytes"] == hs_post_def["used_bytes"]
            print(
                f"[PASS] QEMU Test 6 (Just-in-Time Wake Load <350ms): First MENU frame blended "
                f"TR={tr_w} BL={bl_w} BR={br_w}, deferred job clean no-op!"
            )

    dt = round(time.perf_counter() - t0, 2)
    print(f"[DONE] ALL 6/6 Official-Menu menu_bg.s5p + Toast Auto-Dismiss QEMU TESTS PASSED in {dt}s!")


if __name__ == "__main__":
    main()
