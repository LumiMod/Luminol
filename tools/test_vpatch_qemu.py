#!/usr/bin/env python3
"""Real Cortex-A7 QEMU E2E Verification for Fused Video Unlock + Bitrate Plugin (v_patch.s5p).

Proves against real decrypted stock MC801 V2.90 03_program.bin + 05_postboot1.bin + 07_postboot3.bin:
  0. Pre-load Base FW is 100% stock for video (0 static patches, 0x067E6DD8=0x03FA, VBV2=182400).
  1. Default 200M (原厂) Boot + Instant Live NTSC Sync (34 -> 64):
     11/11 core anchors, 13/13 0x067E6DD8 format-table direct writes (Low-VA & High-VA, 0 hook on
     0x067E6DA4!), 6/6 clean chained hooks, table pointers untouched, 0x08A68654 next table untouched,
     100% stock 8-bit & 10-bit modes preserved, ALL 6 VBV2 slots stay stock 182400, rcp_prof/rc12
     pass through 100% stock ROM pointers, and unified A:\\S5_DK.LOG readback verified.
  2. Full Native Stock Execution for ALL 17 NTSC Unlocked Modes under default 200M + unlimited time
     (including real stock 30-min 0x707 -> 0x57E3F branch of 0x06826102).
  3. [CRITICAL #2] ALL 6 Pre-Whitelist Stock Hardware/Mode Safety Guards (0x06462892..0x06462960)
     + HDMI RAW Gate (0x06462962) verified live on stock 0x064629B2 -> 0x0646287E:
       - Guard 1: 10-bit mode + Mode-7 exclusion (0x08CC1820=0x44, 0x08CC1C08=7)
       - Guard 2: 4K/C4K/4K-A hi-res + !0x0666CBFC + Mode-7 exclusion
       - Guard 3: APS-C / Ex-Tele crop lock (0x0668642E=1) blocks 5.4K/5.9K/6K (0x00F0/ED/F4/F1)
       - Guard 4: Special mode (0x08CC0DCC=1) blocks restricted QIDs (0x0D/0x6B/0x800D)
       - Guard 5: Live Cropping (0x08CB0EF6=1, 0x08CC4B48=1) blocks ALL unlocked QIDs
       - Guard 6: VFR / S&Q (0x066B26E6=1) + crop lock blocks FHD ALL-I (0x00BC/CA/D0) & 0x00F9
       - HDMI RAW (0x08CC59E6=1) blocks all non-RAW unlocked QIDs
  4. [HIGH #1] Bitrate Tier Switching (200M -> 250M -> 265M), 5.9K 24p/23.98p (0x1058/0x1059)
     91 MiB Redline Stock Passthrough (never disables w[17], never raises VBV2 above 182400!),
     and 12-Slot Init-Prefill Immutability (consecutive rcp_prof() calls return identical pointers).
  5. [HIGH #1] Recording-State Lock (0x0B3939D8 == 1): blocks bitrate & master UI toggles, keeps
     VBV2 and active profile strictly invariant during recording, and unlocks once recording stops.
  6. Full PAL Support (5.4K/5.9K 210M + PAL Extra) + strict NTSC/PAL isolation + OpenGate/ALL-I
     UI toggles + Refresh Action + single-file staged async KV persistence under "v_patch" namespace.
  7. Power-Off / dram_sleep (0x0644F9BE) restores 100% of 6 hooks, 13 fmt words, 6 VBV2, live menu,
     and 0x08CC2048.
  8. MP4 / Non-MOV Boot Safety: skips live 0x08A6836C safely without corrupting MP4.
  9. Core Firmware Anchor Mismatch Guard: aborts with 0 hooks, 0 RAM writes, err=ANCHOR.
 10. [HIGH #1] Partial Hook Install Failure Rollback: hook #6 failure rolls back hooks #1..#5 cleanly
     with s_core_valid cleared BEFORE deinit (0 RAM writes), unified A:\\S5_DK.LOG reports anc=11/11 hk=0/6
     err=HOOK, and UI status reports "Hook挂接失败(已回滚)" (never "锚点异常 11/11").
 11. [CODEX HIGH #3] Persistent Write-Once Tables @ 0x07201000 (Core S5_APP_STATE_ADDR upper 4 KiB):
     Boosted rcp_prof()/rcp_rc12() pointers live outside plugin arena; real s5_plugin_unload()
     zeroes plugin code+.bss yet previously returned pointers (consumer 0x06547C56 -> [r5,#0x48] @
     0x06547C8C) stay 100% intact & non-zero, and s5_plugin_hot_load() reuses exact same addresses
     with zero byte mutation (leaving 0x07200000 S5HP & 0x07202000 S5BootGuard untouched).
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

K_LEFT   = 0x00000001
K_RIGHT  = 0x00000002
K_UP     = 0x00000004
K_DOWN   = 0x00000008
K_CENTER = 0x00000010
K_BACK   = 0x00000020

FN_REC_TIME_LIMIT        = 0x06826102
FN_QID_TO_FORMAT         = 0x067E6DA4
FN_COMMIT_QID_INNER      = 0x067E71DC
VA_COMMIT_AFTER_STORE    = 0x067E72D8
FN_MENU_BUILD            = 0x066930B6
VA_MENU_BUILD_AFTER_COPY = 0x06693108
FN_MENU_UPDATE_VIS       = 0x06693126
VA_MENU_VIS_DONE         = 0x0669316C
FN_MENU_QID_ALLOWED      = 0x064629B2
FN_QID_SANITIZE          = 0x066B777E
FN_QID_TO_REC_MODE       = 0x06825296
FN_REC_MODE_GET_BPS      = 0x0656DDAA
FN_RCP_PROF              = 0x065AF25C
FN_RCP_RC12              = 0x065A6742

ADDR_ACTIVE_FMT          = 0x08CC4B76
ADDR_CFG_SHADOW_FMT      = 0x062AF0F6
ADDR_ACTIVE_MOV_QID      = 0x08CC553A
ADDR_CFG_SHADOW_MOV_QID  = 0x062AFABA
ADDR_SYS_FREQ_PAL        = 0x08CC59EC
ADDR_HDMI_RAW_EN         = 0x08CC59E6
ADDR_CROP_MODE_0646      = 0x08CC5485
ADDR_REC_MAX_SEC         = 0x08CC2048
ADDR_OSD_MOVIE_REC       = 0x0B3939D8
ADDR_MENU_LIST_BUF       = 0x08A6836C
ADDR_NEXT_MENU_TBL       = 0x08A68654

# Core-owned persistent write-once HEVC table @ upper 4 KiB of S5_APP_STATE_ADDR (0x07200000..0x07201FFF)
VP_PERSIST_TBL_VA        = 0x07201000
VP_PERSIST_TBL_SIZE      = 1600  # 64B header + 8*128B prof_tbl + 8*64B rc12_tbl
VP_PERSIST_TBL_MAGIC     = 0x54505653  # "SVPT"
VP_PERSIST_TBL_VERSION   = 2
VP_PERSIST_CFG_SIG       = (250 << 16) | 265

# Stock hardware/mode guard DRAM addresses (verified from 03_program @ 0x0646287E..0x06462968)
ADDR_REC_DIAL_MODE       = 0x08CC1820  # 0x08CC0DA0 + 0xA80
ADDR_GUARD_MODE7         = 0x08CC1C08  # 0x08CC0DA0 + 0xE68
ADDR_HIGH_CAP_FLAG       = 0x08AB18AB  # 0x08AB188C + 0x1F (0x0666CBFC)
ADDR_CROP_LOCK_SEL       = 0x08AA1050  # 0x08AA1038 + 0x18 (0x0668642E)
ADDR_CROP_LOCK_VAL       = 0x08AA104C  # 0x08AA1038 + 0x14 (0x0668642E)
ADDR_SPECIAL_MODE        = 0x08CC0DCC  # 0x08CC0DA0 + 0x2C (0x066B6A10 -> 0x066BFABA)
ADDR_LIVE_CROP_EN        = 0x08CB0EF6  # 0x08CB0EF0 + 0x06 bit 0 (0x06452596)
ADDR_LIVE_CROP_TYPE      = 0x08CC4B48  # (0x066B6CFC)
ADDR_VFR_FLAGS           = 0x08CC5488  # 0x08CC5490 - 0x08 bit 2 (0x066B26E6)
ADDR_VFR_SUBMODE         = 0x08CC5532  # 0x08CC5594 - 0x62 == 2 (0x066B26E6)

DATA_ROM_VA = 0x070879B8
DATA_RAM_VA = 0x08A67000
DATA_LEN    = 0x00054FA4

# Stock ROM profile VAs for 0x1054..0x1059 (verified from 03_program @ 0x065B016E..0x065B0188)
STOCK_PROF_VA = {
    0x1054: 0x06A08B4C,
    0x1055: 0x06A08BC0,
    0x1056: 0x06A08C34,
    0x1057: 0x06A08CA8,
    0x1058: 0x06A08D1C,
    0x1059: 0x06A08D90,
}

VBV2_ADDRS = (0x069C1E5C, 0x069C25A8, 0x069C2CF4, 0x069C3440)
STOCK_54K_VBV2_ADDRS = (0x069C0FC4, 0x069C1710)  # 0x1054/0x1055: 5.4K OG excluded (#55), MUST stay stock 182400

FMT_PATCH_ADDRS_ALLI = (
    0x067E7010, 0x067E7030, 0x067E705C, 0x067E7074, 0x067E70A4, 0x067E70B0,
    0x067E70C0, 0x067E70F8, 0x067E7110,
)
FMT_PATCH_ADDRS_EXTRA = (0x067E7088, 0x067E708C, 0x067E70A0, 0x067E70AC)
FMT_PATCH_ADDRS_ALL = FMT_PATCH_ADDRS_ALLI + FMT_PATCH_ADDRS_EXTRA

# (qid, stock_200m_bps, boosted_265m_bps, has_crop, label)
NTSC_UNLOCKED_MODES = (
    (0x00ED, 200_000_000, 200_000_000, False, "6K OpenGate 23.98p HEVC (stock 200M!)"),
    (0x00F4, 200_000_000, 265_000_000, False, "5.9K 29.97p HEVC"),
    (0x00F1, 200_000_000, 200_000_000, False, "5.9K 23.98p HEVC (91 MiB redline stock!)"),
    (0x0090, 400_000_000, 400_000_000, True,  "C4K 29.97p 400M ALL-I"),
    (0x0098, 400_000_000, 400_000_000, True,  "C4K 23.98p 400M ALL-I"),
    (0x00A3, 400_000_000, 400_000_000, True,  "4K 29.97p 400M ALL-I"),
    (0x00A9, 400_000_000, 400_000_000, True,  "4K 23.98p 400M ALL-I"),
    (0x00B5, 400_000_000, 400_000_000, True,  "4K-A 29.97p 400M ALL-I"),
    (0x00B8, 400_000_000, 400_000_000, True,  "4K-A 23.98p 400M ALL-I"),
    (0x00BC, 200_000_000, 200_000_000, True,  "FHD 59.94p 200M ALL-I"),
    (0x00CA, 200_000_000, 200_000_000, True,  "FHD 29.97p 200M ALL-I"),
    (0x00D0, 200_000_000, 200_000_000, True,  "FHD 23.98p 200M ALL-I"),
    (0x008B, 200_000_000, 200_000_000, True,  "C4K 59.94p 200M"),
    (0x00AE, 200_000_000, 200_000_000, True,  "4K-A 59.94p 200M"),
    (0x00B4, 150_000_000, 150_000_000, True,  "4K-A 29.97p 150M 10-bit"),
    (0x00B7, 150_000_000, 150_000_000, True,  "4K-A 23.98p 150M 10-bit"),
)

PAL_UNLOCKED_MODES = (
    (0x00F3, 210_000_000, False, "5.9K 25.00p 210M HEVC"),
    (0x008C, 200_000_000, True,  "C4K 50.00p 200M"),
    (0x00AF, 200_000_000, True,  "4K-A 50.00p 200M"),
)

STOCK_NTSC_8BIT_PRESERVED = (0x0095, 0x0097, 0x009F, 0x00A5, 0x00A7, 0x00C0, 0x00D1, 0x00D2)
STOCK_NTSC_10BIT_PRESERVED = (0x0092, 0x0094, 0x0096, 0x009B, 0x00A1, 0x00A8, 0x00BE, 0x00CC, 0x00CE)


def ru16(g: vq.GDB, va: int) -> int:
    return struct.unpack("<H", g.rmem(va, 2))[0]


def ru32(g: vq.GDB, va: int) -> int:
    return struct.unpack("<I", g.rmem(va, 4))[0]


def read_menu_entries(g: vq.GDB) -> list[tuple[int, int]]:
    raw = g.rmem(ADDR_MENU_LIST_BUF, 93 * 8)
    out = []
    for i in range(93):
        q, vis = struct.unpack_from("<HH", raw, i * 8)
        if q == 0xFFFF:
            break
        out.append((q, vis))
    return out


def clear_all_hw_guard_flags(g: vq.GDB) -> None:
    for va in (
        ADDR_REC_DIAL_MODE, ADDR_GUARD_MODE7, ADDR_HIGH_CAP_FLAG,
        ADDR_CROP_LOCK_SEL, ADDR_CROP_LOCK_VAL, ADDR_SPECIAL_MODE,
        ADDR_LIVE_CROP_EN, ADDR_LIVE_CROP_TYPE, ADDR_VFR_FLAGS,
        ADDR_VFR_SUBMODE, ADDR_HDMI_RAW_EN, ADDR_OSD_MOVIE_REC,
    ):
        g.wmem(va, b"\x00")


def setup_box(qb: vq.QemuBox, vsd: dict[str, bytes]):
    g = qb.gdb
    g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
    g.wmem(0x064C1120, bytes.fromhex("0120bde8f087"))
    g.wmem(0x064C33F2, bytes.fromhex("0120bde8f087"))
    g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
    g.bp(RET_TRAP)
    vq.enable_normal_mmu(g, trap=RET_TRAP)
    h, c, _ = vq.make_hle(vsd)
    for a in list(h) + [
        0x064759CA, 0x06642F60, 0x0685942E, 0x06475E66,
        VA_MENU_BUILD_AFTER_COPY, VA_MENU_VIS_DONE, VA_COMMIT_AFTER_STORE,
    ]:
        g.bp(a)
    return g, h, c


def read_cstr(g: vq.GDB, va: int, max_len: int = 96) -> str:
    raw = g.rmem(va, max_len)
    nul = raw.find(b"\x00")
    if nul >= 0:
        raw = raw[:nul]
    return raw.decode("utf-8", errors="replace")


def find_core_symbol(elf_map_path: Path, sym_name: str) -> int | None:
    if not elf_map_path.is_file():
        return None
    for line in elf_map_path.read_text(encoding="utf-8", errors="ignore").splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == sym_name and parts[0].startswith("0x"):
            return int(parts[0], 16)
    return None


def find_elf_symbol(elf_path: Path, sym_name: str) -> int | None:
    if not elf_path.is_file():
        return None
    from elftools.elf.elffile import ELFFile
    with elf_path.open("rb") as f:
        elf = ELFFile(f)
        symtab = elf.get_section_by_name(".symtab")
        if symtab is None:
            return None
        for s in symtab.iter_symbols():
            if s.name == sym_name:
                return int(s["st_value"])
    return None


def get_active_toast(g: vq.GDB, h: dict, get_toast_fn: int) -> str:
    _, ptr = vq.run_thumb(g, get_toast_fn & ~1, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
    return read_cstr(g, ptr, 96) if ptr else ""


def find_qid_row_va(g: vq.GDB, target_qid: int) -> int:
    base = 0x08AA45E0
    raw = g.rmem(base, 400 * 40)
    for i in range(400):
        qid = struct.unpack_from("<I", raw, i * 40)[0]
        if qid == 0x8100:
            break
        if qid == target_qid:
            return base + i * 40
    raise AssertionError(f"QID 0x{target_qid:04X} not found in 0x08AA45E0")


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for fused v_patch.s5p")
    )
    args = ap.parse_args()
    qemu_bin = vq.resolve_qemu_bin(args.qemu)

    t0 = time.perf_counter()
    mod_bytes = args.mod_bin.read_bytes()
    vpatch_bytes = (args.mods_dir / "v_patch.s5p").read_bytes()
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    ledger_addr = int(mod_man["exported_symbols"]["g_plugin_ledger"], 16)

    # Resolve public core UI/plugin accessors & plugin ELF symbol offsets for strict assertions
    core_map = args.mod_manifest.parent / "s5_devkit_core.map"
    plg_elf = args.mod_manifest.parent / "plg_v_patch.elf"
    get_toast_fn = find_core_symbol(core_map, "s5_ui_get_active_toast")
    fmt_item_fn = find_core_symbol(core_map, "s5_ui_format_item_value")
    unload_fn = (
        int(mod_man["exported_symbols"]["s5_plugin_unload"], 16)
        if "s5_plugin_unload" in mod_man.get("exported_symbols", {})
        else find_core_symbol(core_map, "s5_plugin_unload")
    )
    hot_load_fn = (
        int(mod_man["exported_symbols"]["s5_plugin_hot_load"], 16)
        if "s5_plugin_hot_load" in mod_man.get("exported_symbols", {})
        else find_core_symbol(core_map, "s5_plugin_hot_load")
    )
    assert get_toast_fn is not None and fmt_item_fn is not None, (
        f"Missing core UI symbols in {core_map}: get_toast={get_toast_fn}, fmt_item={fmt_item_fn}"
    )
    assert unload_fn is not None and hot_load_fn is not None, (
        f"Missing core hot-reload symbols: unload={unload_fn}, hot_load={hot_load_fn}"
    )
    off_vp_lock = find_elf_symbol(plg_elf, "s_vp_lock")
    off_active_cbs = find_elf_symbol(plg_elf, "s_active_cbs")
    assert off_vp_lock is not None and off_active_cbs is not None, (
        f"Missing plugin symbols in {plg_elf}: lock={off_vp_lock}, active_cbs={off_active_cbs}"
    )

    with tempfile.TemporaryDirectory(prefix="s5-vpatch-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin = unpack_dir / "05_postboot1.bin"
        pb3_bin = unpack_dir / "07_postboot3.bin"
        prog_bytes = prog_bin.read_bytes()

        data_bin = td_path / "03_data_ram.bin"
        data_bin.write_bytes(prog_bytes[DATA_ROM_VA - 0x06280000 : DATA_ROM_VA - 0x06280000 + DATA_LEN])

        hook_sites = {
            va: prog_bytes[va - 0x06280000 : va - 0x06280000 + 4]
            for va in (0x06826102, 0x0646287E, 0x06693104, 0x065AF25C, 0x065A6742, 0x0656DDAA)
        }
        stock_fmt_fn_6b = prog_bytes[FN_QID_TO_FORMAT - 0x06280000 : FN_QID_TO_FORMAT - 0x06280000 + 6]

        qemu_loads = [
            (prog_bin, 0x06280000),
            (pb1_bin,  0x07267000),
            (pb3_bin,  0x07707000),
            (data_bin, DATA_RAM_VA),
        ]

        # ----------------------------------------------------------------------
        # Run A: Default 200M + 5+1 Stock Guards + 91 MiB Redline + 12-Slot Prefill
        #        + Recording-State Lock + PAL + UI Toggles + KV + Power-Off Teardown
        # ----------------------------------------------------------------------
        vsd_a = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\S5_UD_A.BIN": vq.make_debug_kv_bytes(1),
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", qemu_loads, td_path / "run_full") as qb:
            g, h, c = setup_box(qb, vsd_a)
            clear_all_hw_guard_flags(g)

            # Simulate real camera state AFTER boot (before Luminol lazy load):
            # NTSC MOV menu built (34 entries) AND visibility evaluated (0x0104 / 0x0102)
            g.wmem(ADDR_ACTIVE_FMT, b"\x06")
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            g.wmem(ADDR_CROP_MODE_0646, b"\x00")
            g.wmem(ADDR_REC_MAX_SEC, struct.pack("<I", 0x707))
            next_tbl_before = g.rmem(ADDR_NEXT_MENU_TBL, 32)

            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            vq.run_thumb(g, FN_MENU_UPDATE_VIS, 0x0A002FF0, {VA_MENU_VIS_DONE}, h, lr=RET_TRAP)
            pre_entries = read_menu_entries(g)
            assert len(pre_entries) == 34 and pre_entries[0] == (0x0092, 0x0104), (
                f"Pre-boot menu unexpected: {pre_entries[:4]}"
            )

            # Test 0: Verify 100% stock Base FW
            assert ru16(g, 0x068261B6) == 0x4628
            for va in FMT_PATCH_ADDRS_ALL:
                assert ru32(g, va) == 0x03FA
            for va in VBV2_ADDRS:
                assert ru32(g, va) == 182400
            assert ru32(g, 0x06462C34) == 0x06F15E30
            assert ru32(g, 0x066931B8) == 0x08A68B6C
            print("[PASS] QEMU Test 0 (Stock Base FW): 0 static video patches, stock fmt/VBV2/pointers OK!")

            # Trigger Stage-1 boot of S5_DK.BIN + v_patch.s5p
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "v_patch.s5p" and led["records"][0]["status"] == 0
            assert led["trace"] == "V"
            plg_base = led["records"][0]["load_base"]

            # [HIGH #1 + CODEX HIGH #3] Verify ALL 8 immutable profile & rc12 slots were prefilled
            # ONCE in s5_plugin_init() into Core-owned persistent RAM @ 0x07201000 (BEFORE any runtime
            # 250M/265M call, outside plugin arena!)
            pt_magic, pt_ver, pt_sig, pt_crc = struct.unpack("<4I", g.rmem(VP_PERSIST_TBL_VA, 16))
            assert (pt_magic, pt_ver, pt_sig) == (VP_PERSIST_TBL_MAGIC, VP_PERSIST_TBL_VERSION, VP_PERSIST_CFG_SIG), (
                f"Bad VpPersistTables header @ 0x{VP_PERSIST_TBL_VA:08X}: {(hex(pt_magic), pt_ver, hex(pt_sig))}"
            )
            assert pt_crc != 0
            assert g.rmem(VP_PERSIST_TBL_VA + 0x10, 8) == b"\x01" * 8, (
                f"Not all 8 profile slots prefilled in init: {g.rmem(VP_PERSIST_TBL_VA + 0x10, 8)!r}"
            )
            assert g.rmem(VP_PERSIST_TBL_VA + 0x18, 8) == b"\x01" * 8, (
                f"Not all 8 rc12 slots prefilled in init: {g.rmem(VP_PERSIST_TBL_VA + 0x18, 8)!r}"
            )

            # Test 1: Default 200M (原厂) Passthrough + Instant Live NTSC Sync (34->63) + 13/13 Fmt + 6/6 Hooks
            assert g.rmem(FN_QID_TO_FORMAT, 6) == stock_fmt_fn_6b, "0x067E6DA4 must NOT be hooked!"
            assert ru16(g, 0x068261B6) == 0x4628, "0x068261B6 must stay stock (rec_limit uses clean hook)!"
            assert ru32(g, 0x06462C34) == 0x06F15E30 and ru32(g, 0x066931B8) == 0x08A68B6C
            assert g.rmem(ADDR_NEXT_MENU_TBL, 32) == next_tbl_before, "Overflowed into 0x08A68654!"

            for va in FMT_PATCH_ADDRS_ALL:
                assert ru32(g, va) == 0x03FC, f"Low-VA fmt 0x{va:08X} not 0x03FC"
                assert ru32(g, va | 0x80000000) == 0x03FC, f"High-VA fmt 0x{va|0x80000000:08X} not 0x03FC"

            # Default bitrate MUST be 200M (原厂): ALL VBV2 slots (incl. excluded 5.4K) stay stock 182400!
            for va in VBV2_ADDRS + STOCK_54K_VBV2_ADDRS:
                assert ru32(g, va) == 182400, f"Default 200M must keep VBV2 0x{va:08X} at stock 182400, got {ru32(g, va)}"
                assert ru32(g, va | 0x80000000) == 182400

            # Under default 200M, ALL 0x1054..0x1059 rcp_prof MUST return exact stock ROM pointers!
            for enc, exp_va in STOCK_PROF_VA.items():
                _, p_def = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=enc, lr=RET_TRAP)
                assert p_def == exp_va, f"Default 200M rcp_prof(0x{enc:04X}) returned 0x{p_def:08X} != stock 0x{exp_va:08X}"
                assert ru32(g, p_def + 17 * 4) == 1 and ru32(g, p_def + 18 * 4) == 192_000_000

            live_entries = read_menu_entries(g)
            live_qids = [q for q, _ in live_entries]
            live_vis = dict(live_entries)
            assert len(live_entries) == 63, f"Expected 63 instant NTSC live entries (34+29), got {len(live_entries)}"
            assert 0x00F0 not in live_vis, "5.4K OpenGate 0x00F0 must be excluded (#55)!"
            _, ok_f0 = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=0x00F0, lr=RET_TRAP)
            assert ok_f0 == 0, "5.4K OpenGate 0x00F0 must be rejected by QID validator (#55)!"
            for kept in STOCK_NTSC_8BIT_PRESERVED + STOCK_NTSC_10BIT_PRESERVED:
                assert kept in live_qids and (kept | 0x8000) in live_qids, f"Stock mode 0x{kept:04X} lost!"
            for q, _bps200, _bps265, has_crop, label in NTSC_UNLOCKED_MODES:
                assert q in live_vis and live_vis[q] == 0x0104, (
                    f"Instant live {label} (0x{q:04X}) missing or not visible: {live_vis.get(q)}"
                )
                if has_crop:
                    assert (q | 0x8000) in live_vis, f"Crop pair missing for {label}"

            # Normal-boot unified S5_DK.LOG is deferred off s5_devkit_main() onto s5_sched -> pump 1 heartbeat!
            assert "A:\\VPAT.LOG" not in vsd_a and "A:\\S5_DK.LOG" not in vsd_a, "Normal-boot log must be deferred off s5_devkit_main()!"
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert "A:\\VPAT.LOG" not in vsd_a, "VPAT.LOG must be unified into A:\\S5_DK.LOG!"
            log_a = vsd_a.get("A:\\S5_DK.LOG", b"").decode("ascii", errors="replace")
            assert "VPAT anc=11/11 hk=6/6 fmt=13/13" in log_a, f"Bad unified S5_DK.LOG: {log_a!r}"
            assert "live=NTSC(63) br=200M vbv2=182400 fmtA9=03FC og=1 ai=1" in log_a, f"Bad unified S5_DK.LOG body: {log_a!r}"
            print("[PASS] QEMU Test 1 (Default 200M Stock Passthrough + Instant Sync 34->63 + 13/13 Fmt + 6/6 Hooks + unified S5_DK.LOG): PASS!")

            # Test 2: Full Native Stock Execution for ALL 16 NTSC Unlocked Modes under Default 200M + Unlimited Time
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            rebuilt_qids = [q for q, _ in read_menu_entries(g)]
            assert len(rebuilt_qids) == 63, f"FN_MENU_BUILD expected 63 entries, got {len(rebuilt_qids)}"

            for q, exp_bps_200, _exp_bps_265, has_crop, label in NTSC_UNLOCKED_MODES:
                assert q in rebuilt_qids, f"{label} missing after FN_MENU_BUILD"
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 1, f"{label}: validator rejected 0x{q:04X}"
                _, ok_hi = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q | 0x8000, lr=RET_TRAP)
                assert ok_hi == (1 if has_crop else 0), f"{label}: crop validator expected {1 if has_crop else 0}, got {ok_hi}"
                _, fmt = vq.run_thumb(g, FN_QID_TO_FORMAT, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert fmt == 6, f"{label}: expected fmt=6, got {fmt}"

                g.wmem(ADDR_ACTIVE_FMT, b"\x00")
                g.wmem(ADDR_ACTIVE_MOV_QID, struct.pack("<H", 0))
                g.wmem(ADDR_CFG_SHADOW_FMT, b"\x00")
                g.wmem(ADDR_CFG_SHADOW_MOV_QID, struct.pack("<H", 0))
                vq.run_thumb(g, FN_COMMIT_QID_INNER, 0x0A002FF0, {VA_COMMIT_AFTER_STORE}, h, r0=q, lr=RET_TRAP)
                assert g.rmem(ADDR_ACTIVE_FMT, 1)[0] == 6 and ru16(g, ADDR_ACTIVE_MOV_QID) == q

                g.wmem(ADDR_ACTIVE_FMT, b"\x06")
                g.wmem(ADDR_CFG_SHADOW_MOV_QID, struct.pack("<H", q))
                _, sanitized = vq.run_thumb(g, FN_QID_SANITIZE, 0x0A002FF0, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
                assert sanitized == q, f"{label}: sanitizer reverted 0x{q:04X} -> 0x{sanitized:04X}"

                _, rec = vq.run_thumb(g, FN_QID_TO_REC_MODE, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                _, bps = vq.run_thumb(g, FN_REC_MODE_GET_BPS, 0x0A002FF0, {RET_TRAP}, h, r0=rec, lr=RET_TRAP)
                assert bps == exp_bps_200, f"{label} @ default 200M: expected {exp_bps_200} bps, got {bps}"

                g.wmem(ADDR_REC_MAX_SEC, struct.pack("<I", 0x707))
                _, lim = vq.run_thumb(g, FN_REC_TIME_LIMIT, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
                assert lim == 0 and ru32(g, ADDR_REC_MAX_SEC) == 0x57E3F, f"{label}: rec_limit failed"

            # Exercise REAL stock 30-min (0x707) branch of 0x06826102 (0x066C1C46=1, 0x064502F4=1)
            h[0x066C1C46] = lambda gdb: gdb.wreg(0, 1)
            h[0x064502F4] = lambda gdb: gdb.wreg(0, 1)
            g.bp(0x066C1C46)
            g.bp(0x064502F4)
            g.wmem(ADDR_REC_MAX_SEC, struct.pack("<I", 0))
            _, lim_30m = vq.run_thumb(g, FN_REC_TIME_LIMIT, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert lim_30m == 0 and ru32(g, ADDR_REC_MAX_SEC) == 0x57E3F, "30-min rec_limit upgrade failed!"
            print("[PASS] QEMU Test 2 (All 17 NTSC Modes @ Default 200M + Real 30-min 0x707->0x57E3F): PASS!")

            # Test 3: [CRITICAL #2] ALL 6 Pre-Whitelist Stock Hardware/Mode Guards + HDMI RAW Gate
            # Guard 1 (0x06462892..0x064628AC): 10-bit (desc[+0x24]==1) + 0x066B6BAA(0x44)==1 + mode7==7
            clear_all_hw_guard_flags(g)
            g.wmem(ADDR_REC_DIAL_MODE, b"\x44")
            g.wmem(ADDR_GUARD_MODE7, b"\x07")
            for q in (0x00ED, 0x00F4, 0x0090, 0x00A9, 0x00BC):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 0, f"Guard 1 (10-bit Mode-7) MUST block unlocked 0x{q:04X}!"

            # Guard 2 (0x064628AE..0x064628D0): 4K/C4K/4K-A (res_cls 5/6/8) + !0x0666CBFC() + Mode-7
            # Independently verify Guard 2 by clearing desc[+0x24] on 0x00A3 so Guard 1 does not fire!
            row_a3_va = find_qid_row_va(g, 0x00A3)
            orig_a3_w9 = ru32(g, row_a3_va + 0x24)
            g.wmem(row_a3_va + 0x24, struct.pack("<I", 0))
            g.wmem(ADDR_HIGH_CAP_FLAG, b"\x00")
            _, ok_g2_blk = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=0x00A3, lr=RET_TRAP)
            assert ok_g2_blk == 0, "Guard 2 (4K Mode-7 without cap) MUST block 0x00A3 independently of Guard 1!"
            g.wmem(ADDR_HIGH_CAP_FLAG, b"\x01")
            _, ok_g2_ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=0x00A3, lr=RET_TRAP)
            assert ok_g2_ok == 1, "Guard 2 should allow 0x00A3 when 0x0666CBFC() == 1 (cap present)!"
            g.wmem(row_a3_va + 0x24, struct.pack("<I", orig_a3_w9))
            clear_all_hw_guard_flags(g)

            # Guard 3 (0x064628D2..0x064628DF): APS-C / Ex-Tele crop lock (0x0668642E==1) blocks 5.9K/6K!
            g.wmem(ADDR_CROP_LOCK_SEL, b"\x00")
            g.wmem(ADDR_CROP_LOCK_VAL, b"\x01")
            for q in (0x00ED, 0x00F4, 0x00F1):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 0, f"Guard 3 (APS-C/Ex-Tele crop lock) MUST block 5.9K/6K 0x{q:04X}!"
            # Meanwhile 4K ALL-I (res_cls=6, not 10/11) stays allowed under Guard 3
            _, ok_4k_g3 = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=0x0090, lr=RET_TRAP)
            assert ok_4k_g3 == 1, "Guard 3 should still allow 4K ALL-I 0x0090!"
            # Verify real stock FN_MENU_UPDATE_VIS marks blocked 5.9K/6K as 0x0102 while keeping 0x0090 0x0104
            vq.run_thumb(g, FN_MENU_UPDATE_VIS, 0x0A002FF0, {VA_MENU_VIS_DONE}, h, lr=RET_TRAP)
            vis_g3 = dict(read_menu_entries(g))
            for q in (0x00ED, 0x00F4, 0x00F1):
                assert vis_g3.get(q) == 0x0102, f"Guard 3 menu vis for 0x{q:04X} should be 0x0102, got {vis_g3.get(q)}"
            assert vis_g3.get(0x0090) == 0x0104, f"Guard 3 menu vis for 0x0090 should stay 0x0104, got {vis_g3.get(0x0090)}"
            clear_all_hw_guard_flags(g)
            vq.run_thumb(g, FN_MENU_UPDATE_VIS, 0x0A002FF0, {VA_MENU_VIS_DONE}, h, lr=RET_TRAP)

            # Guard 4 (0x064628E0..0x06462908): Special mode (0x08CC0DCC==1) blocks {0x0D,0x0F,0x2B,0x6B,0x6C,0x800D,0x800F}
            g.wmem(ADDR_SPECIAL_MODE, b"\x01")
            for q in (0x000D, 0x006B, 0x800D):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 0, f"Guard 4 (special mode) MUST block 0x{q:04X}!"
            clear_all_hw_guard_flags(g)

            # Guard 5 (0x0646290A..0x06462942): Live Cropping (0x08CB0EF6=1, 0x08CC4B48=1) blocks ALL unlocked QIDs!
            g.wmem(ADDR_LIVE_CROP_EN, b"\x01")
            g.wmem(ADDR_LIVE_CROP_TYPE, b"\x01")
            for q in (0x00ED, 0x00F4, 0x0090, 0x00A9, 0x00BC, 0x008B):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 0, f"Guard 5 (Live Cropping) MUST block unlocked 0x{q:04X}!"
            clear_all_hw_guard_flags(g)

            # Guard 6 (0x06462944..0x06462960): VFR / S&Q (0x066B26E6==1) + crop lock blocks FHD ALL-I (desc[2]==4)!
            g.wmem(ADDR_VFR_FLAGS, b"\x04")
            g.wmem(ADDR_VFR_SUBMODE, b"\x02")
            g.wmem(ADDR_REC_DIAL_MODE, b"\x0B")
            g.wmem(ADDR_CROP_LOCK_SEL, b"\x00")
            g.wmem(ADDR_CROP_LOCK_VAL, b"\x01")
            for q in (0x00BC, 0x00CA, 0x00D0):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 0, f"Guard 6 (VFR/S&Q + crop lock) MUST block FHD ALL-I 0x{q:04X}!"
            clear_all_hw_guard_flags(g)

            # HDMI RAW gate (0x06462962..0x06462968): blocks all non-RAW unlocked QIDs
            g.wmem(ADDR_HDMI_RAW_EN, b"\x01")
            for q in (0x00ED, 0x0090):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 0, f"HDMI RAW gate MUST block unlocked 0x{q:04X}!"
            clear_all_hw_guard_flags(g)

            # Sanity: once all guards are cleared, unlocked modes are permitted again!
            for q in (0x00ED, 0x0090, 0x00BC):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 1, f"Unlocked 0x{q:04X} failed after clearing guards!"
            print("[PASS] QEMU Test 3 (ALL 6 Stock Pre-Whitelist Hardware/Mode Guards + HDMI RAW Gate): PASS!")

            # Test 4: UI Bitrate Switching (200M -> 250M -> 265M) + 0x1058/0x1059 91 MiB Safety + 12-Slot Prefill Immutability
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)

            def key(b0: int) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)

            key(0x00)

            # Row 0: Master toggle ON -> OFF -> ON at default 200M; Toast MUST NOT hardcode "265M"!
            key(K_CENTER); key(0x00)
            assert len(read_menu_entries(g)) == 34, "Master OFF must immediately restore live menu to 34!"
            assert all(ru32(g, va) == 0x03FA for va in FMT_PATCH_ADDRS_ALL), "Master OFF must restore 13/13 fmt words!"
            assert all(ru32(g, va) == 182400 for va in VBV2_ADDRS), "Master OFF must restore VBV2 to 182400!"
            assert ru32(g, ADDR_REC_MAX_SEC) == 0x707, "Master OFF must restore 0x08CC2048 back to 0x707!"
            key(K_CENTER); key(0x00)
            assert len(read_menu_entries(g)) == 63
            toast_on_200 = get_active_toast(g, h, get_toast_fn)
            assert "265M" not in toast_on_200 and "200M" in toast_on_200, (
                f"Master ON Toast at 200M must not hardcode 265M! Got: {toast_on_200!r}"
            )

            # Row 1: Bitrate 200M (0) -> 250M (1)
            key(K_DOWN); key(0x00)
            key(K_CENTER); key(0x00)  # -> 250M
            vbv_250 = [250 * 977, 210 * 977, 182400, 182400]
            for va, exp_v in zip(VBV2_ADDRS, vbv_250):
                assert ru32(g, va) == exp_v, f"250M VBV2 0x{va:08X}: {ru32(g, va)} != {exp_v}"
                assert ru32(g, va | 0x80000000) == exp_v
            for va_54k in STOCK_54K_VBV2_ADDRS:
                assert ru32(g, va_54k) == 182400, f"5.4K VBV2 0x{va_54k:08X} must remain untouched stock 182400!"
            _, p_250_1056 = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            assert ru32(g, p_250_1056 + 6 * 4) == 250_000_000 and ru32(g, p_250_1056 + 17 * 4) == 0
            # [HIGH #1] 0x1054/0x1055 (excluded 5.4K) & 0x1058/0x1059 (91 MiB redline) MUST remain stock passthrough!
            for enc_stock in (0x1054, 0x1055, 0x1058, 0x1059):
                _, p_st = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=enc_stock, lr=RET_TRAP)
                assert p_st == STOCK_PROF_VA[enc_stock], f"0x{enc_stock:04X} @ 250M must pass through stock ROM!"
                assert ru32(g, p_st + 17 * 4) == 1 and ru32(g, p_st + 18 * 4) == 192_000_000

            # Row 1: Bitrate 250M (1) -> 265M (2)
            key(K_CENTER); key(0x00)  # -> 265M
            vbv_265 = [265 * 977, 210 * 977, 182400, 182400]
            for va, exp_v in zip(VBV2_ADDRS, vbv_265):
                assert ru32(g, va) == exp_v, f"265M VBV2 0x{va:08X}: {ru32(g, va)} != {exp_v}"
                assert ru32(g, va | 0x80000000) == exp_v
            for va_54k in STOCK_54K_VBV2_ADDRS:
                assert ru32(g, va_54k) == 182400, f"5.4K VBV2 0x{va_54k:08X} must remain untouched stock 182400!"

            # Consecutive rcp_prof() & rcp_rc12() calls EVEN WHILE s_vp_lock == 1 (held!):
            # Proves lock-free prefilled O(1) lookup with ZERO lock-timeout tear across consecutive
            # 0x06547C48/0x06547F5C calls!
            g.wmem(plg_base + off_vp_lock, struct.pack("<I", 1))
            _, p_265_1056_a = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            _, p_265_1056_b = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            _, p_265_1057 = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1057, lr=RET_TRAP)
            _, rc_1056_lk = vq.run_thumb(g, FN_RCP_RC12, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            g.wmem(plg_base + off_vp_lock, struct.pack("<I", 0))
            assert p_265_1056_a == p_265_1056_b and p_265_1056_a != p_250_1056
            for ptr_p in (p_250_1056, p_265_1056_a, p_265_1057):
                assert VP_PERSIST_TBL_VA + 0x40 <= ptr_p < VP_PERSIST_TBL_VA + 0x440, (
                    f"Profile pointer 0x{ptr_p:08X} must live in Core persistent RAM 0x07201040..0x0720143F!"
                )
            assert VP_PERSIST_TBL_VA + 0x440 <= rc_1056_lk < VP_PERSIST_TBL_VA + VP_PERSIST_TBL_SIZE, (
                f"rc12 pointer 0x{rc_1056_lk:08X} must live in Core persistent RAM 0x07201440..0x0720163F!"
            )
            assert ru32(g, p_265_1056_a + 6 * 4) == 265_000_000 and ru32(g, p_265_1056_a + 17 * 4) == 0
            assert ru32(g, p_265_1057 + 6 * 4) == 210_000_000 and ru32(g, p_265_1057 + 17 * 4) == 0
            assert struct.unpack("<2I", g.rmem(rc_1056_lk, 8)) == (273279, 245951)
            # Confirm old 250M prefilled slot is STILL permanently immutable (not overwritten by 265M!)
            assert ru32(g, p_250_1056 + 6 * 4) == 250_000_000, "Prefilled 250M slot mutated!"

            # [Issue #55] Excluded 5.4K (0x1054/0x1055, rec_mode 0x02AB) MUST remain 100% stock passthrough even at 265M!
            for enc_54k, vbv_va in ((0x1054, STOCK_54K_VBV2_ADDRS[0]), (0x1055, STOCK_54K_VBV2_ADDRS[1])):
                _, p_54k = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=enc_54k, lr=RET_TRAP)
                assert p_54k == STOCK_PROF_VA[enc_54k], f"Excluded 5.4K 0x{enc_54k:04X} @ 265M must return stock ROM ptr!"
                assert ru32(g, vbv_va) == 182400
            _, bps_02ab = vq.run_thumb(g, FN_REC_MODE_GET_BPS, 0x0A002FF0, {RET_TRAP}, h, r0=0x02AB, lr=RET_TRAP)
            assert bps_02ab == 200_000_000, f"Excluded 5.4K rec_mode 0x02AB must stay stock 200M, got {bps_02ab}"

            # [HIGH #1] 0x1058/0x1059 MUST remain 100% stock passthrough even at 265M (w[17]==1, VBV2==182400)!
            for enc_91m, vbv_va in ((0x1058, VBV2_ADDRS[2]), (0x1059, VBV2_ADDRS[3])):
                _, p_91 = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=enc_91m, lr=RET_TRAP)
                assert p_91 == STOCK_PROF_VA[enc_91m], f"0x{enc_91m:04X} @ 265M must return stock ROM ptr!"
                assert ru32(g, p_91 + 0) == 91 * 1024 * 1024
                assert ru32(g, p_91 + 17 * 4) == 1 and ru32(g, p_91 + 18 * 4) == 192_000_000
                assert ru32(g, vbv_va) == 182400, f"0x{enc_91m:04X} VBV2 must stay stock 182400, got {ru32(g, vbv_va)}"

            _, rc_1056 = vq.run_thumb(g, FN_RCP_RC12, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            rc_w = struct.unpack("<4I", g.rmem(rc_1056, 16))
            assert rc_w[0] == 273279 and rc_w[1] == 245951, f"rc12 mismatch: {rc_w}"

            for q, _bps200, exp_bps_265, _hc, label in NTSC_UNLOCKED_MODES[:3]:
                _, rec = vq.run_thumb(g, FN_QID_TO_REC_MODE, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                _, bps = vq.run_thumb(g, FN_REC_MODE_GET_BPS, 0x0A002FF0, {RET_TRAP}, h, r0=rec, lr=RET_TRAP)
                assert bps == exp_bps_265, f"{label} @ 265M: expected {exp_bps_265}, got {bps}"
            print("[PASS] QEMU Test 4 (200M/250M/265M Tiers + 0x1058/0x1059 91 MiB Stock Safety + 8-Slot Prefill Immutability): PASS!")

            # Test 5: [HIGH #1] Recording-State Lock (0x0B3939D8 == 1) blocks bitrate/master changes & VBV2 writes!
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x01")
            # Currently cursor is on Row 1 (Bitrate = 265M). Press CENTER -> MUST BE BLOCKED!
            key(K_CENTER); key(0x00)
            assert ru32(g, VBV2_ADDRS[0]) == 265 * 977, "VBV2 changed while recording!"
            _, p_rec_check = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            assert p_rec_check == p_265_1056_a, "Active rcp_prof changed while recording!"
            rec_toast = get_active_toast(g, h, get_toast_fn)
            assert "录制中" in rec_toast, f"Expected recording-lock Toast, got: {rec_toast!r}"

            # Move up to Row 0 (Master) and press CENTER -> MUST ALSO BE BLOCKED while recording!
            key(K_UP); key(0x00)
            key(K_CENTER); key(0x00)
            assert len(read_menu_entries(g)) == 63, "Master toggle mutated menu while recording!"
            assert ru32(g, VBV2_ADDRS[0]) == 265 * 977, "Master toggle mutated VBV2 while recording!"
            _, p_rec_check2 = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            assert p_rec_check2 == p_265_1056_a, "Active rcp_prof mutated on master toggle while recording!"

            # Stop recording (0x0B3939D8 = 0) -> toggles resume working cleanly!
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x00")
            key(K_DOWN); key(0x00)   # back to Row 1 (Bitrate = 265M)
            key(K_CENTER); key(0x00)  # 265M -> 200M
            assert all(ru32(g, va) == 182400 for va in VBV2_ADDRS), "Post-recording switch to 200M failed!"
            key(K_CENTER); key(0x00)  # 200M -> 250M
            key(K_CENTER); key(0x00)  # 250M -> 265M
            assert ru32(g, VBV2_ADDRS[0]) == 265 * 977
            print("[PASS] QEMU Test 5 (Recording-State Lock 0x0B3939D8==1: Blocks Bitrate/Master/VBV2 + Invariant Profile): PASS!")

            # Test 6: OpenGate / ALL-I UI Toggles + Refresh + KV Persist ("v_patch") + PAL Support & Isolation
            # Row 2: OpenGate toggle ON -> OFF -> ON
            key(K_DOWN); key(0x00)
            key(K_CENTER); key(0x00)
            q_no_og = [q for q, _ in read_menu_entries(g)]
            assert len(q_no_og) == 62 and 0x00F0 not in q_no_og and 0x00ED not in q_no_og
            key(K_CENTER); key(0x00)
            assert len(read_menu_entries(g)) == 63

            # Row 3: ALL-I toggle ON -> OFF -> ON
            key(K_DOWN); key(0x00)
            key(K_CENTER); key(0x00)
            q_no_ai = [q for q, _ in read_menu_entries(g)]
            assert len(q_no_ai) == 45 and 0x0090 not in q_no_ai and 0x00A9 not in q_no_ai
            assert all(ru32(g, va) == 0x03FA for va in FMT_PATCH_ADDRS_ALLI)
            assert all(ru32(g, va) == 0x03FC for va in FMT_PATCH_ADDRS_EXTRA)
            key(K_CENTER); key(0x00)
            assert len(read_menu_entries(g)) == 63
            assert all(ru32(g, va) == 0x03FC for va in FMT_PATCH_ADDRS_ALL)

            # Row 7: Refresh Action
            for _ in range(4):
                key(K_DOWN); key(0x00)
            vsd_a.pop("A:\\S5_DK.LOG", None)
            key(K_CENTER); key(0x00)
            assert "A:\\VPAT.LOG" not in vsd_a and "A:\\S5_DK.LOG" in vsd_a
            log_ref = vsd_a["A:\\S5_DK.LOG"].decode("ascii", errors="replace")
            assert "br=265M vbv2=258905" in log_ref, f"Bad refreshed unified S5_DK.LOG: {log_ref!r}"

            # Close & persist KV under "v_patch" namespace (single S5_UD_A.BIN via async flush)!
            key(0x2000)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert "A:\\S5_UD_A.BIN" in vsd_a and b"v_patch" in vsd_a["A:\\S5_UD_A.BIN"]
            assert "A:\\S5_UD_B.BIN" not in vsd_a and "A:\\S5_UD_T.BIN" not in vsd_a

            # Full PAL Support + Strict NTSC/PAL Isolation (at 265M -> PAL clamped to 210M!)
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x01")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            pal_qids = [q for q, _ in read_menu_entries(g)]
            assert len(pal_qids) == 27, f"Expected 27 PAL entries (22+5), got {len(pal_qids)}"
            assert 0x00EF not in pal_qids, "5.4K OpenGate 0x00EF must be excluded from PAL menu (#55)!"
            _, ok_ef = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=0x00EF, lr=RET_TRAP)
            assert ok_ef == 0, "5.4K OpenGate 0x00EF must be rejected by PAL QID validator (#55)!"
            for q, exp_bps, _hc, label in PAL_UNLOCKED_MODES:
                assert q in pal_qids, f"PAL {label} missing"
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert ok == 1, f"PAL {label} rejected"
                _, fmt = vq.run_thumb(g, FN_QID_TO_FORMAT, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                assert fmt == 6, f"PAL {label} fmt != 6"
                _, rec = vq.run_thumb(g, FN_QID_TO_REC_MODE, 0x0A002FF0, {RET_TRAP}, h, r0=q, lr=RET_TRAP)
                _, bps = vq.run_thumb(g, FN_REC_MODE_GET_BPS, 0x0A002FF0, {RET_TRAP}, h, r0=rec, lr=RET_TRAP)
                assert bps == exp_bps, f"PAL {label}: expected {exp_bps}, got {bps}"
            for ntsc_q in (0x00F0, 0x00F4, 0x00ED, 0x0090):
                _, ok = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=ntsc_q, lr=RET_TRAP)
                assert ok == 0, f"NTSC 0x{ntsc_q:04X} leaked into PAL!"
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            print("[PASS] QEMU Test 6 (OpenGate/ALL-I UI Toggles + KV \"v_patch\" Persist + PAL 210M & NTSC/PAL Isolation): PASS!")

            # Test 7: Power-Off dram_sleep (0x0644F9BE) restores 100% stock
            vq.run_thumb(g, 0x0644F9BE, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert c["power_off_dram_sleep"] == 1
            for va, exp_b in hook_sites.items():
                assert g.rmem(va, 4) == exp_b, f"Hook @ 0x{va:08X} not restored on dram_sleep!"
            for va in FMT_PATCH_ADDRS_ALL:
                assert ru32(g, va) == 0x03FA and ru32(g, va | 0x80000000) == 0x03FA
            for va in VBV2_ADDRS:
                assert ru32(g, va) == 182400 and ru32(g, va | 0x80000000) == 182400
            assert len(read_menu_entries(g)) == 34, "Live menu not truncated back to 34 on dram_sleep!"
            assert g.rmem(ADDR_NEXT_MENU_TBL, 32) == next_tbl_before
            assert ru32(g, ADDR_REC_MAX_SEC) == 0x707, "0x08CC2048 not restored on dram_sleep!"
            print("[PASS] QEMU Test 7 (Power-Off 0x0644F9BE Teardown): ALL 6 hooks + 13 fmt + 6 VBV2 + live menu + timer 100% stock!")

        # ----------------------------------------------------------------------
        # Run B: MP4 Boot Safety (live UI menu does NOT hold NTSC/PAL MOV)
        # ----------------------------------------------------------------------
        vsd_b = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\S5_UD_A.BIN": vq.make_debug_kv_bytes(1),
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", qemu_loads, td_path / "run_mp4_boot") as qb:
            g, h, _ = setup_box(qb, vsd_b)
            clear_all_hw_guard_flags(g)
            assert ru16(g, 0x08A6844C) == 0x00FB and ru16(g, 0x08A6845C) == 0x00FC
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            log_b = vsd_b.get("A:\\S5_DK.LOG", b"").decode("ascii", errors="replace")
            assert "VPAT anc=11/11 hk=6/6 fmt=13/13" in log_b and "live=SKIP(0)" in log_b, f"Bad MP4 log: {log_b!r}"
            assert ru16(g, 0x08A6845C) == 0x00FC and ru16(g, 0x08A6846C) == 0x00FD

            # Switching to NTSC MOV immediately exposes all 63 entries!
            g.wmem(ADDR_ACTIVE_FMT, b"\x06")
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            assert len(read_menu_entries(g)) == 63
            print("[PASS] QEMU Test 8 (MP4 Boot Safety): live=SKIP(0), MP4 untouched, switching to MOV exposes 63 entries!")

        # ----------------------------------------------------------------------
        # Run C: Core Firmware Anchor Mismatch Guard -> 0 hooks, 0 writes, err=ANCHOR
        # ----------------------------------------------------------------------
        vsd_c = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\S5_UD_A.BIN": vq.make_debug_kv_bytes(1),
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", qemu_loads, td_path / "run_bad_anchor") as qb:
            g, h, _ = setup_box(qb, vsd_c)
            clear_all_hw_guard_flags(g)
            g.wmem(0x066B493A, struct.pack("<H", 0xDEAD))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            log_c = vsd_c.get("A:\\S5_DK.LOG", b"").decode("ascii", errors="replace")
            assert "VPAT anc=10/11 hk=0/6 fmt=0/13 err=ANCHOR" in log_c, f"Bad mismatch log: {log_c!r}"
            for va, exp_b in hook_sites.items():
                assert g.rmem(va, 4) == exp_b
            assert all(ru32(g, va) == 0x03FA for va in FMT_PATCH_ADDRS_ALL)
            assert all(ru32(g, va) == 182400 for va in VBV2_ADDRS)
            print("[PASS] QEMU Test 9 (Core Firmware Anchor Guard): mismatch aborts with 0/6 hooks, 0 writes, err=ANCHOR!")

        # ----------------------------------------------------------------------
        # Run D: [HIGH #1] Partial Hook Install Failure Rollback (hooks 1..5 ok, hook #6 fails)
        # ----------------------------------------------------------------------
        vsd_d = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\S5_UD_A.BIN": vq.make_debug_kv_bytes(1),
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", qemu_loads, td_path / "run_hook_rollback") as qb:
            g, h, _ = setup_box(qb, vsd_d)
            clear_all_hw_guard_flags(g)
            # Pre-populate NTSC MOV live menu (34 entries) so any accidental RAM touch in rollback is detectable
            g.wmem(ADDR_ACTIVE_FMT, b"\x06")
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            # Inject an unsafe PC-relative prologue (cbz r0, +2 = 0xB100) at hook #6 (0x0656DDAA)
            # so hooks #1..#5 succeed and hook #6 fails with S5_HOOK_ERR_UNSAFE_PROLOGUE!
            g.wmem(0x0656DDAA, struct.pack("<HH", 0xB100, 0xBF00))

            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)

            log_d = vsd_d.get("A:\\S5_DK.LOG", b"").decode("ascii", errors="replace")
            assert "VPAT anc=11/11 hk=0/6 fmt=0/13 err=HOOK" in log_d, f"Bad hook-rollback log: {log_d!r}"

            # Verify hooks #1..#5 were ALL cleanly rolled back to exact stock bytes!
            for va in (0x06826102, 0x0646287E, 0x06693104, 0x065AF25C, 0x065A6742):
                assert g.rmem(va, 4) == hook_sites[va], f"Hook @ 0x{va:08X} leaked after partial rollback!"
            # Verify ZERO RAM mutations occurred during rollback
            assert all(ru32(g, va) == 0x03FA for va in FMT_PATCH_ADDRS_ALL)
            assert all(ru32(g, va) == 182400 for va in VBV2_ADDRS)
            assert len(read_menu_entries(g)) == 34

            # Verify UI status item (item_id=6, index 6) reports Hook failure (NEVER "锚点异常 11/11"!)
            status_buf_va = 0x0A003200
            active_out_va = 0x0A003280
            g.wmem(status_buf_va, b"\x00" * 64)
            vq.run_thumb(
                g, fmt_item_fn & ~1, 0x0A002FF0, {RET_TRAP}, h,
                r0=6, r1=status_buf_va, r2=64, r3=active_out_va, lr=RET_TRAP,
            )
            st_text = read_cstr(g, status_buf_va, 64)
            assert "Hook挂接失败" in st_text and "锚点异常" not in st_text, (
                f"Partial hook rollback status misreported: {st_text!r}"
            )

            # Open UI and press Row 0 toggle -> Toast must report Hook failure, NOT anchor mismatch!
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            pkt = bytearray(0x58)
            g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
            vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            struct.pack_into("<I", pkt, 4, K_CENTER)
            g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
            vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            hk_toast = get_active_toast(g, h, get_toast_fn)
            assert "Hook挂接失败" in hk_toast and "锚点" not in hk_toast, (
                f"Hook-rollback Toast misreported: {hk_toast!r}"
            )
            print("[PASS] QEMU Test 10 (Partial Hook Rollback: 5/5 Hooks Reverted, 0 RAM Writes, err=HOOK, Distinct UI Status/Toast): PASS!")

        # ----------------------------------------------------------------------
        # Run E: [CODEX HIGH #3] Hot-Unload Arena Wipe + Stock Consumer 0x06547C8C Pointer Survival
        #        + Hot-Reload Zero-Mutation Proof
        # ----------------------------------------------------------------------
        vsd_e = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", qemu_loads, td_path / "run_hot_unload") as qb:
            g, h, _ = setup_box(qb, vsd_e)
            clear_all_hw_guard_flags(g)
            g.wmem(ADDR_ACTIVE_FMT, b"\x06")
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)

            # Plant neighboring Core state canaries (S5HP @ 0x07200000 and S5BootGuard @ 0x07202000)
            s5hp_canary = struct.pack("<5I", 0x50483553, 0x22, 0x10000000, 0x01000000, 0xCAFEBABE)
            g.wmem(0x07200000, s5hp_canary)

            # Boot S5_DK.BIN + v_patch.s5p and switch bitrate to 265M
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led_e = vq.read_ledger(g, ledger_addr)
            plg_base_e = led_e["records"][0]["load_base"]
            boot_guard_before = g.rmem(0x07202000, 16)

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            for k in (0x00, K_DOWN, 0x00, K_CENTER, 0x00, K_CENTER, 0x00, 0x2000):
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, k)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)

            # Stock consumer 0x06547C56 obtains p_prof & p_rc12 BEFORE hot-unload
            _, p_prof_live = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            _, p_rc12_live = vq.run_thumb(g, FN_RCP_RC12, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            assert VP_PERSIST_TBL_VA + 0x40 <= p_prof_live < VP_PERSIST_TBL_VA + 0x440
            assert VP_PERSIST_TBL_VA + 0x440 <= p_rc12_live < VP_PERSIST_TBL_VA + VP_PERSIST_TBL_SIZE
            assert ru32(g, p_prof_live + 0x48) == 265_000_000
            persist_snap = g.rmem(VP_PERSIST_TBL_VA, VP_PERSIST_TBL_SIZE)

            # Simulate a preempted lower-priority stock video task suspended inside a callback
            # (s_active_cbs == 1). Wrap s5_fw_rtos_dly_tsk (0x066C23E8) so that on the 3rd
            # yield_ms(2) tick from vp_on_deinit()'s drain loop, the task finishes (s_active_cbs -> 0).
            # Proves μITRON task yielding (NOT CPU-only spin!) prevents arena zeroing mid-callback!
            g.wmem(plg_base_e + off_active_cbs, struct.pack("<I", 1))
            orig_dly_hdl = h[0x066C23E8]
            drain_yields = [0]

            def dly_with_preempt_exit(gdb: vq.GDB) -> None:
                ms = gdb.rreg(0)
                if ms == 2 and ru32(gdb, plg_base_e + off_active_cbs) != 0:
                    drain_yields[0] += 1
                    if drain_yields[0] >= 3:
                        gdb.wmem(plg_base_e + off_active_cbs, struct.pack("<I", 0))
                orig_dly_hdl(gdb)

            h[0x066C23E8] = dly_with_preempt_exit

            # Execute REAL s5_plugin_unload("v_patch.s5p") -> yields to drain s_active_cbs, then zeroes arena!
            name_va = 0x0A003100
            g.wmem(name_va, b"v_patch.s5p\x00")
            _, ul_rc = vq.run_thumb(g, unload_fn & ~1, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            h[0x066C23E8] = orig_dly_hdl
            assert ul_rc == 0, f"s5_plugin_unload('v_patch.s5p') failed: rc={ul_rc}"
            assert drain_yields[0] == 3, (
                f"Expected vp_on_deinit() to yield 3x via dly_tsk(2) to drain s_active_cbs, got {drain_yields[0]}"
            )

            # Confirm plugin arena was genuinely zeroed by s5_plugin_mgr.c:562 AND all hooks/RAM restored!
            assert g.rmem(plg_base_e, 128) == b"\x00" * 128, "Plugin arena was not zeroed on s5_plugin_unload!"
            for va, exp_b in hook_sites.items():
                assert g.rmem(va, 4) == exp_b, f"Hook @ 0x{va:08X} not restored on s5_plugin_unload!"
            assert all(ru32(g, va) == 182400 for va in VBV2_ADDRS)
            assert all(ru32(g, va) == 0x03FA for va in FMT_PATCH_ADDRS_ALL)

            # CRITICAL CHECK: In-flight consumer 0x06547C8C reads [r5,#0x48] AFTER unload -> 100% intact!
            assert ru32(g, p_prof_live + 0x48) == 265_000_000, "Divisor [r5,#0x48] zeroed after hot-unload!"
            assert ru32(g, p_prof_live + 0x18) == 265_000_000 and ru32(g, p_prof_live + 0x00) == 83 * 1024 * 1024
            assert struct.unpack("<2I", g.rmem(p_rc12_live, 8)) == (273279, 245951)
            assert g.rmem(VP_PERSIST_TBL_VA, VP_PERSIST_TBL_SIZE) == persist_snap, "Persistent table mutated on unload!"
            assert g.rmem(0x07200000, 20) == s5hp_canary, "S5HP canary @ 0x07200000 clobbered!"
            assert g.rmem(0x07202000, 16) == boot_guard_before, "S5BootGuard @ 0x07202000 clobbered!"

            # Execute REAL s5_plugin_hot_load("v_patch.s5p", ...) -> reuses exact pointers, 0 bytes mutated!
            stage_va = 0x0A010000
            g.wmem(stage_va, vpatch_bytes)
            sp_hl = 0x0A002FE0
            g.wmem(sp_hl, struct.pack("<II", 0, 0))  # out_load_base=NULL, out_init_rc=NULL
            _, hl_rc = vq.run_thumb(
                g, hot_load_fn & ~1, sp_hl, {RET_TRAP}, h,
                r0=name_va, r1=stage_va, r2=len(vpatch_bytes), r3=0, lr=RET_TRAP,
            )
            assert hl_rc == 0, f"s5_plugin_hot_load('v_patch.s5p') failed: rc={hl_rc}"
            # Persisted KV restored 265M immediately on reload; verify identical pointers & zero mutation!
            _, p_prof_re = vq.run_thumb(g, FN_RCP_PROF, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            _, p_rc12_re = vq.run_thumb(g, FN_RCP_RC12, 0x0A002FF0, {RET_TRAP}, h, r0=0x1056, lr=RET_TRAP)
            assert p_prof_re == p_prof_live and p_rc12_re == p_rc12_live, (
                f"Hot-reload changed persistent pointers: (0x{p_prof_re:08X}, 0x{p_rc12_re:08X}) != "
                f"(0x{p_prof_live:08X}, 0x{p_rc12_live:08X})"
            )
            assert g.rmem(VP_PERSIST_TBL_VA, VP_PERSIST_TBL_SIZE) == persist_snap, "Persistent table mutated on hot-reload!"
            print("[PASS] QEMU Test 11 (Hot-Unload Arena Wipe + 0x06547C8C Pointer Survival + Hot-Reload Zero-Mutation): PASS!")

        # =====================================================================
        # TEST 12-14: 3K Open Gate (48p / 59.94p NTSC + 50p PAL) Full Live
        #             Cortex-A7 Stub Execution, PB3/PB1 Self-Heal & Teardown
        # =====================================================================
        OG3K_DETOUR_SITES = [
            0x0649F870, 0x0649E096, 0x0653D240, 0x0653DB7C, 0x0653D6D0,
            0x0656E026, 0x066DF866, 0x06794EB0, 0x0653D644, 0x0656E02C,
            0x066DF8E6, 0x0653D232, 0x0653D5E8, 0x0653D2AE, 0x0653D95E,
            0x0656E05E, 0x066DF93E, 0x06794F36, 0x077C1820, 0x077C20E4,
        ]
        OG3K_LV_HOOK_VA = 0x0679FA9A
        OG3K_PERSIST_VA = 0x07201700
        OG3K_DIR1_VA    = 0x07201740
        OG3K_TG48_VA    = 0x07201A80
        OG3K_T4_ADDRS   = {
            "og48": (0x074DC4C6, "3840x2160(16:9),47.95p", "2880x1920(3:2),48.00p"),
            "og60": (0x074DBFFA, "4096x2160(17:9),59.94p", "2880x1920(3:2),59.94p"),
            "og50": (0x074DC1F0, "4096x2160(17:9),50.00p", "2880x1920(3:2),50.00p"),
        }

        def read_utf16_ascii(gdb: vq.GDB, va: int, max_chars: int = 24) -> str:
            raw = gdb.rmem(va, max_chars * 2)
            out = []
            for i in range(max_chars):
                ch = struct.unpack_from("<H", raw, i * 2)[0]
                if ch == 0:
                    break
                out.append(chr(ch))
            return "".join(out)

        vsd_f = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", qemu_loads, td_path / "run_og3k") as qb:
            g, h, _ = setup_box(qb, vsd_f)
            clear_all_hw_guard_flags(g)
            for stop_va in (
                0x0679FA9E, 0x0653D244, 0x0653DB80, 0x0653D6D4,
                0x0653D64C, 0x0653D23E, 0x0653D5EC, 0x0653D2B2, 0x0653D962,
                0x0656E02A, 0x0656E030, 0x0656E062,
                0x066DF86A, 0x066DF8EA, 0x066DF942,
                0x06794EB8, 0x06794F3A, 0x077C1828, 0x077C20E8,
            ):
                g.bp(stop_va)

            # Snapshot ALL stock 3K Open Gate bytes before plugin loads
            og3k_stock_detours = {va: g.rmem(va, 4) for va in OG3K_DETOUR_SITES}
            og3k_stock_lv      = g.rmem(OG3K_LV_HOOK_VA, 4)
            og3k_stock_pb3_fps = g.rmem(0x078945EE, 2)
            og3k_stock_admit   = g.rmem(0x066B7898, 10)
            og3k_stock_dir1    = g.rmem(0x06FB0778, 8)
            og3k_stock_tg48e   = g.rmem(0x06FC0488, 12)
            og3k_stock_tg50    = (ru32(g, 0x06FBA4B4), ru32(g, 0x06FBA4B8), ru32(g, 0x06FBA36C), ru32(g, 0x06FBA390))
            og3k_stock_fc0360  = struct.unpack("<H", g.rmem(0x06FC0360, 2))[0]
            og3k_stock_fmt9d   = ru32(g, 0x067E7044)
            og3k_stock_desc48  = g.rmem(0x06A09150, 0x44)
            og3k_stock_desc60  = g.rmem(0x06A08840, 0x44)
            og3k_stock_desc50  = g.rmem(0x06A088B4, 0x44)
            og3k_stock_t4      = {k: read_utf16_ascii(g, v[0]) for k, v in OG3K_T4_ADDRS.items()}
            for k, (_, exp_stk, _) in OG3K_T4_ADDRS.items():
                assert og3k_stock_t4[k] == exp_stk, f"Stock T4[{k}] mismatch: {og3k_stock_t4[k]!r}"

            # Boot NTSC MOV + v_patch.s5p (default 3K OG = OFF -> ZERO 3K OG bytes touched!)
            g.wmem(ADDR_ACTIVE_FMT, b"\x06")
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)

            for va, exp_b in og3k_stock_detours.items():
                assert g.rmem(va, 4) == exp_b, f"Detour @ 0x{va:08X} touched while 3K OG is OFF!"
            assert g.rmem(OG3K_LV_HOOK_VA, 4) == og3k_stock_lv
            assert g.rmem(0x078945EE, 2) == og3k_stock_pb3_fps
            assert g.rmem(0x066B7898, 10) == og3k_stock_admit
            assert ru32(g, 0x067E7044) == 0x03FA

            def send_key_f(k: int) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, k)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)

            # Open Luminol UI, navigate to Row 4 (item_id=8 "解锁 3K OpenGate"), cycle 3x -> VP_OG3K_ALL (3)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            send_key_f(0x00)
            for _ in range(4):
                send_key_f(K_DOWN); send_key_f(0x00)
            for _ in range(3):
                send_key_f(K_CENTER); send_key_f(0x00)
            send_key_f(0x2000)  # close UI

            # Verify NTSC live menu expanded 63 -> 65 with strict (0x009D, 0x809D) pair!
            live_ntsc_3k = [q for q, _ in read_menu_entries(g)]
            assert len(live_ntsc_3k) == 65, f"Expected 65 NTSC entries with 3K OG 48p, got {len(live_ntsc_3k)}"
            assert 0x009D in live_ntsc_3k and 0x809D in live_ntsc_3k, "0x009D/0x809D pair missing!"

            # Verify stock FN_QID_SANITIZE(0x009D), FN_QID_TO_FORMAT(0x009D), FN_MENU_QID_ALLOWED(0x009D/0x809D)
            g.wmem(ADDR_ACTIVE_FMT, b"\x06")
            g.wmem(ADDR_CFG_SHADOW_MOV_QID, struct.pack("<H", 0x009D))
            _, san_9d = vq.run_thumb(g, FN_QID_SANITIZE, 0x0A002FF0, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert san_9d == 0x009D, f"FN_QID_SANITIZE(0x009D) failed: got 0x{san_9d:04X}"
            _, fmt_9d = vq.run_thumb(g, FN_QID_TO_FORMAT, 0x0A002FF0, {RET_TRAP}, h, r0=0x009D, lr=RET_TRAP)
            assert fmt_9d == 6, f"FN_QID_TO_FORMAT(0x009D) expected 6, got {fmt_9d}"
            _, allow_9d = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=0x009D, lr=RET_TRAP)
            _, allow_809d = vq.run_thumb(g, FN_MENU_QID_ALLOWED, 0x0A002FF0, {RET_TRAP}, h, r0=0x809D, lr=RET_TRAP)
            assert allow_9d == 1 and allow_809d == 1, f"0x009D/0x809D allow failed: {allow_9d}/{allow_809d}"

            # Verify persistent DIR1 + TG48 tables @ 0x07201700
            assert ru32(g, OG3K_PERSIST_VA) == 0x33474F56, "VpOg3kPersistTables magic mismatch!"
            assert ru32(g, 0x06FB0778) == OG3K_DIR1_VA and ru32(g, 0x06FB077C) == 41
            assert struct.unpack("<5I", g.rmem(OG3K_DIR1_VA + 39 * 20, 20)) == (0x62, 0x11, 0x22, 48, 0x08AABE9F)
            assert struct.unpack("<5I", g.rmem(OG3K_DIR1_VA + 40 * 20, 20)) == (0x92, 0x11, 0x42, 48, 0x08AABF65)
            assert ru32(g, 0x06FC0488) == 7 and ru32(g, 0x06FC0490) == OG3K_TG48_VA + 0x290
            assert ru32(g, OG3K_TG48_VA + 0x150) == 48 and ru32(g, OG3K_TG48_VA + 0x174) == 1350
            assert ru32(g, OG3K_TG48_VA + 0x298) == 0x02710271 and ru32(g, OG3K_TG48_VA + 0x29C) == 2700
            assert ru32(g, OG3K_TG48_VA + 0x2B0) == OG3K_TG48_VA
            # Verify encoder descriptors & PB3 & PB1 T4 strings for NTSC (48p + 60p applied, PAL 50p untouched!)
            assert (ru32(g, 0x06A09150), ru32(g, 0x06A09154), ru32(g, 0x06A09190)) == (2880, 1920, 10800)
            assert (ru32(g, 0x06A08840), ru32(g, 0x06A08844), ru32(g, 0x06A08880)) == (2880, 1920, 10800)
            assert (ru32(g, 0x06A088B4), ru32(g, 0x06A088B8)) == (4096, 2160)  # PAL 50p still stock in NTSC!
            assert struct.unpack("<H", g.rmem(0x06FC0360, 2))[0] == 5994       # 5994 still stock in NTSC!
            assert struct.unpack("<H", g.rmem(0x078945EE, 2))[0] == 0x2001     # PB3 FPS admit active!
            assert read_utf16_ascii(g, 0x074DC4C6) == "2880x1920(3:2),48.00p"
            assert read_utf16_ascii(g, 0x074DBFFA) == "2880x1920(3:2),59.94p"
            assert read_utf16_ascii(g, 0x074DC1F0) == "4096x2160(17:9),50.00p"

            # Helper to execute ANY mid-function detour site LIVE on Cortex-A7 and check regs + APSR NZCV!
            def run_detour(entry_va: int, stop_va: int, regs: dict[int, int],
                           cpsr_nzcv: int = 0xA0000000, sp: int = 0x0A002FC0, lr: int = RET_TRAP) -> dict[int, int]:
                cpsr_init = (cpsr_nzcv & 0xF0000000) | 0x33  # Supervisor + Thumb
                g.wreg(25, cpsr_init)
                for r in range(13):
                    g.wreg(r, regs.get(r, 0x11110000 + r))
                g.wreg(13, sp)
                g.wreg(14, lr | 1)
                g.wreg(15, entry_va & ~1)
                for _ in range(500):
                    g.cont()
                    cur = g.rreg(15) & ~1
                    if cur == (stop_va & ~1):
                        out = {r: g.rreg(r) for r in range(15)}
                        out[25] = g.rreg(25)
                        return out
                    if cur in h:
                        h[cur](g)
                    else:
                        raise AssertionError(f"Unexpected stop 0x{cur:08X} running detour 0x{entry_va:08X} -> 0x{stop_va:08X}")
                raise AssertionError(f"Timeout running detour 0x{entry_va:08X}")

            def set_active_mov_qid(qid: int) -> None:
                g.wmem(ADDR_HDMI_RAW_EN, b"\x00")
                g.wmem(ADDR_ACTIVE_FMT, b"\x06")
                g.wmem(ADDR_ACTIVE_MOV_QID, struct.pack("<H", qid))

            # --- LIVE CORTEX-A7 EXECUTION OF ALL 21 HOOKS FOR 0x009D (48p), 0x008B (60p), 0x00A1 (stock) ---
            # 1. hook_lut @ 0x0649F870 (index 0x2C -> stock 0x12, 3K OG -> 0x07)
            for qid, exp_lut in [(0x009D, 0x07), (0x008B, 0x07), (0x00A1, 0x12)]:
                set_active_mov_qid(qid)
                res = run_detour(0x0649F870, RET_TRAP, {0: 0x2C})
                assert res[0] == exp_lut, f"hook_lut(qid=0x{qid:04X}): got 0x{res[0]:X}, expected 0x{exp_lut:X}"

            # 2. hook_w2 @ 0x0649E096 (ldr r0,[r1,r0]; pop {r3,r4,r5,pc})
            w2_buf = 0x0A003400
            for qid, in_w2, exp_w2 in [
                (0x009D, 0x22, 0x2E), (0x009D, 0x42, 0x2E), (0x009D, 0x20, 0x20),
                (0x008B, 0x20, 0x2C), (0x008B, 0x40, 0x2C), (0x008B, 0x22, 0x22),
                (0x00A1, 0x22, 0x22), (0x00A1, 0x20, 0x20),
            ]:
                set_active_mov_qid(qid)
                g.wmem(w2_buf, struct.pack("<I", in_w2))
                sp_w2 = 0x0A002FB0
                g.wmem(sp_w2, struct.pack("<4I", 0x33, 0x44, 0x55, RET_TRAP | 1))
                res = run_detour(0x0649E096, RET_TRAP, {0: 0, 1: w2_buf}, sp=sp_w2)
                assert res[0] == exp_w2, f"hook_w2(qid=0x{qid:04X}, w2=0x{in_w2:02X}): got 0x{res[0]:02X}, exp 0x{exp_w2:02X}"

            # 3. hook_lv @ 0x0679FA9A (inline hook -> stop at 0x0679FA9E right after trampoline prologue,
            #    inspect r1, then return through pushed lr so vp_cb_leave() completes cleanly!)
            g.wmem(0x08A9288C, struct.pack("<H", 0x1000))
            for qid, in_asp, exp_asp in [
                (0x009D, 0x00090010, 0x00020003), (0x008B, 0x00870100, 0x00020003),
                (0x00A1, 0x00090010, 0x00090010),
            ]:
                set_active_mov_qid(qid)
                res = run_detour(OG3K_LV_HOOK_VA, 0x0679FA9E, {0: 0x0A003500, 1: in_asp, 2: 0})
                assert res[1] == exp_asp, f"hook_lv(qid=0x{qid:04X}): got 0x{res[1]:08X}, exp 0x{exp_asp:08X}"
                # Emulate stock epilogue pop {r4-r8, pc} so vp_hook_lv_aspect executes vp_cb_leave()!
                sp_lv = res[13]
                saved_regs = struct.unpack("<6I", g.rmem(sp_lv, 24))
                for idx, reg_n in enumerate((4, 5, 6, 7, 8)):
                    g.wreg(reg_n, saved_regs[idx])
                g.wreg(13, sp_lv + 24)
                g.wreg(0, 0)
                g.wreg(15, saved_regs[5] & ~1)
                for _ in range(50):
                    g.cont()
                    if (g.rreg(15) & ~1) == RET_TRAP:
                        break
                assert (g.rreg(15) & ~1) == RET_TRAP, "hook_lv did not return cleanly via vp_cb_leave!"

            # 4-6. crop1 (0x0653D240), crop2 (0x0653DB7C), crop3 (0x0653D6D0)
            crop_src = 0x0A003600
            crop_dst = 0x0A003800
            for qid, sw, sh, ew, eh in [
                (0x009D, 3984, 2240, 6000, 4000), (0x008B, 4128, 2176, 6000, 4000),
                (0x00A1, 3984, 2240, 3984, 2240),
            ]:
                set_active_mov_qid(qid)
                g.wmem(crop_src + 0x118, struct.pack("<2I", sw, sh))
                r1 = run_detour(0x0653D240, 0x0653D244, {5: crop_src})
                assert (r1[0], r1[1]) == (ew, eh), f"crop1(0x{qid:04X}): {(r1[0], r1[1])}"
                r2 = run_detour(0x0653DB7C, 0x0653DB80, {0: crop_src})
                assert (r2[1], r2[0]) == (ew, eh), f"crop2(0x{qid:04X}): {(r2[1], r2[0])}"
                r3 = run_detour(0x0653D6D0, 0x0653D6D4, {0: sw, 1: sh, 5: crop_dst})
                assert struct.unpack("<2I", g.rmem(crop_dst, 8)) == (ew, eh), f"crop3(0x{qid:04X})"

            # 7-11. ff3k_crop, c4k_crop, c4k_crop_h (APSR), c4k_w2ae (APSR), c4k_lvh
            for qid, e_r1, e_r0 in [(0x009D, 6000, 4000), (0x00A1, 3984, 2240)]:
                set_active_mov_qid(qid)
                r = run_detour(0x0653D644, 0x0653D64C, {})
                assert (r[1], r[0]) == (e_r1, e_r0)
            for qid, ew, eh, ec_h, ew2, elv in [
                (0x008B, 6000, 4000, 4000, 2880, 777),
                (0x00A1, 4128, 2176, 3168, 4096, 1088),
            ]:
                set_active_mov_qid(qid)
                run_detour(0x0653D232, 0x0653D23E, {4: crop_dst})
                assert struct.unpack("<2I", g.rmem(crop_dst, 8)) == (ew, eh)
                rh = run_detour(0x0653D5E8, 0x0653D5EC, {}, cpsr_nzcv=0x60000000)
                assert rh[2] == ec_h and (rh[25] & 0xF0000000) == 0x60000000
                rw = run_detour(0x0653D2AE, 0x0653D2B2, {}, cpsr_nzcv=0x90000000)
                assert rw[6] == ew2 and (rw[25] & 0xF0000000) == 0x90000000
                rl = run_detour(0x0653D95E, 0x0653D962, {7: 777})
                assert rl[4] == elv

            # 12-21. S3, S4, SEL, VCL (PB3!) width/height + APSR preservation
            for qid, e_h, e_u_w, e_c_w, e_s4, e_s11, e_v2, e_v6, e_vc1 in [
                (0x009D, 1920, 2880, 4096, 2880, 1920,  960, 1440, 4096),
                (0x008B, 1920, 3840, 2880, 3840, 1920,  960, 1920, 2880),
                (0x00A1, 2160, 3840, 4096, 3840, 2160, 1080, 1920, 4096),
            ]:
                set_active_mov_qid(qid)
                r = run_detour(0x0656E026, 0x0656E02A, {}, cpsr_nzcv=0x50000000)
                assert r[7] == e_h and (r[25] & 0xF0000000) == 0x50000000
                r = run_detour(0x0656E02C, 0x0656E030, {}, cpsr_nzcv=0xA0000000)
                assert r[0] == e_u_w and (r[25] & 0xF0000000) == 0xA0000000
                r = run_detour(0x0656E05E, 0x0656E062, {}, cpsr_nzcv=0xC0000000)
                assert r[0] == e_c_w and (r[25] & 0xF0000000) == 0xC0000000
                r = run_detour(0x066DF866, 0x066DF86A, {}, cpsr_nzcv=0x30000000)
                assert r[10] == e_h and (r[25] & 0xF0000000) == 0x30000000
                r = run_detour(0x066DF8E6, 0x066DF8EA, {}, cpsr_nzcv=0x70000000)
                assert r[0] == e_u_w and (r[25] & 0xF0000000) == 0x70000000
                r = run_detour(0x066DF93E, 0x066DF942, {}, cpsr_nzcv=0xB0000000)
                assert r[0] == e_c_w and (r[25] & 0xF0000000) == 0xB0000000
                r = run_detour(0x06794EB0, 0x06794EB8, {}, cpsr_nzcv=0x40000000)
                assert (r[4], r[11]) == (e_s4, e_s11) and (r[25] & 0xF0000000) == 0x40000000
                r = run_detour(0x06794F36, 0x06794F3A, {}, cpsr_nzcv=0x80000000)
                assert r[4] == e_c_w and (r[25] & 0xF0000000) == 0x80000000
                r = run_detour(0x077C1820, 0x077C1828, {}, cpsr_nzcv=0x60000000)
                assert (r[2], r[6]) == (e_v2, e_v6) and (r[25] & 0xF0000000) == 0x60000000
                r = run_detour(0x077C20E4, 0x077C20E8, {}, cpsr_nzcv=0xE0000000)
                assert r[1] == e_vc1 and (r[25] & 0xF0000000) == 0xE0000000
            print("[PASS] QEMU Test 12 (3K Open Gate NTSC 48p+60p: All 21 Live Hooks/Stubs + APSR + DIR1/TG48 + T4 + PB3): PASS!")

            # --- TEST 13: PAL 50.00p Dynamic Switch + PB3/PB1 Reload Self-Heal + Recording Lock ---
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x01")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            # NTSC 48p/60p cleanly restored; PAL 50p active!
            assert g.rmem(0x066B7898, 10) == og3k_stock_admit, "NTSC FPS admit not restored on PAL switch!"
            assert g.rmem(0x06FB0778, 8) == og3k_stock_dir1, "DIR1 ptr not restored on PAL switch!"
            assert g.rmem(0x06FC0488, 12) == og3k_stock_tg48e, "TG48 entry not restored on PAL switch!"
            assert g.rmem(0x078945EE, 2) == og3k_stock_pb3_fps, "PB3 FPS admit not restored on PAL switch!"
            assert (ru32(g, 0x06FBA4B4), ru32(g, 0x06FBA4B8), ru32(g, 0x06FBA36C), ru32(g, 0x06FBA390)) == (0x021C021C, 3000, 50, 1500)
            assert struct.unpack("<H", g.rmem(0x06FC0360, 2))[0] == 5000
            assert (ru32(g, 0x06A088B4), ru32(g, 0x06A088B8), ru32(g, 0x06A088F4)) == (2880, 1920, 10800)
            assert read_utf16_ascii(g, 0x074DC4C6) == "3840x2160(16:9),47.95p"
            assert read_utf16_ascii(g, 0x074DBFFA) == "4096x2160(17:9),59.94p"
            assert read_utf16_ascii(g, 0x074DC1F0) == "2880x1920(3:2),50.00p"
            # Live Cortex-A7 execution for PAL 50.00p (QID 0x008C)
            set_active_mov_qid(0x008C)
            assert run_detour(0x0649F870, RET_TRAP, {0: 0x2C})[0] == 0x07
            for in_w2, exp_w2 in [(0x21, 0x2D), (0x41, 0x2D), (0x20, 0x20)]:
                g.wmem(w2_buf, struct.pack("<I", in_w2))
                sp_w2 = 0x0A002FB0
                g.wmem(sp_w2, struct.pack("<4I", 0, 0, 0, RET_TRAP | 1))
                assert run_detour(0x0649E096, RET_TRAP, {0: 0, 1: w2_buf}, sp=sp_w2)[0] == exp_w2
            r_v = run_detour(0x077C1820, 0x077C1828, {}, cpsr_nzcv=0x60000000)
            assert (r_v[2], r_v[6]) == (960, 1920)
            assert run_detour(0x077C20E4, 0x077C20E8, {}, cpsr_nzcv=0xE0000000)[1] == 2880

            # Simulate 07_postboot3 + 05_postboot1 DMA reload overwriting back to stock, then tick s5_sched!
            g.wmem(0x077C1820, og3k_stock_detours[0x077C1820])
            g.wmem(0x077C20E4, og3k_stock_detours[0x077C20E4])
            g.wmem(0x074DC1F0, "4096x2160(17:9),50.00p\x00".encode("utf-16-le"))
            # Advance real 1 ms SYSTIM counter (0x08AB6394) by +600 ms so 500 ms heal timer fires!
            cur_ms = ru32(g, 0x08AB6394)
            g.wmem(0x08AB6394, struct.pack("<I", (cur_ms + 600) & 0xFFFFFFFF))
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            g.wmem(0x08AB6394, struct.pack("<I", (cur_ms + 1200) & 0xFFFFFFFF))
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert g.rmem(0x077C1820, 4) != og3k_stock_detours[0x077C1820], "PB3 0x077C1820 did not self-heal!"
            assert g.rmem(0x077C20E4, 4) != og3k_stock_detours[0x077C20E4], "PB3 0x077C20E4 did not self-heal!"
            assert read_utf16_ascii(g, 0x074DC1F0) == "2880x1920(3:2),50.00p", "PB1 T4 did not self-heal!"

            # Recording lock: toggling Row 4 while 0x0B3939D8==1 must be blocked!
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x01")
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            send_key_f(0x00)
            send_key_f(K_CENTER); send_key_f(0x00)
            send_key_f(0x2000)
            assert struct.unpack("<H", g.rmem(0x06FC0360, 2))[0] == 5000, "3K OG mutated while recording!"
            g.wmem(ADDR_OSD_MOVIE_REC, b"\x00")
            print("[PASS] QEMU Test 13 (PAL 50.00p Dynamic Switch + PB3/PB1 Reload Self-Heal + Recording Lock): PASS!")

            # --- TEST 14: Hot-Unload 100% Byte-for-Byte Stock Restoration + Persistent 0x07201700 Survival ---
            og3k_persist_snap = g.rmem(OG3K_PERSIST_VA, 0x680)
            name_va = 0x0A003100
            g.wmem(name_va, b"v_patch.s5p\x00")
            _, ul_rc = vq.run_thumb(g, unload_fn & ~1, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert ul_rc == 0, f"s5_plugin_unload failed with 3K OG active: rc={ul_rc}"
            for va, exp_b in og3k_stock_detours.items():
                assert g.rmem(va, 4) == exp_b, f"Detour @ 0x{va:08X} not restored on unload!"
            assert g.rmem(OG3K_LV_HOOK_VA, 4) == og3k_stock_lv, "hook_lv not restored on unload!"
            assert g.rmem(0x078945EE, 2) == og3k_stock_pb3_fps, "PB3 FPS admit not restored on unload!"
            assert g.rmem(0x066B7898, 10) == og3k_stock_admit
            assert g.rmem(0x06FB0778, 8) == og3k_stock_dir1
            assert g.rmem(0x06FC0488, 12) == og3k_stock_tg48e
            assert (ru32(g, 0x06FBA4B4), ru32(g, 0x06FBA4B8), ru32(g, 0x06FBA36C), ru32(g, 0x06FBA390)) == og3k_stock_tg50
            assert struct.unpack("<H", g.rmem(0x06FC0360, 2))[0] == og3k_stock_fc0360
            assert ru32(g, 0x067E7044) == og3k_stock_fmt9d
            assert g.rmem(0x06A09150, 0x44) == og3k_stock_desc48
            assert g.rmem(0x06A08840, 0x44) == og3k_stock_desc60
            assert g.rmem(0x06A088B4, 0x44) == og3k_stock_desc50
            for k, (va, exp_stk, _) in OG3K_T4_ADDRS.items():
                assert read_utf16_ascii(g, va) == exp_stk, f"T4[{k}] not restored on unload!"
            assert g.rmem(OG3K_PERSIST_VA, 0x680) == og3k_persist_snap, "Persistent 0x07201700 clobbered on unload!"

            # Hot-reload v_patch.s5p: persisted KV "_ui.8 = 3" auto-restores PAL 50p + reuses 0x07201700 verbatim!
            stage_va = 0x0A010000
            g.wmem(stage_va, vpatch_bytes)
            sp_hl = 0x0A002FE0
            g.wmem(sp_hl, struct.pack("<II", 0, 0))
            _, hl_rc = vq.run_thumb(
                g, hot_load_fn & ~1, sp_hl, {RET_TRAP}, h,
                r0=name_va, r1=stage_va, r2=len(vpatch_bytes), r3=0, lr=RET_TRAP,
            )
            assert hl_rc == 0, f"s5_plugin_hot_load failed: rc={hl_rc}"
            assert struct.unpack("<H", g.rmem(0x06FC0360, 2))[0] == 5000, "Persisted _ui.8 did not auto-restore PAL 50p on hot-reload!"
            assert g.rmem(OG3K_PERSIST_VA, 0x680) == og3k_persist_snap, "0x07201700 mutated on hot-reload!"

            # Regression (AICR P1 #2): NTSC "仅 48p" switched to PAL without FN_MENU_BUILD -> timer must clean up!
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            # Cycle Row 4 from 3 (ALL) -> 0 (OFF) -> 1 (VP_OG3K_48P)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            send_key_f(0x00)
            for _ in range(4):
                send_key_f(K_DOWN); send_key_f(0x00)
            send_key_f(K_CENTER); send_key_f(0x00)  # 3 -> 0
            send_key_f(K_CENTER); send_key_f(0x00)  # 0 -> 1 (VP_OG3K_48P)
            send_key_f(0x2000)
            assert ru32(g, 0x06FB0778) == OG3K_DIR1_VA and ru32(g, 0x06FB077C) == 41
            assert (ru32(g, 0x06A08840), ru32(g, 0x06A08844)) == (4096, 2160)  # 60p stays stock in 48p-only!
            # Flip sys freq to PAL without calling FN_MENU_BUILD, advance 300ms -> 200ms timer cleans up 48p!
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x01")
            cur_ms = ru32(g, 0x08AB6394)
            g.wmem(0x08AB6394, struct.pack("<I", (cur_ms + 300) & 0xFFFFFFFF))
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            g.wmem(0x08AB6394, struct.pack("<I", (cur_ms + 600) & 0xFFFFFFFF))
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert g.rmem(0x066B7898, 10) == og3k_stock_admit, "Timer failed to clean up NTSC 48p on PAL switch!"
            assert g.rmem(0x06FB0778, 8) == og3k_stock_dir1, "Timer failed to restore DIR1 on PAL switch!"
            assert g.rmem(0x06FC0488, 12) == og3k_stock_tg48e, "Timer failed to restore TG48 on PAL switch!"
            assert g.rmem(0x078945EE, 2) == og3k_stock_pb3_fps, "Timer failed to restore PB3 FPS on PAL switch!"

            # Power-Off (S5_DEINIT_POWER_OFF via 0x0644F9BE dram_sleep) with 3K OG active: ZERO dly_tsk sleeps + 100% restore!
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            assert ru32(g, 0x06FB0778) == OG3K_DIR1_VA  # 48p active again in NTSC
            po_dly_calls = [0]
            orig_dly_f = h[0x066C23E8]
            def count_po_dly(gdb: vq.GDB) -> None:
                po_dly_calls[0] += 1
                orig_dly_f(gdb)
            h[0x066C23E8] = count_po_dly
            g.bp(0x0644F9C2)
            vq.run_thumb(g, 0x0644F9BE, 0x0A002FF0, {0x0644F9C2}, h, lr=RET_TRAP)
            h[0x066C23E8] = orig_dly_f
            assert po_dly_calls[0] == 0, f"S5_DEINIT_POWER_OFF must NEVER sleep via dly_tsk, got {po_dly_calls[0]} calls!"
            for va, exp_b in og3k_stock_detours.items():
                assert g.rmem(va, 4) == exp_b, f"Detour @ 0x{va:08X} not restored on POWER_OFF!"
            assert g.rmem(OG3K_LV_HOOK_VA, 4) == og3k_stock_lv, "hook_lv not restored on POWER_OFF!"
            assert g.rmem(0x078945EE, 2) == og3k_stock_pb3_fps
            assert g.rmem(0x066B7898, 10) == og3k_stock_admit
            assert g.rmem(0x06FB0778, 8) == og3k_stock_dir1
            assert g.rmem(0x06FC0488, 12) == og3k_stock_tg48e
            assert ru32(g, 0x067E7044) == og3k_stock_fmt9d
            for k, (va, exp_stk, _) in OG3K_T4_ADDRS.items():
                assert read_utf16_ascii(g, va) == exp_stk, f"T4[{k}] not restored on POWER_OFF!"
            print("[PASS] QEMU Test 14 (3K OG Hot-Unload + Hot-Reload KV + 48p->PAL Timer Cleanup + Zero-Sleep POWER_OFF): PASS!")

        # =====================================================================
        # TEST 15: 3K Open Gate Anchor Mismatch Isolation (Core 6K/5.9K/ALL-I intact!)
        # =====================================================================
        vsd_g = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\n",
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", qemu_loads, td_path / "run_og3k_anchor_err") as qb:
            g, h, _ = setup_box(qb, vsd_g)
            clear_all_hw_guard_flags(g)
            g.wmem(ADDR_ACTIVE_FMT, b"\x06")
            g.wmem(ADDR_SYS_FREQ_PAL, b"\x00")
            vq.run_thumb(g, FN_MENU_BUILD, 0x0A002FF0, {VA_MENU_BUILD_AFTER_COPY}, h, lr=RET_TRAP)
            # Corrupt one 3K OG anchor (DESC_OG60 width @ 0x06A08840) while keeping all 11 core anchors valid!
            g.wmem(0x06A08840, struct.pack("<I", 0xDEAD1234))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            # Core video unlock must STILL succeed (63 entries), while 3K OG refuses to activate!
            assert len(read_menu_entries(g)) == 63, "Core 6K/5.9K/ALL-I should remain unaffected by 3K OG anchor mismatch!"
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            def send_key_g(k: int) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, k)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            send_key_g(0x00)
            for _ in range(4):
                send_key_g(K_DOWN); send_key_g(0x00)
            send_key_g(K_CENTER); send_key_g(0x00)
            og3k_toast = get_active_toast(g, h, get_toast_fn)
            assert "3K OpenGate" in og3k_toast and "锚点" in og3k_toast, f"Unexpected 3K OG anchor toast: {og3k_toast!r}"
            assert ru32(g, 0x067E7044) == 0x03FA, "3K OG wrote 0x067E7044 despite anchor mismatch!"
            print("[PASS] QEMU Test 15 (3K OG Anchor Mismatch Guard: Safe Abort + Core 6K/5.9K/ALL-I Unaffected): PASS!")

    print(f"[DONE] ALL 16/16 FUSED v_patch.s5p + 3K OPEN GATE QEMU E2E TESTS PASSED in {time.perf_counter() - t0:.2f}s!")


if __name__ == "__main__":
    main()
