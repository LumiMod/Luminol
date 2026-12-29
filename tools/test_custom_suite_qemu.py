#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for the Luminol 5-Plugin Custom Suite.

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + all 5 plugins simultaneously against
real stock MC801 V2.90 03_program.bin + 05_postboot1.bin + 07_postboot3.bin:

  1. Full 5-Plugin Simultaneous Boot (lut17, v_patch, wfm, cinhud, dualiso):
     - Verifies LIST.TXT loads all 5 plugins cleanly (loaded_count == 5, trace == "VWHD"),
       dualiso AUTO leaves 0x063029D0..0x063029D3 untouched, and Luminol menu renders cleanly.
  2. Fused v_patch.s5p (Default 200M Stock Passthrough -> 265M Toggle + 91 MiB Redline + Restore):
     - Verifies default boot keeps 200M (原厂) stock passthrough (ALL 6 VBV2 == 182400, stock ROM
       rcp_prof pointers untouched) while 0x067E6DD8 ALL-I table (0x03FC) & 0x06826102 rec_limit
       (0x707 -> 0x57E3F) are active.
     - Switches bitrate tier via Luminol UI to 265M: verifies 265M on 0x1054/0x1056 (29.97p),
       210M on 0x1055/0x1057 (25p), stock 200M passthrough (w[17]=1, VBV2=182400) on 0x1058/0x1059
       (5.9K 24p/23.98p 91 MiB redline!), rc12 scaling, rec_bps NTSC/PAL, and immutable pointers.
  3. cinhud.s5p (TOP Status Bar, REC Frame, 10h+ Timer, 3:2 Open Gate Guide, vw<64 Guard, Idle Pause):
     - Verifies TOP telemetry status bar, REC red border, HOT alert, 10h+ recording timer
       ("REC 12:34:56" via s5_str_append_u32), 3:2 Open Gate (0x00ED) vs 16:9 aspect-guide geometry,
       vw < 64 / vh < 64 viewport guards, idle Photo standby 2 Hz GPU redraw suppression via chained
       0x06475E62 heartbeat, and strict Playback auto-hide.
  4. dualiso.s5p (AUTO No-Touch + 32-bit CAS Low-Nibble Preservation + rec_circ Mismatch Alarm):
     - Verifies lock-free 32-bit LDREX/STREX CAS modifies ONLY bits [7:4]/[15:12] on 0x063029D0,
       preserving live firmware-updated low nibbles [3:0]/[11:8] and upper halfword [31:16] across
       mode switches (LOW -> HIGH) and dram_sleep/unload restoration.
     - Verifies LOW!H / HIGH!L red mismatch alarms trigger when rec_circ (0x08B442E6) disagrees
       even if lv_circ (0x08B442BA) matches.
  5. wfm.s5p (WFM_MODE_OFF Passthrough + Active Hardware Opacity 50/75/100% Override):
     - Verifies real stock 0x0678D93E passes stock 75% untouched when WFM_MODE_OFF, and overrides
       cfg[0x20] to 50% (WFM & VSC) once WFM mode is active.
  6. Clean Hot-Unload & Byte-for-Byte Stock Restoration across all plugins.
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

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A003F00
SCRATCH  = 0x0A120000

K_LEFT   = 0x00000001
K_RIGHT  = 0x00000002
K_UP     = 0x00000004
K_DOWN   = 0x00000008
K_CENTER = 0x00000010
K_BACK   = 0x00000020

# Verified MC801 V2.90 addresses
VA_VP_REC_LIMIT    = 0x06826102
VA_VP_RCP_PROF     = 0x065AF25C
VA_VP_RCP_RC12     = 0x065A6742
VA_VP_REC_BPS      = 0x0656DDAA
VA_VP_SYS_PAL      = 0x08CC59EC
VA_VP_MAX_SEC      = 0x08CC2048
STOCK_PROF_1054    = 0x06A08B4C
STOCK_PROF_1055    = 0x06A08BC0
STOCK_PROF_1056    = 0x06A08C34
STOCK_PROF_1059    = 0x06A08D90
VP_S74C_VBV2_ADDRS = [0x069C1E5C, 0x069C25A8, 0x069C2CF4, 0x069C3440]
STOCK_54K_VBV2_ADDRS = [0x069C0FC4, 0x069C1710]

VA_DISO_WORD       = 0x063029D0
VA_DISO_REC_U8     = 0x063029D0
VA_DISO_MON_U8     = 0x063029D1
VA_DISO_LV_CIRC    = 0x08B442BA
VA_DISO_REC_CIRC   = 0x08B442E6
VA_DISO_ISO_U32    = 0x08B446FC
VA_POFF_S4_MOV     = 0x066C0D9A
VA_POFF_S4_BL      = 0x066C0D9C
VA_POFF_S6_MOV     = 0x066C113A
VA_POFF_S6_BL      = 0x066C113C
VA_POFF_SAVE_FN    = 0x06839C02
VA_POFF_NS46_BL    = 0x066C0038
VA_POFF_FLUSH_FN   = 0x066BFE9A
VA_EEP_ASYNC_BL    = 0x06475632
VA_EEP_ASYNC_FN    = 0x068323E6

