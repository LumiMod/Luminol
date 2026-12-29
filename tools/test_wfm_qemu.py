#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for Hardware Waveform & Vectorscope (wfm.s5p).

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + wfm.s5p against real stock
MC801 V2.90 03_program.bin + 05_postboot1.bin + 07_postboot3.bin:

  1. Boot wfm.s5p & Default Stock Passthrough:
     - Verifies compact arena (< 8 KiB), trace='W', 0x0727BEC2 BL hook installed
       (0 raw SMC patches to 0x0733E5C8), and mode=OFF forwards cleanly to stock
       0x0733E5C8 with zero AVIO_SetWfm overrides.
  2. Luminol UI Waveform Mode + Real AVIO_SetWfm + Exterior OpenVG Graticule:
     - Opens Luminol ("波形图"), sets mode=亮度波形图 (Medium, BR), closes panel
       (scheduling async single-file KV flush), and invokes real 0x0727BEC2 in Video Live View
       on Rear LCD (960x640).
     - Verifies stock 0x0733E5C8 is bypassed, AVIO_SetWfm(1, 448, 384, 488, 198)
       is called once (deduplicated on repeat frames, auto-heals if 0x08A9D564
       drifts back to 0), AND exterior OpenVG graticule draws perimeter + 50% IRE
       ticks with 0 interior pixels obscured and 0 OpenVG state leaks.
  3. Context Gating (Photo Standby, Active Movie REC, Stock Menu, Playback, All-Modes):
     - Verifies auto-hide (AVIO_SetWfm(0,0,0,0,0) + 0 HUD pixels) in Photo standby,
       Stock Menu, Playback, and Luminol Panel; instant re-enable on active Movie REC
       (0x0B3939D8=1) even on Photo dial; and "拍照+视频常显" shows in Photo standby.
  4. Vectorscope LCD vs EVF Aspect Adaptation + All Sizes & Corners:
     - Switches to Vectorscope: verifies Medium 264x198 @ (672, 384) on Rear LCD
       vs Panasonic's exact circular 264x264 @ (736, 400) on EVF (0x08A9D664=1),
       Large 396x264 @ TL (24, 58) LCD / (24, 104) EVF, and Vectorscope crosshair HUD.
  5. Single-File Staged Async KV Persistence + DevLink Hot-Unload & Warm-Reboot dram_sleep:
     - Verifies s5_plugin_unload("wfm.s5p") restores 0x0727BEC2 byte-for-byte to
       stock BL 0x0733E5C8 (c2 f0 81 fb), and warm-reboot dram_sleep (0x0644F9BE)
       cleanly tears down without RTOS IPC and auto-restores persisted KV settings.
  6. Opacity-Only Pulse (AVIO_SetWfm 5-Param Dedup Bypass) & WFM_MODE_OFF Passthrough:
     - Verifies opacity change while hw_cur_type == eff_type pulses AVIO_SetWfm(0,0,0,0,0)
       before re-setting, real 0x0678D93E applies 50% cfg[0x20], and WFM_MODE_OFF passes
       through stock 75% (0x4B) untouched.
  7. HDMI / 1024x768 Surface Rect Alignment:
     - Verifies OpenVG graticule reuses the exact dispatched LCD HW rect (448,384,488,198)
       on a 1024x768 surface when VA_DISP_INFO_TYPE == 0 (zero misalignment).
  8. Cold-Boot PB1 Lazy-Load Self-Heal & Zero Empty Cyan Box:
     - Boots with 05_postboot1 absent and persisted KV WFM=ON: verifies 0 HUD draws while
       unhooked, automatic self-heal when PB1 lands, 0 HUD draws while s_hw_active == 0,
       and full activation once 0x0727BEC2 runs.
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
VA_AVIO_SET_WFM      = 0x0678DA82
VA_AVIO_WFM_HELPER   = 0x0678D93E
VA_WFM_SET_CFG       = 0x0658BE58
VA_VSC_SET_CFG       = 0x0658C04A
VA_AVIO_WFM_STATE    = 0x08A9D560
VA_DISP_INFO_TYPE    = 0x08A9D664
VA_VA_MODE_U8        = 0x08AA0CA7
VA_PB1_WFM_CALLSITE  = 0x0727BEC2
VA_PB1_WFM_STUB      = 0x0733E5C8
VA_PB1_WFM_DISPATCH  = 0x07300CC8
VA_OSD_STATE_BASE    = 0x0B392E90
VA_OSD_SCREEN_ID     = 0x0B392E98
VA_OSD_MOVIE_REC     = 0x0B3939D8
VA_OSD_VIDEO_MODE_U8 = 0x0B397588