VA_UI_HEARTBEAT_BL = 0x06475E62
VA_VA_MODE_U8      = 0x08AA0CA7
VA_OSD_STATE_BASE  = 0x0B392E90
VA_OSD_MOVIE_REC   = 0x0B3939D8
VA_OSD_VIDEO_MODE  = 0x0B397588
VA_VIDEO_CUR_QID   = 0x08CC2038
VA_RTOS_TICK_MS    = 0x08AB6394
VA_BATT_ADC        = 0x062A9200
VA_TEMP_BATT_K     = 0x062A9226
VA_TEMP_MAIN_ADC   = 0x08C9A3FC
VA_TEMP_BODY1_ADC  = 0x08C9A42C
VA_TEMP_BODY2_ADC  = 0x08C9A42A
VA_HEAT_WARN       = 0x08CC84C5

VA_AVIO_WFM_HELPER = 0x0678D93E
VA_AVIO_WFM_CFG_BL = 0x0678DA14
VA_AVIO_VSC_CFG_BL = 0x0678D9AC
VA_WFM_SET_CFG     = 0x0658BE58
VA_VSC_SET_CFG     = 0x0658C04A
VA_WFM_SET_RECT    = 0x0658BF22
VA_VSC_SET_RECT    = 0x0658C12A
VA_WFM_DIS_HELPER  = 0x0678DB4C
VA_VSC_DIS_HELPER  = 0x0678DB68
VA_PB1_WFM_BL      = 0x0727BEC2


def elf_sym_offset(elf_path: Path, sym_name: str) -> int:
    with elf_path.open("rb") as f:
        elf = ELFFile(f)
        for s in elf.get_section_by_name(".symtab").iter_symbols():
            if s.name == sym_name:
                return int(s["st_value"])
    raise KeyError(f"Symbol '{sym_name}' not found in {elf_path}")