K_LEFT   = 0x00000001
K_RIGHT  = 0x00000002
K_UP     = 0x00000004
K_DOWN   = 0x00000008
K_CENTER = 0x00000010
K_BACK   = 0x00000020


def set_camera_state(
    g: vq.GDB,
    *,
    va_mode: int = 1,
    screen_id: int = 0x1001,
    menu_open: int = 0,
    dialog_open: int = 0,
    blackout: int = 0,
    video_mode: bool = True,
    movie_rec: bool = False,
    is_evf: bool = False,
) -> None:
    g.wmem(VA_VA_MODE_U8, bytes([va_mode]))
    osd = bytearray(0x48)
    osd[0] = menu_open & 0xFF
    struct.pack_into("<H", osd, 4, dialog_open & 0xFFFF)
    struct.pack_into("<H", osd, 8, screen_id & 0xFFFF)
    osd[0x43] = blackout & 0xFF
    g.wmem(VA_OSD_STATE_BASE, bytes(osd))
    g.wmem(VA_OSD_VIDEO_MODE_U8, bytes([0x04 if video_mode else 0x00]))
    g.wmem(VA_OSD_MOVIE_REC, bytes([1 if movie_rec else 0]))
    g.wmem(VA_DISP_INFO_TYPE, struct.pack("<I", 1 if is_evf else 0))


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for wfm.s5p (Waveform & Vectorscope)")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    wfm_bin = args.mods_dir / "wfm.s5p"
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1

    with tempfile.TemporaryDirectory(prefix="s5-wfm-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        pb1_bytes = (unpack_dir / "05_postboot1.bin").read_bytes()
        stock_wfm_bl = pb1_bytes[VA_PB1_WFM_CALLSITE - 0x07267000 : VA_PB1_WFM_CALLSITE - 0x07267000 + 4]
        stock_wfm_stub = pb1_bytes[VA_PB1_WFM_STUB - 0x07267000 : VA_PB1_WFM_STUB - 0x07267000 + 4]
        stock_wfm_disp = pb1_bytes[VA_PB1_WFM_DISPATCH - 0x07267000 : VA_PB1_WFM_DISPATCH - 0x07267000 + 4]
        assert stock_wfm_bl == bytes([0xC2, 0xF0, 0x81, 0xFB]), f"Unexpected stock BL: {stock_wfm_bl.hex()}"

        loads = [
            (unpack_dir / "03_program.bin",   0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        sd = {
            "A:\\S5_DK.BIN":      mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"wfm.s5p\n",
            "A:\\MODS\\wfm.s5p":  wfm_bin.read_bytes(),
        }

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_wfm") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            # Clear AVIO WFM state & initialize clean Video Live View on Rear LCD
            g.wmem(VA_AVIO_WFM_STATE, b"\x00" * 24)
            set_camera_state(g, video_mode=True, movie_rec=False, is_evf=False)

            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, canvas = vq.make_hle(sd, vg)

            avio_log: list[tuple[int, int, int, int, int]] = []
            cfg_opa_log: list[tuple[str, int]] = []
            stock_wfm_stub_hits = [0]

            def hle_avio_set_wfm(gdb: vq.GDB) -> None:
                t = gdb.rreg(0)
                hp = gdb.rreg(1)
                vp_y = gdb.rreg(2)
                hs = gdb.rreg(3)
                vs = struct.unpack("<I", gdb.rmem(gdb.rreg(13), 4))[0]
                avio_log.append((t, hp, vp_y, hs, vs))
                # Mirror real Panasonic AVIO_SetWfm state update at 0x08A9D560+4..+0x14
                gdb.wmem(VA_AVIO_WFM_STATE + 4, struct.pack("<5I", t, hp, vp_y, hs, vs))

            def hle_stock_wfm_stub(gdb: vq.GDB) -> None:
                stock_wfm_stub_hits[0] += 1
                # Mirror stock S5 behavior: forces AVIO WFM type=0
                gdb.wmem(VA_AVIO_WFM_STATE + 4, struct.pack("<5I", 0, 0, 0, 0, 0))

            def hle_wfm_set_cfg(gdb: vq.GDB) -> None:
                cfg_ptr = gdb.rreg(1)
                if gdb.rmem(cfg_ptr, 1)[0] != 0:
                    cfg_opa_log.append(("WFM", gdb.rmem(cfg_ptr + 0x20, 1)[0]))
                gdb.wreg(0, 0)

            def hle_vsc_set_cfg(gdb: vq.GDB) -> None:
                cfg_ptr = gdb.rreg(1)
                if gdb.rmem(cfg_ptr, 1)[0] != 0:
                    cfg_opa_log.append(("VSC", gdb.rmem(cfg_ptr + 0x20, 1)[0]))
                gdb.wreg(0, 0)

            h[VA_AVIO_SET_WFM] = hle_avio_set_wfm
            h[VA_PB1_WFM_STUB] = hle_stock_wfm_stub
            h[VA_WFM_SET_CFG]  = hle_wfm_set_cfg
            h[VA_VSC_SET_CFG]  = hle_vsc_set_cfg

            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, VA_PB1_WFM_CALLSITE + 4]:
                g.bp(a)

            def key(b0: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            def tick_osd_wfm() -> None:
                vq.run_thumb(g, VA_PB1_WFM_CALLSITE, 0x0A002FF0, {VA_PB1_WFM_CALLSITE + 4}, h)

            def render_hud() -> None:
                canvas.fb[:, :, :] = (0.0, 0.0, 0.0, 1.0)
                canvas.path_draws = 0
                vg_pre = canvas.snapshot_vg_state()
                vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak in WFM HUD!"

            def count_nonblack(x0: int, y0: int, x1: int, y1: int) -> int:
                roi = canvas.fb[y0:y1, x0:x1, :3]
                return int((roi.max(axis=2) > 0.01).sum())

            # ------------------------------------------------------------------
            # Test 1: Boot wfm.s5p & verify default OFF forwards to stock 0x0733E5C8
            # ------------------------------------------------------------------
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["trace"] == "W", f"Boot failed: {led}"
            rec = led["records"][0]
            arena_sz = rec["payload_size"] + rec["bss_size"]
            assert arena_sz < 8192, f"wfm arena too large: {arena_sz} B"
            assert g.rmem(VA_PB1_WFM_CALLSITE, 4) != stock_wfm_bl, "0x0727BEC2 BL hook not installed!"
            assert g.rmem(VA_PB1_WFM_STUB, 4) == stock_wfm_stub, "0x0733E5C8 must NOT be raw-SMC patched!"

            tick_osd_wfm()
            assert stock_wfm_stub_hits[0] == 1 and len(avio_log) == 0, (
                f"Mode OFF must pass through to stock 0x0733E5C8 (hits={stock_wfm_stub_hits[0]}, avio={avio_log})"
            )
            print(f"[PASS] QEMU Test 1 (Boot wfm.s5p): trace='W', arena={arena_sz} B, 0x0727BEC2 hooked, 0x0733E5C8 untouched, OFF passthrough OK")

            # ------------------------------------------------------------------
            # Test 2: Enable Waveform (Medium BR) via Luminol UI + Exterior Graticule
            # ------------------------------------------------------------------
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)  # Open Luminol (Row 0: 示波器模式)
            key(0)
            key(K_CENTER)  # Row 0: 关闭 -> 亮度波形图 (1)
            key(0)
            # While Luminol panel is still open, render the "波形图" menu page (0 OpenVG leaks)
            # AND verify 0x0727BEC2 keeps hardware WFM hidden (type=0)!
            render_hud()
            assert canvas.path_draws > 0 and canvas.fdl_draws > 0, "Luminol '波形图' menu failed to render!"
            avio_log.clear()
            stock_wfm_stub_hits[0] = 0
            tick_osd_wfm()
            assert stock_wfm_stub_hits[0] == 0, "Stock 0x0733E5C8 must stay bypassed while WFM enabled!"
            assert avio_log == [(0, 0, 0, 0, 0)], f"Expected hidden WFM while panel open, got {avio_log}"

            # Close Luminol panel (schedules async single-file KV flush!)
            key(K_BACK)

            avio_log.clear()
            tick_osd_wfm()
            assert avio_log == [(1, 448, 384, 488, 198)], f"Unexpected LCD Medium BR WFM args: {avio_log}"
            # Repeat OSD frame with unchanged state -> 0 redundant AVIO_SetWfm calls!
            tick_osd_wfm()
            assert len(avio_log) == 1, f"Duplicate AVIO_SetWfm call on unchanged state: {avio_log}"
            # External HW state drift -> auto self-heal!
            g.wmem(VA_AVIO_WFM_STATE + 4, struct.pack("<I", 0))
            tick_osd_wfm()
            assert len(avio_log) == 2 and avio_log[-1] == (1, 448, 384, 488, 198), f"Self-heal failed: {avio_log}"

            # Verify exterior graticule HUD: border & 50% IRE ticks drawn, interior 100% transparent (0 px)!
            render_hud()
            assert canvas.path_draws == 10, f"Expected 10 graticule rects for WFM, got {canvas.path_draws}"
            border_px = count_nonblack(447, 383, 937, 384)
            ire50_px = count_nonblack(448, 483, 456, 484)
            interior_px = count_nonblack(448 + 9, 384 + 1, 936 - 9, 582 - 1)
            assert border_px > 400, f"Top 1px graticule border missing (px={border_px})"
            assert ire50_px >= 6, f"50% IRE edge tick missing (px={ire50_px})"
            assert interior_px == 0, f"Graticule leaked {interior_px} px into hardware WFM interior!"
            print("[PASS] QEMU Test 2 (Waveform Medium BR + Graticule): AVIO_SetWfm(1,448,384,488,198), dedup+self-heal OK, 0 interior HUD px!")

            # ------------------------------------------------------------------
            # Test 3: Context Gating (Photo Standby, Active REC, Menu, Playback, All-Modes)
            # ------------------------------------------------------------------
            # 3A: Photo standby -> auto-hide HW WFM & HUD
            avio_log.clear()
            set_camera_state(g, video_mode=False, movie_rec=False, is_evf=False)
            tick_osd_wfm()
            assert avio_log == [(0, 0, 0, 0, 0)], f"Photo standby must hide WFM, got {avio_log}"
            render_hud()
            assert canvas.path_draws == 0, f"Photo standby must hide graticule HUD, got {canvas.path_draws}"

            # 3B: Active Movie Recording from Photo dial -> auto-show!
            avio_log.clear()
            set_camera_state(g, video_mode=False, movie_rec=True, is_evf=False)
            tick_osd_wfm()
            assert avio_log == [(1, 448, 384, 488, 198)], f"Movie REC must show WFM, got {avio_log}"

            # 3C: Stock Menu open -> auto-hide!
            avio_log.clear()
            set_camera_state(g, video_mode=True, menu_open=1)
            tick_osd_wfm()
            assert avio_log == [(0, 0, 0, 0, 0)], f"Stock Menu must hide WFM, got {avio_log}"

            # 3D: Playback screen (0x3001 / va_mode=2) -> stays OFF!
            avio_log.clear()
            set_camera_state(g, va_mode=2, screen_id=0x3001, video_mode=True)
            tick_osd_wfm()
            assert len(avio_log) == 0, f"Playback must keep WFM off, got {avio_log}"

            # 3E: Switch Row 3 (生效场景) to 1 (拍照+视频常显) -> Photo standby now shows WFM!
            set_camera_state(g, video_mode=False, movie_rec=False, is_evf=False)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            for _ in range(3):
                key(K_DOWN)
                key(0)
            key(K_CENTER)  # Row 3: 仅视频/录影 -> 拍照+视频常显 (1)
            key(0)
            key(K_BACK)

            avio_log.clear()
            tick_osd_wfm()
            assert avio_log == [(1, 448, 384, 488, 198)], f"All-modes gate must show WFM in Photo LV, got {avio_log}"
            print("[PASS] QEMU Test 3 (Context Gating): Photo auto-hide, Movie REC override, Stock Menu/Playback hide, All-Modes OK")

            # ------------------------------------------------------------------
            # Test 4: Vectorscope LCD vs EVF Circular Ratio + Large TL + Crosshair HUD
            # ------------------------------------------------------------------
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            key(K_CENTER)  # Row 0: 亮度波形图 (1) -> 矢量示波器 (2)
            key(0)
            key(K_BACK)

            # 4A: Medium Vectorscope on Rear LCD (960x640) -> 264x198 @ (672, 384)
            avio_log.clear()
            set_camera_state(g, video_mode=True, is_evf=False)
            tick_osd_wfm()
            assert avio_log == [(2, 672, 384, 264, 198)], f"LCD Medium VSC mismatch: {avio_log}"

            # 4B: Medium Vectorscope on EVF (1024x768, 0x08A9D664=1) -> exact circular 264x264 @ (736, 400)
            avio_log.clear()
            set_camera_state(g, video_mode=True, is_evf=True)
            tick_osd_wfm()
            assert avio_log == [(2, 736, 400, 264, 264)], f"EVF Medium VSC mismatch: {avio_log}"

            # 4C: Switch Size -> Large (2) & Corner -> TL (3)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # Row 1: 中 (1) -> 大 (2)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # Row 2: BR (0) -> BL (1)
            key(K_CENTER); key(0)  # BL (1) -> TR (2)
            key(K_CENTER); key(0)  # TR (2) -> TL (3)
            key(K_BACK)

            avio_log.clear()
            set_camera_state(g, video_mode=True, is_evf=False)
            tick_osd_wfm()
            assert avio_log == [(2, 24, 58, 396, 264)], f"LCD Large TL VSC mismatch: {avio_log}"

            render_hud()
            assert canvas.path_draws == 8, f"Expected 8 crosshair+border rects for VSC, got {canvas.path_draws}"
            vsc_interior_px = count_nonblack(24 + 9, 58 + 9, 24 + 396 - 9, 58 + 264 - 9)
            assert vsc_interior_px == 0, f"VSC graticule leaked {vsc_interior_px} px into interior!"

            avio_log.clear()
            set_camera_state(g, video_mode=True, is_evf=True)
            tick_osd_wfm()
            assert avio_log == [(2, 24, 104, 396, 264)], f"EVF Large TL VSC mismatch: {avio_log}"
            print("[PASS] QEMU Test 4 (Vectorscope LCD/EVF + Large TL + Crosshair): LCD 264x198 / EVF 264x264 / TL 396x264 OK")

            # ------------------------------------------------------------------
            # Test 5: KV Persistence + Hot-Unload deinit + Warm-Reboot dram_sleep
            # ------------------------------------------------------------------
            g.bp(0x06475E66)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert "A:\\S5_UD_A.BIN" in sd and len(sd["A:\\S5_UD_A.BIN"]) >= 32, "Unified KV A:\\S5_UD_A.BIN not saved!"

            # 5A: DevLink Hot-Unload restores 0x0727BEC2 byte-for-byte to stock
            name_va = SCRATCH + 0x300
            g.wmem(name_va, b"wfm.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0, f"s5_plugin_unload('wfm.s5p') failed: rc={rc_un}"
            assert g.rmem(VA_PB1_WFM_CALLSITE, 4) == stock_wfm_bl, "0x0727BEC2 not restored on hot-unload!"
            assert g.rmem(VA_PB1_WFM_STUB, 4) == stock_wfm_stub, "0x0733E5C8 modified unexpectedly!"

            # 5B: Warm-reboot via dram_sleep (0x0644F9BE) -> Boot #2 auto-restores persisted KV (VSC Large TL)!
            vq.run_thumb(g, 0x0644F9BE, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert g.rmem(VA_PB1_WFM_CALLSITE, 4) == stock_wfm_bl, "0x0727BEC2 not stock after dram_sleep!"

            # Boot #2: trigger Stage-1 load again (DRAM retained, persisted KV on SD)
            g.wmem(VA_AVIO_WFM_STATE, b"\x00" * 24)
            set_camera_state(g, video_mode=True, is_evf=False)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led2 = vq.read_ledger(g, ledger_addr)
            assert led2["loaded_count"] == 1 and led2["trace"] == "W", f"Warm-reboot reload failed: {led2}"

            avio_log.clear()
            tick_osd_wfm()
            assert avio_log == [(2, 24, 58, 396, 264)], f"KV persisted VSC Large TL not restored after warm-reboot: {avio_log}"
            print("[PASS] QEMU Test 5 (KV Persist + Hot-Unload + dram_sleep): 0x0727BEC2 stock restored, KV restored VSC Large TL!")

            # ------------------------------------------------------------------
            # Test 6: Opacity-Only Pulse (AVIO_SetWfm Dedup Bypass) + WFM_MODE_OFF Passthrough
            # ------------------------------------------------------------------
            # Currently VSC Large TL is active: (2, 24, 58, 396, 264) and VA_AVIO_WFM_STATE+4 == 2.
            # Change ONLY Row 5 (硬件透明度: 75% -> 100% -> 50%) without ticking OSD while panel open
            # so hw_cur_type stays == 2; next tick_osd_wfm() MUST pulse (0,0,0,0,0) before (2,24,58,396,264)!
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            for _ in range(5):
                key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # 75% -> 100%
            key(K_CENTER); key(0)  # 100% -> 50%
            key(K_BACK)

            avio_log.clear()
            tick_osd_wfm()
            assert avio_log == [(0, 0, 0, 0, 0), (2, 24, 58, 396, 264)], (
                f"Opacity-only update while hw_cur_type==eff_type must pulse type=0 first! got {avio_log}"
            )

            # Verify real stock 0x0678D93E applies 50% cfg[0x20] while WFM/VSC is ON
            cfg_opa_log.clear()
            sp0 = 0x0A002FE0
            g.wmem(sp0, struct.pack("<I", 264))
            vq.run_thumb(g, VA_AVIO_WFM_HELPER, sp0, {RET_TRAP}, h, r0=1, r1=24, r2=58, r3=396, lr=RET_TRAP)
            g.wmem(sp0, struct.pack("<I", 264))
            vq.run_thumb(g, VA_AVIO_WFM_HELPER, sp0, {RET_TRAP}, h, r0=2, r1=24, r2=58, r3=396, lr=RET_TRAP)
            assert cfg_opa_log == [("WFM", 50), ("VSC", 50)], f"Expected 50% cfg[0x20] when active, got {cfg_opa_log}"

            # ------------------------------------------------------------------
            # Test 7: HDMI / 1024x768 Surface Rect Alignment (Reuses Dispatched HW Rect)
            # ------------------------------------------------------------------
            # Switch mode -> Waveform Medium BR (LCD HW rect = 448, 384, 488, 198), VA_DISP_INFO_TYPE=0
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(0)
            key(K_CENTER); key(0)  # Row 0: VSC (2) -> OFF (0)
            # Verify WFM_MODE_OFF passes through stock 75% (0x4B) untouched even with s_opacity==50%!
            cfg_opa_log.clear()
            g.wmem(sp0, struct.pack("<I", 198))
            vq.run_thumb(g, VA_AVIO_WFM_HELPER, sp0, {RET_TRAP}, h, r0=1, r1=448, r2=384, r3=488, lr=RET_TRAP)
            g.wmem(sp0, struct.pack("<I", 198))
            vq.run_thumb(g, VA_AVIO_WFM_HELPER, sp0, {RET_TRAP}, h, r0=2, r1=672, r2=384, r3=264, lr=RET_TRAP)
            assert cfg_opa_log == [("WFM", 75), ("VSC", 75)], (
                f"WFM_MODE_OFF must pass through stock 75% opacity untouched! got {cfg_opa_log}"
            )
            key(K_CENTER); key(0)  # Row 0: OFF (0) -> WFM (1)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # Row 1: Large (2) -> Small (0)
            key(K_CENTER); key(0)  # Small (0) -> Medium (1)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # Row 2: TL (3) -> BR (0)
            key(K_BACK)
            g.bp(0x06475E66)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)

            set_camera_state(g, video_mode=True, is_evf=False)
            avio_log.clear()
            tick_osd_wfm()
            assert avio_log == [(1, 448, 384, 488, 198)], f"Expected LCD WFM Med BR, got {avio_log}"

            # Now render on a 1024x768 HDMI surface while VA_DISP_INFO_TYPE == 0 (LCD HW rect!)
            hdmi_canvas = vq.OpenVGCanvas(1024, 768)
            h_hdmi, _, _ = vq.make_hle(sd, hdmi_canvas)
            h_hdmi[VA_AVIO_SET_WFM] = hle_avio_set_wfm
            h_hdmi[VA_PB1_WFM_STUB] = hle_stock_wfm_stub
            h_hdmi[VA_WFM_SET_CFG]  = hle_wfm_set_cfg
            h_hdmi[VA_VSC_SET_CFG]  = hle_vsc_set_cfg
            hdmi_canvas.fb[:, :, :] = (0.0, 0.0, 0.0, 1.0)
            hdmi_canvas.path_draws = 0
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h_hdmi, r0=1, r1=2, lr=RET_TRAP)
            assert hdmi_canvas.path_draws == 10, f"HDMI 1024x768 graticule draws={hdmi_canvas.path_draws}"
            hw_top_px = int((hdmi_canvas.fb[383:384, 447:937, :3].max(axis=2) > 0.01).sum())
            wrong_evf_top_px = int((hdmi_canvas.fb[455:456, 511:920, :3].max(axis=2) > 0.01).sum())
            assert hw_top_px > 400, f"HDMI graticule not aligned to dispatched HW rect (px={hw_top_px})"
            assert wrong_evf_top_px == 0, f"HDMI graticule wrongly shifted to EVF rect (px={wrong_evf_top_px})"
            print("[PASS] QEMU Test 6 & 7 (Opacity-Only 0-Pulse + OFF Passthrough + HDMI 1024x768 Rect Alignment): OK!")

            # ------------------------------------------------------------------
            # Test 8: Cold-Boot PB1 Lazy-Load Self-Heal + Zero Empty Cyan Box
            # ------------------------------------------------------------------
            # Sleep cleanly, then wipe 05_postboot1 anchors to simulate cold boot before PB1 DMA lands!
            avio_log.clear()
            vq.run_thumb(g, 0x0644F9BE, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(avio_log) == 0, f"dram_sleep must NOT invoke AVIO_SetWfm IPC, got {avio_log}"
            assert g.rmem(VA_PB1_WFM_CALLSITE, 4) == stock_wfm_bl, "0x0727BEC2 not restored after active dram_sleep!"

            g.wmem(VA_PB1_WFM_CALLSITE, b"\x00\x00\x00\x00")
            g.wmem(VA_PB1_WFM_STUB,     b"\x00\x00\x00\x00")
            g.wmem(VA_PB1_WFM_DISPATCH, b"\x00\x00\x00\x00")
            g.wmem(VA_AVIO_WFM_STATE,   b"\x00" * 24)
            set_camera_state(g, video_mode=True, is_evf=False)

            # Boot #3 with PB1 absent and persisted KV WFM=Waveform ON:
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led3 = vq.read_ledger(g, ledger_addr)
            assert led3["loaded_count"] == 1 and led3["trace"] == "W", f"PB1-absent boot failed: {led3}"
            assert g.rmem(VA_PB1_WFM_CALLSITE, 4) == b"\x00\x00\x00\x00", "Must NOT hook zeroed PB1 callsite!"

            # Cold-boot render before PB1 lands -> MUST draw 0 px (NO empty cyan border box!)
            render_hud()
            assert canvas.path_draws == 0, f"Empty cyan box leaked while PB1 unhooked! draws={canvas.path_draws}"

            # Now simulate Panasonic DMA-loading 05_postboot1.bin into 0x07267000:
            g.wmem(VA_PB1_WFM_CALLSITE, stock_wfm_bl)
            g.wmem(VA_PB1_WFM_STUB,     stock_wfm_stub)
            g.wmem(VA_PB1_WFM_DISPATCH, stock_wfm_disp)

            # Next uiTSK heartbeat tick MUST self-heal 0x0727BEC2 hook (outside OpenVG render pass!),
            # and render_hud() MUST STILL draw 0 px while s_hw_active==0!
            g.bp(0x06475E66)
            g.wmem(0x08AB6394, struct.pack("<I", 2000))
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            g.wmem(0x08AB6394, struct.pack("<I", 2300))
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            render_hud()
            assert g.rmem(VA_PB1_WFM_CALLSITE, 4) != stock_wfm_bl, "PB1 lazy-load self-heal did NOT hook 0x0727BEC2!"
            assert canvas.path_draws == 0, f"Empty cyan box leaked while s_hw_active==0! draws={canvas.path_draws}"

            # Once OSD update runs 0x0727BEC2, HW activates and graticule renders cleanly!
            avio_log.clear()
            tick_osd_wfm()
            assert avio_log == [(1, 448, 384, 488, 198)], f"Self-healed PB1 hook did not activate WFM: {avio_log}"
            render_hud()
            assert canvas.path_draws == 10, f"Expected 10 graticule draws after self-heal activation, got {canvas.path_draws}"

            # Final dram_sleep cleanup verification
            avio_log.clear()
            vq.run_thumb(g, 0x0644F9BE, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(avio_log) == 0, f"Final dram_sleep invoked AVIO_SetWfm: {avio_log}"
            assert g.rmem(VA_PB1_WFM_CALLSITE, 4) == stock_wfm_bl, "0x0727BEC2 not restored after self-healed dram_sleep!"
            print("[PASS] QEMU Test 8 (PB1 Lazy-Load Self-Heal + Zero Empty Cyan Box): 0 px unhooked/inactive -> auto-hook -> active OK!")

    print(f"[DONE] ALL 8/8 Waveform & Vectorscope (wfm.s5p) QEMU TESTS PASSED in {time.perf_counter() - t0:.1f}s")


if __name__ == "__main__":
    main()