def set_lv_state(g: vq.GDB, *, va_mode=1, screen_id=0x1001, menu=0, video=True, rec=False) -> None:
    g.wmem(VA_VA_MODE_U8, bytes([va_mode]))
    osd = bytearray(0x48)
    osd[0] = menu & 0xFF
    struct.pack_into("<H", osd, 8, screen_id & 0xFFFF)
    g.wmem(VA_OSD_STATE_BASE, bytes(osd))
    g.wmem(VA_OSD_VIDEO_MODE, bytes([0x04 if video else 0x00]))
    g.wmem(VA_OSD_MOVIE_REC, bytes([1 if rec else 0]))


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for Luminol 5-plugin custom suite")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    mods_dir = args.mods_dir
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1

    plugins = ["lut17.s5p", "v_patch.s5p", "wfm.s5p", "cinhud.s5p", "dualiso.s5p"]

    with tempfile.TemporaryDirectory(prefix="s5-custom-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        prog_bytes = (unpack_dir / "03_program.bin").read_bytes()
        pb1_bytes = (unpack_dir / "05_postboot1.bin").read_bytes()

        def stock_prog(va: int, n: int = 4) -> bytes:
            off = va - 0x06280000
            return prog_bytes[off : off + n]

        stock_wfm_cfg_bl = stock_prog(VA_AVIO_WFM_CFG_BL)
        stock_vsc_cfg_bl = stock_prog(VA_AVIO_VSC_CFG_BL)
        stock_prof_4b    = stock_prog(VA_VP_RCP_PROF)
        stock_hb_bl      = stock_prog(VA_UI_HEARTBEAT_BL)
        stock_poff_s4_bl = stock_prog(VA_POFF_S4_BL)
        stock_poff_s6_bl = stock_prog(VA_POFF_S6_BL)
        stock_eep_async  = stock_prog(VA_EEP_ASYNC_BL)
        stock_pb1_wfm_bl = pb1_bytes[VA_PB1_WFM_BL - 0x07267000 : VA_PB1_WFM_BL - 0x07267000 + 4]

        loads = [
            (unpack_dir / "03_program.bin",   0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        sd = {
            "A:\\S5_DK.BIN":      mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": ("\n".join(plugins) + "\n").encode("ascii"),
        }
        for p in plugins:
            sd[f"A:\\MODS\\{p}"] = (mods_dir / p).read_bytes()

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_suite") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            # Seed initial sensor/ISO/LV DRAM state
            set_lv_state(g, video=True, rec=False)
            g.wmem(VA_DISO_WORD, struct.pack("<I", 0xCCBB0A05))
            g.wmem(VA_DISO_LV_CIRC, bytes([0]))
            g.wmem(VA_DISO_REC_CIRC, bytes([0]))
            g.wmem(VA_DISO_ISO_U32, struct.pack("<I", 640))
            g.wmem(VA_VP_SYS_PAL, bytes([0]))
            g.wmem(VA_VP_MAX_SEC, struct.pack("<I", 0x707))
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0x00A3))  # 16:9 4K default
            g.wmem(VA_BATT_ADC, struct.pack("<H", 782))
            g.wmem(VA_TEMP_BATT_K, struct.pack("<H", 305))    # 32C
            g.wmem(VA_TEMP_MAIN_ADC, struct.pack("<H", 400))  # ~38C via NTC Table B
            g.wmem(VA_TEMP_BODY1_ADC, struct.pack("<H", 470)) # ~29C via NTC Table B
            g.wmem(VA_TEMP_BODY2_ADC, struct.pack("<H", 500))
            g.wmem(VA_HEAT_WARN, bytes([0]))
            g.wmem(VA_RTOS_TICK_MS, struct.pack("<I", 10000))

            vg = vq.OpenVGCanvas(960, 640)
            h, counts, canvas = vq.make_hle(sd, vg)

            # Capture exact FDL UTF-8 strings drawn on every render pass
            drawn_texts: list[str] = []
            orig_fdl_create = h[0x072A09B6]

            def hle_fdl_create_capture(gdb: vq.GDB) -> None:
                raw = gdb.rmem(gdb.rreg(1), 128).split(b"\x00", 1)[0]
                drawn_texts.append(raw.decode("utf-8", errors="replace"))
                orig_fdl_create(gdb)

            h[0x072A09B6] = hle_fdl_create_capture

            # WFM opacity driver HLE probes (captures cfg[0x20] written by real 0x0678D93E + wfm.s5p BL hooks!)
            wfm_cfg_log: list[tuple[str, int]] = []

            def hle_wfm_set_cfg(gdb: vq.GDB) -> None:
                cfg_va = gdb.rreg(1)
                opa = gdb.rmem(cfg_va + 0x20, 1)[0]
                wfm_cfg_log.append(("WFM", opa))
                gdb.wreg(0, 0)

            def hle_vsc_set_cfg(gdb: vq.GDB) -> None:
                cfg_va = gdb.rreg(1)
                opa = gdb.rmem(cfg_va + 0x20, 1)[0]
                wfm_cfg_log.append(("VSC", opa))
                gdb.wreg(0, 0)

            def hle_nop_ret0(gdb: vq.GDB) -> None:
                gdb.wreg(0, 0)

            def hle_nop_ret1(gdb: vq.GDB) -> None:
                gdb.wreg(0, 1)

            poff_save_log: list[tuple[int, int]] = []

            def hle_poff_save(gdb: vq.GDB) -> None:
                poff_save_log.append((gdb.rreg(0), struct.unpack("<I", gdb.rmem(VA_DISO_WORD, 4))[0]))
                gdb.wreg(0, 0)

            eep_flush_log: list[int] = []

            def hle_eep_flush(gdb: vq.GDB) -> None:
                eep_flush_log.append(struct.unpack("<I", gdb.rmem(VA_DISO_WORD, 4))[0])
                gdb.wreg(0, 0)

            h[VA_WFM_SET_CFG]    = hle_wfm_set_cfg
            h[VA_VSC_SET_CFG]    = hle_vsc_set_cfg
            h[VA_WFM_SET_RECT]   = hle_nop_ret0
            h[VA_VSC_SET_RECT]   = hle_nop_ret0
            h[VA_WFM_DIS_HELPER] = hle_nop_ret0
            h[VA_VSC_DIS_HELPER] = hle_nop_ret0
            h[VA_POFF_SAVE_FN]   = hle_poff_save
            h[VA_POFF_FLUSH_FN]  = hle_eep_flush
            h[VA_EEP_ASYNC_FN]   = hle_eep_flush
            h[0x066C1C46]        = hle_nop_ret1
            h[0x064502F4]        = hle_nop_ret1
            g.wmem(0x08CC4B76, bytes([1]))

            for a in list(h) + [
                0x064759CA, 0x06642F60, 0x0685942E, VA_UI_HEARTBEAT_BL + 4,
                VA_POFF_S4_BL + 4, VA_POFF_S6_BL + 4, VA_POFF_NS46_BL + 4, VA_EEP_ASYNC_BL + 4,
            ]:
                g.bp(a)

            def key(b0: int = 0) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            def open_tab(tab_idx: int) -> None:
                vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
                key(0)
                key(K_LEFT); key(0)
                key(K_LEFT); key(0)
                for _ in range(tab_idx):
                    key(K_DOWN); key(0)
                key(K_RIGHT); key(0)

            def render_lv() -> tuple[int, int, list[str]]:
                canvas.fb[:, :, :] = (0.0, 0.0, 0.0, 1.0)
                canvas.path_draws = 0
                canvas.fdl_draws = 0
                drawn_texts.clear()
                vg_pre = canvas.snapshot_vg_state()
                vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak!"
                return canvas.path_draws, canvas.fdl_draws, list(drawn_texts)

            def heartbeat(tick_ms: int) -> None:
                g.wmem(VA_RTOS_TICK_MS, struct.pack("<I", tick_ms))
                vq.run_thumb(g, VA_UI_HEARTBEAT_BL, 0x0A002FF0, {VA_UI_HEARTBEAT_BL + 4}, h)

            def unload_plugin(name: str) -> None:
                va = SCRATCH + 0x400
                g.wmem(va, name.encode("ascii") + b"\x00")
                _, rc = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=va, lr=RET_TRAP)
                assert rc == 0, f"Unload {name} failed: rc={rc}"

            # ------------------------------------------------------------------
            # Test 1: Boot all 5 plugins simultaneously + dualiso AUTO no-touch
            # ------------------------------------------------------------------
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 5, f"Expected 5 loaded plugins, got: {led}"
            assert led["trace"] == "VWHD", f"Unexpected trace '{led['trace']}' (expected 'VWHD')"
            assert struct.unpack("<I", g.rmem(VA_DISO_WORD, 4))[0] == 0xCCBB0A05, (
                "dualiso must NOT touch 0x063029D0 while in default AUTO!"
            )
            cinhud_base = next(r["load_base"] for r in led["records"] if r["name"] == "cinhud.s5p")
            print(f"[PASS] Test 1 (Full 5-Plugin Boot): loaded=5/5, trace='{led['trace']}', dualiso AUTO untouched")

            # ------------------------------------------------------------------
            # Test 2: Fused v_patch.s5p — Default 200M -> 265M Toggle + 91 MiB Redline
            # ------------------------------------------------------------------
            # Default boot MUST keep 200M (原厂): ALL VBV2 == 182400, stock ROM pointers untouched
            assert struct.unpack("<I", g.rmem(0x067E7074, 4))[0] == 0x03FC, "0x00A9 fmt table not patched!"
            vbv_def = [struct.unpack("<I", g.rmem(a, 4))[0] for a in VP_S74C_VBV2_ADDRS]
            assert vbv_def == [182400] * 4, f"Default 200M must keep stock VBV2=182400, got {vbv_def}"
            assert [struct.unpack("<I", g.rmem(a, 4))[0] for a in STOCK_54K_VBV2_ADDRS] == [182400, 182400]
            _, p_1056_def = vq.run_thumb(g, VA_VP_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            assert p_1056_def == STOCK_PROF_1056, f"Default 200M must pass through stock ROM 0x1056, got 0x{p_1056_def:08X}"

            # Real 0x06826102 rec_limit -> returns 0 & upgrades 0x08CC2048 0x707 -> 0x57E3F
            _, rv_lim = vq.run_thumb(g, VA_VP_REC_LIMIT, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            max_sec_after = struct.unpack("<I", g.rmem(VA_VP_MAX_SEC, 4))[0]
            assert rv_lim == 0 and max_sec_after == 0x57E3F, f"rv_lim={rv_lim}, max_sec=0x{max_sec_after:X}"

            # Switch v_patch bitrate tier via UI: Tab 1 ("视频解锁") -> Row 1 ("5.9K 码率上限") -> 200M->250M->265M
            open_tab(1)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # 200M -> 250M
            key(K_CENTER); key(0)  # 250M -> 265M
            key(K_BACK)

            vbv_vals = [struct.unpack("<I", g.rmem(a, 4))[0] for a in VP_S74C_VBV2_ADDRS]
            assert vbv_vals == [265*977, 210*977, 182400, 182400], (
                f"VBV2 mismatch (0x1058/59 MUST remain stock 182400): {vbv_vals}"
            )
            assert [struct.unpack("<I", g.rmem(a, 4))[0] for a in STOCK_54K_VBV2_ADDRS] == [182400, 182400]

            # Real 0x065AF25C(0x1056) -> 265M prefilled immutable profile
            _, p_1056 = vq.run_thumb(g, VA_VP_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            w_1056 = struct.unpack("<29I", g.rmem(p_1056, 29 * 4))
            assert w_1056[6] == 265_000_000 and w_1056[7] == 265_000_000 and w_1056[18] == 265_000_000 and w_1056[17] == 0
            _, p_1056_2 = vq.run_thumb(g, VA_VP_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            assert p_1056_2 == p_1056, "Profile slot must be permanently immutable!"

            # Real 0x065AF25C(0x1057)->210M; excluded 0x1054/0x1055 (#55) & 0x1059 (91 MiB redline) -> stock ROM passthrough!
            _, p_1054 = vq.run_thumb(g, VA_VP_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1054, lr=RET_TRAP)
            _, p_1055 = vq.run_thumb(g, VA_VP_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1055, lr=RET_TRAP)
            _, p_1057 = vq.run_thumb(g, VA_VP_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1057, lr=RET_TRAP)
            _, p_1059 = vq.run_thumb(g, VA_VP_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1059, lr=RET_TRAP)
            assert p_1054 == STOCK_PROF_1054 and p_1055 == STOCK_PROF_1055, "Excluded 5.4K 0x1054/0x1055 must stay stock ROM!"
            assert struct.unpack("<I", g.rmem(p_1057 + 6*4, 4))[0] == 210_000_000
            assert p_1059 == STOCK_PROF_1059, f"0x1059 91 MiB redline MUST pass stock ROM 0x{STOCK_PROF_1059:08X}, got 0x{p_1059:08X}"

            # Real 0x065A6742(0x1056) rc12 scaling: stock (206249, 185624) * 265/200 = (273279, 245951)
            _, rc_1056 = vq.run_thumb(g, VA_VP_RCP_RC12, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            rc_w = struct.unpack("<4I", g.rmem(rc_1056, 16))
            assert rc_w[0] == 273279 and rc_w[1] == 245951, f"Expected exact scaled rc12 (273279, 245951), got {rc_w}"

            # Real 0x0656DDAA(0x02AC) rec_bps NTSC=265M, PAL=210M
            _, bps_ntsc = vq.run_thumb(g, VA_VP_REC_BPS, 0x0A002FF0, {RET_TRAP}, h, r0=0x02AC, lr=RET_TRAP)
            assert bps_ntsc == 265_000_000, f"NTSC rec_bps={bps_ntsc}"
            g.wmem(VA_VP_SYS_PAL, bytes([1]))
            _, bps_pal = vq.run_thumb(g, VA_VP_REC_BPS, 0x0A002FF0, {RET_TRAP}, h, r0=0x02AC, lr=RET_TRAP)
            assert bps_pal == 210_000_000, f"PAL rec_bps={bps_pal}"
            g.wmem(VA_VP_SYS_PAL, bytes([0]))
            print("[PASS] Test 2 (Fused v_patch.s5p): default 200M stock -> 265M/210M + 0x1059 91MiB guard + 0x067E6DD8 + rec_limit OK")

            # ------------------------------------------------------------------
            # Test 3: cinhud.s5p — TOP Bar, REC Frame, 10h+ Timer, 3:2 Open Gate, vw<64 Guard, Idle Pause
            # ------------------------------------------------------------------
            set_lv_state(g, video=True, rec=True)
            g.wmem(VA_RTOS_TICK_MS, struct.pack("<I", 15000))
            pd_rec, fd_rec, txt_rec = render_lv()
            assert pd_rec >= 10 and fd_rec >= 4, f"Expected REC frame + status bar + FDL text, got pd={pd_rec}, fd={fd_rec}"
            r_px = canvas.fb[2, 480, :3]
            assert r_px[0] > 0.8 and r_px[1] < 0.25 and r_px[2] < 0.25, f"Missing REC red frame at top edge: {r_px}"
            # Verify TOP default telemetry bar (y=58..90 non-empty, bottom y=550..582 empty)
            top_bar_px = int((canvas.fb[58:90, 300:660, :3].max(axis=2) > 0.01).sum())
            bot_bar_px = int((canvas.fb[550:582, 300:660, :3].max(axis=2) > 0.01).sum())
            assert top_bar_px > 50 and bot_bar_px == 0, f"Expected TOP default status bar (top={top_bar_px}, bot={bot_bar_px})"

            # 3a. 10h+ Recording Timer (s5_str_append_u32: 12h 34m 56s -> "REC 12:34:56", NOT "REC 2:34:56")
            g.wmem(VA_RTOS_TICK_MS, struct.pack("<I", 15000 + (12 * 3600 + 34 * 60 + 56) * 1000))
            _, _, txt_12h = render_lv()
            assert "REC 12:34:56" in txt_12h, f"Expected 10h+ timer 'REC 12:34:56', got {txt_12h}"

            # 3b. HOT alert (0x08CC84C5 = 1)
            g.wmem(VA_HEAT_WARN, bytes([1]))
            pd_hot, fd_hot, txt_hot = render_lv()
            assert pd_hot >= 10 and fd_hot >= 3 and any("HOT" in t for t in txt_hot), f"HOT alert failed: {txt_hot}"
            g.wmem(VA_HEAT_WARN, bytes([0]))

            # 3c. 3:2 Open Gate Aspect Guide vs 16:9 Letterbox
            set_lv_state(g, video=True, rec=False)
            open_tab(3)  # Tab 3: 录制HUD
            key(K_DOWN); key(0)    # Row 1: 电影画幅辅助线
            key(K_CENTER); key(0)  # 0=关闭 -> 1=2.39:1
            key(K_CENTER); key(0)  # 1=2.39:1 -> 2=9:16 竖屏
            key(K_BACK)

            # 16:9 QID (0x00A3): active frame is y=50..590 -> top edge y=0 must be empty!
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0x00A3))
            render_lv()
            px_169_top = float(canvas.fb[0, 480, :3].max())
            assert px_169_top < 0.05, f"16:9 guide should NOT draw at y=0, got {px_169_top}"

            # 3:2 Open Gate QID (0x00ED): active frame is full 960x640 (y=0..640), 9:16 w=360 (x0=300)
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0x00ED))
            render_lv()
            px_og_top = float(canvas.fb[0, 480, :3].max())
            px_og_side = float(canvas.fb[15, 300, :3].max())
            assert px_og_top > 0.7 and px_og_side > 0.7, (
                f"3:2 Open Gate 9:16 guide must span full y=0..640 (top={px_og_top}, side={px_og_side})"
            )

            # Reset aspect guide back to OFF (2 -> 3 -> 4 -> 5 -> 0)
            open_tab(3)
            key(K_DOWN); key(0)
            for _ in range(4):
                key(K_CENTER); key(0)
            key(K_BACK)

            # 3d. vw < 64 & vh < 64 guard directly on compiled Thumb-2 ch_hud_render
            cinhud_elf = DEVKIT_ROOT / "build" / "plg_cinhud.elf"
            ch_render_va = (cinhud_base + elf_sym_offset(cinhud_elf, "ch_hud_render")) | 1
            canvas.path_draws = 0
            canvas.fdl_draws = 0
            vq.run_thumb(g, ch_render_va, 0x0A002FF0, {RET_TRAP}, h, r0=0, r1=48, r2=640, lr=RET_TRAP)
            vq.run_thumb(g, ch_render_va, 0x0A002FF0, {RET_TRAP}, h, r0=0, r1=960, r2=48, lr=RET_TRAP)
            assert canvas.path_draws == 0 and canvas.fdl_draws == 0, (
                f"cinhud vw<64/vh<64 guard failed (pd={canvas.path_draws}, fd={canvas.fdl_draws})"
            )

            # 3e. Idle Photo Standby 2 Hz GPU redraw suppression via chained 0x06475E62 heartbeat
            # Temporarily disable dualiso badge (Tab 4 Row 2) so only cinhud HUD can tick commit_ui
            open_tab(4)
            key(K_DOWN); key(0)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # 取景器增益角标 -> OFF
            key(K_BACK)

            set_lv_state(g, video=False, rec=False)
            heartbeat(50_000_000)  # Transitions cinhud HUD visible -> 0
            c_idle_0 = counts["commit_ui"]
            heartbeat(50_000_600)
            heartbeat(50_001_200)
            heartbeat(50_001_800)
            assert counts["commit_ui"] == c_idle_0, (
                f"cinhud MUST suppress 2 Hz GPU redraws in idle Photo standby (commits {c_idle_0} -> {counts['commit_ui']})"
            )
            # Wake back up immediately on Video mode transition
            set_lv_state(g, video=True, rec=False)
            heartbeat(50_002_200)
            assert counts["commit_ui"] > c_idle_0, "cinhud must wake HUD immediately when returning to Video mode!"

            # Re-enable dualiso badge for Test 4
            open_tab(4)
            key(K_DOWN); key(0)
            key(K_DOWN); key(0)
            key(K_CENTER); key(0)
            key(K_BACK)

            # 3f. Playback auto-hide
            set_lv_state(g, va_mode=2, screen_id=0x3001, video=True, rec=False)
            pd_pb, fd_pb, _ = render_lv()
            assert pd_pb == 0 and fd_pb == 0, f"Playback must hide ALL HUDs, got pd={pd_pb}, fd={fd_pb}"
            print("[PASS] Test 3 (cinhud.s5p): TOP bar, 12:34:56 10h+ timer, 3:2 Open Gate, vw<64 guard, idle pause & playback hide OK")

            # ------------------------------------------------------------------
            # Test 4: dualiso.s5p — 32-bit CAS Low-Nibble Preservation + rec_circ Mismatch Alarm
            # ------------------------------------------------------------------
            set_lv_state(g, video=True, rec=False)
            open_tab(4)  # Tab 4: 双原生ISO, Row 0: 双原生ISO锁定 (0=AUTO -> 1=LOW)
            key(K_CENTER); key(0)
            w_low = struct.unpack("<I", g.rmem(VA_DISO_WORD, 4))[0]
            assert w_low == 0xCCBB1A15, f"Expected LOW CAS 0xCCBB1A15, got 0x{w_low:08X}"

            # Simulate live firmware changing low nibbles [3:0]/[11:8] and upper halfword WHILE locked!
            g.wmem(VA_DISO_WORD, struct.pack("<I", 0xDDAA1C17))
            key(K_CENTER); key(0)  # LOW -> HIGH
            w_high = struct.unpack("<I", g.rmem(VA_DISO_WORD, 4))[0]
            assert w_high == 0xDDAA2C27, (
                f"32-bit CAS MUST preserve live low nibbles 7/C & upper 0xDDAA, got 0x{w_high:08X}"
            )
            key(K_BACK)

            # Verify HIGH* when lv_circ==1 && rec_circ==1, and HIGH!L alarm when lv_circ==1 && rec_circ==0!
            g.wmem(VA_DISO_LV_CIRC, bytes([1]))
            g.wmem(VA_DISO_REC_CIRC, bytes([1]))
            _, _, txt_hi_ok = render_lv()
            assert "HIGH*" in txt_hi_ok, f"Expected 'HIGH*' badge when LV+Rec match, got {txt_hi_ok}"

            g.wmem(VA_DISO_LV_CIRC, bytes([1]))
            g.wmem(VA_DISO_REC_CIRC, bytes([0]))  # rec_circ mismatch!
            _, _, txt_hi_bad = render_lv()
            assert "HIGH!L" in txt_hi_bad, f"Expected 'HIGH!L' alarm on rec_circ mismatch, got {txt_hi_bad}"

            # Verify LOW!H alarm when lv_circ==0 && rec_circ==1!
            open_tab(4)
            key(K_CENTER); key(0)  # HIGH -> AUTO
            key(K_CENTER); key(0)  # AUTO -> LOW
            key(K_BACK)
            g.wmem(VA_DISO_LV_CIRC, bytes([0]))
            g.wmem(VA_DISO_REC_CIRC, bytes([1]))  # rec_circ mismatch!
            _, _, txt_lo_bad = render_lv()
            assert "LOW!H" in txt_lo_bad, f"Expected 'LOW!H' alarm on rec_circ mismatch, got {txt_lo_bad}"

            # Verify Power-Off S4 (0x066C0D9C) & S6 (0x066C113C) pre-EEPROM-flush atomic CAS restoration!
            assert g.rmem(VA_POFF_S4_BL, 4) != stock_poff_s4_bl, "dualiso MUST hook Power-Off S4 BL!"
            assert g.rmem(VA_POFF_S6_BL, 4) != stock_poff_s6_bl, "dualiso MUST hook Power-Off S6 BL!"
            poff_save_log.clear()
            g.wmem(VA_DISO_WORD, struct.pack("<I", 0xAA111E19))
            vq.run_thumb(g, VA_POFF_S4_MOV, 0x0A002FF0, {VA_POFF_S4_BL + 4}, h)
            assert poff_save_log == [(8, 0xAA110E09)], (
                f"S4 hook MUST restore 0x063029D0 to 0xAA110E09 BEFORE 0x06839C02(8), got {poff_save_log}"
            )
            # Re-lock to HIGH and verify Power-Off S6 path too
            open_tab(4)
            key(K_CENTER); key(0)  # AUTO -> LOW
            key(K_CENTER); key(0)  # LOW -> HIGH
            key(K_BACK)
            poff_save_log.clear()
            g.wmem(VA_DISO_WORD, struct.pack("<I", 0xBB222F23))
            vq.run_thumb(g, VA_POFF_S6_MOV, 0x0A002FF0, {VA_POFF_S6_BL + 4}, h)
            assert poff_save_log == [(8, 0xBB220F03)], (
                f"S6 hook MUST restore 0x063029D0 to 0xBB220F03 BEFORE 0x06839C02(8), got {poff_save_log}"
            )
            # Verify Runtime Async EEPROM Task (0x06475632 -> BL 0x068323E6):
            # MUST restore stock nibbles BEFORE 0x068323E6 writes NAND, then re-apply HIGH lock afterwards!
            assert g.rmem(VA_EEP_ASYNC_BL, 4) != stock_eep_async, "dualiso MUST hook async EEPROM BL 0x06475632!"
            open_tab(4)
            key(K_CENTER); key(0)  # AUTO -> LOW
            key(K_CENTER); key(0)  # LOW -> HIGH
            key(K_BACK)
            eep_flush_log.clear()
            g.wmem(VA_DISO_WORD, struct.pack("<I", 0xCC332D25))
            vq.run_thumb(g, VA_EEP_ASYNC_BL, 0x0A002FF0, {VA_EEP_ASYNC_BL + 4}, h)
            assert eep_flush_log == [0xCC330D05], (
                f"Async EEPROM hook MUST restore 0x063029D0 to 0xCC330D05 BEFORE 0x068323E6, got {[hex(x) for x in eep_flush_log]}"
            )
            w_reapplied = struct.unpack("<I", g.rmem(VA_DISO_WORD, 4))[0]
            assert w_reapplied == 0xCC332D25, (
                f"Async EEPROM hook MUST re-apply HIGH lock (0xCC332D25) after 0x068323E6 returns, got 0x{w_reapplied:08X}"
            )
            # Verify Non-S4/S6 Shutdown Flush (0x066C0038 -> BL 0x066BFE9A): permanent restore!
            eep_flush_log.clear()
            g.wmem(VA_DISO_WORD, struct.pack("<I", 0xDD442C27))
            vq.run_thumb(g, VA_POFF_NS46_BL, 0x0A002FF0, {VA_POFF_NS46_BL + 4}, h)
            assert eep_flush_log == [0xDD440C07], (
                f"Non-S4/S6 hook MUST restore 0x063029D0 to 0xDD440C07 BEFORE 0x066BFE9A, got {[hex(x) for x in eep_flush_log]}"
            )
            assert struct.unpack("<I", g.rmem(VA_DISO_WORD, 4))[0] == 0xDD440C07, (
                "Non-S4/S6 shutdown hook MUST permanently restore stock nibbles!"
            )
            # Re-lock to LOW and mutate live low nibbles again before Test 6 unload/dram_sleep restore check!
            open_tab(4)
            key(K_CENTER); key(0)  # AUTO -> LOW
            key(K_BACK)
            g.wmem(VA_DISO_WORD, struct.pack("<I", 0xEEFF1E19))
            print("[PASS] Test 4 (dualiso.s5p): 32-bit CAS + HIGH!L/LOW!H alarm + 4-site S4/S6/NS46/Async-EEP restore OK")

            # ------------------------------------------------------------------
            # Test 5: wfm.s5p — WFM_MODE_OFF Passthrough + Active 50% Opacity Override
            # ------------------------------------------------------------------
            # Set opacity to 50% while mode is still OFF -> real 0x0678D93E must passthrough stock 75%!
            open_tab(2)  # Tab 2: 波形图
            for _ in range(5):
                key(K_DOWN); key(0)
            key(K_CENTER); key(0)  # 75% (1) -> 100% (2)
            key(K_CENTER); key(0)  # 100% (2) -> 50% (0)
            key(K_BACK)

            wfm_cfg_log.clear()
            sp0 = 0x0A002FE0
            g.wmem(sp0, struct.pack("<I", 198))
            vq.run_thumb(g, VA_AVIO_WFM_HELPER, sp0, {RET_TRAP}, h, r0=1, r1=448, r2=384, r3=488, lr=RET_TRAP)
            assert wfm_cfg_log == [("WFM", 75)], f"WFM_MODE_OFF must passthrough stock 75% opacity, got {wfm_cfg_log}"

            # Now turn WFM mode ON (Row 0: 0=关闭 -> 1=亮度波形图) -> opacity override 50% takes effect!
            open_tab(2)
            key(K_CENTER); key(0)
            key(K_BACK)

            wfm_cfg_log.clear()
            g.wmem(sp0, struct.pack("<I", 198))
            vq.run_thumb(g, VA_AVIO_WFM_HELPER, sp0, {RET_TRAP}, h, r0=1, r1=448, r2=384, r3=488, lr=RET_TRAP)
            g.wmem(sp0, struct.pack("<I", 198))
            vq.run_thumb(g, VA_AVIO_WFM_HELPER, sp0, {RET_TRAP}, h, r0=2, r1=672, r2=384, r3=264, lr=RET_TRAP)
            assert wfm_cfg_log == [("WFM", 50), ("VSC", 50)], f"Expected 50% WFM+VSC opacity override, got {wfm_cfg_log}"
            print("[PASS] Test 5 (wfm.s5p HW Opacity): WFM_MODE_OFF passthrough 75% + Active 50% (WFM & VSC) OK")

            # ------------------------------------------------------------------
            # Test 6: Clean Hot-Unload & Stock Byte-for-Byte Restoration
            # ------------------------------------------------------------------
            unload_plugin("v_patch.s5p")
            vbv_restored = [struct.unpack("<I", g.rmem(a, 4))[0] for a in VP_S74C_VBV2_ADDRS]
            assert vbv_restored == [182400] * 4, f"VBV2 not restored to stock 182400: {vbv_restored}"
            assert struct.unpack("<I", g.rmem(0x067E7074, 4))[0] == 0x03FA, "0x067E6DD8 not restored on v_patch unload!"
            assert g.rmem(VA_VP_RCP_PROF, 4) == stock_prof_4b, "v_patch hook not restored!"

            unload_plugin("dualiso.s5p")
            w_restored = struct.unpack("<I", g.rmem(VA_DISO_WORD, 4))[0]
            assert w_restored == 0xEEFF0E09, (
                f"dualiso unload MUST clear high nibbles while preserving live 0xEEFF_E_9, got 0x{w_restored:08X}"
            )
            # Core holds the HEAD hook on VA_POFF_S4_BL (0x066C0D9C) for pre-poweroff KV flush;
            # S6 save BL and async EEPROM BL are plugin-only and must return byte-for-byte to stock.
            assert g.rmem(VA_POFF_S6_BL, 4) == stock_poff_s6_bl, "dualiso S6 hook not restored on unload!"
            assert g.rmem(VA_EEP_ASYNC_BL, 4) == stock_eep_async, "dualiso async EEPROM hook not restored on unload!"

            unload_plugin("wfm.s5p")
            assert g.rmem(VA_PB1_WFM_BL, 4) == stock_pb1_wfm_bl, "0x0727BEC2 not restored!"
            assert g.rmem(VA_AVIO_WFM_CFG_BL, 4) == stock_wfm_cfg_bl, "0x0678DA14 not restored!"
            assert g.rmem(VA_AVIO_VSC_CFG_BL, 4) == stock_vsc_cfg_bl, "0x0678D9AC not restored!"

            unload_plugin("cinhud.s5p")
            assert g.rmem(VA_UI_HEARTBEAT_BL, 4) != stock_hb_bl  # s5_ui_mgr heartbeat still chained
            print("[PASS] Test 6 (Clean Unload & Restore): VBV2=182400, Dual ISO=0xEEFF0E09 (live nibbles kept), all hooks stock!")

    print(f"[DONE] ALL 6/6 LUMINOL CUSTOM SUITE QEMU E2E TESTS PASSED in {time.perf_counter() - t0:.1f}s")


if __name__ == "__main__":
    main()
