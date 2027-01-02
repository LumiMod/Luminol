#!/usr/bin/env python3
"""
Panasonic LUMIX DC-S5 (MC801 V2.90) hzoom.s5p v2.7 (ABI v3 S5P3 · 8-BL 0-Inline · i18n · >4K Guard)
真实 Cortex-A7 QEMU 端到端全链路仿真验证脚本（15 大场景）

验证基于真实官方 V2.90 固件解包镜像（03_program.bin + 05_postboot1.bin + 07_postboot3.bin）
与真实 ARMv7 Thumb-2 编译产物（S5_DK.BIN + lut17.s5p + hzoom.s5p），完整覆盖：
  1. S5P3 ABI v3 头校验 + 与 lut17.s5p 共存加载、trace='Z'、无 KV 首次开机默认关闭（0/8 变焦 Hook）
  2. Luminol 大菜单 UI 切换至 Hybrid / Crop，验证 8/8 BL 即时激活、0 Inline Hook
  2B. 07_postboot3.bin S5_PB3_LOAD_MAGIC 未就绪门控与延迟加载自愈
  2C. 03_program.bin 原厂指令指纹失配 Fail-Closed 拒绝（0/8 Hook 写入）
  3. 真实固件 ISP 第二框管线 0x0653D6E0 -> 0x0653D744（取景放行 / 拍照 caller-LR 屏蔽，0 r²）
  4. 全部 4 处 Ex.Tele BL 站点实测：LV 0x065C14B8 (Q16)、Box2 0x0653D744、Shared 0x06530488、AF 0x06525B0A
  5. 双 JPEG 描述符 0x067425A6 & 0x06743044 三对宽高同步 + 真实 PB3 EXIF 0xA405 35mm 等效焦距写入
  6. S5M2 Hybrid 混合变焦 1.00x..3.00x 全行程扫描（实机 24-105mm Path1 + 20-60mm Path3 + 边界保护）
  7. 录像期间（0x0B3939D8=1）Hybrid 全程实时变焦 + Crop 锁倍开关 + >4K 满宽视频自动 1.00x 防死锁与红点键前置哨兵
  8. 960x640 OpenVG 单页 7 项双语菜单渲染 + LiveView HUD 第二行避让（与 dualiso 58..88 零重叠）
  8B. 按下切换调倍态（s_dial_armed）+ 自定义快捷键重绑 + MENU/SET 一键秒回 1.00x
  9. ABI v3 DevLink 热卸载（S5_DEINIT_UNLOAD -> S5_PLG_UNLOADED + Arena 清零 + 8/8 还原）+ 热重载自动恢复持久化模式
  9B. 跨重启 KV 状态持久化（保存 HYBRID 模式 -> 全新冷启 QEMU -> 自动恢复 HYBRID & 8/8 BL 激活）
 10. 关机休眠（0x0644F9BE dram_sleep -> S5_DEINIT_POWER_OFF）全量无睡眠自动还原
 11. 6 插件全家桶同场极限共存 (lut17+v_patch+wfm+cinhud+dualiso+hzoom) + 关机全量还原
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

TOOLS_DIR = Path(__file__).resolve().parent
LUMINOL_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

PROG_BASE       = 0x06280000
PB3_BASE        = 0x07707000
PB3_LOAD_MAGIC  = 0x44414F4C
RET_TRAP        = 0x0A003F00
SCRATCH         = 0x0A140000
VA_POWER_OFF    = 0x0644F9BE
VA_HEARTBEAT    = 0x06475E62
ADDR_SYSTIM_MS  = 0x08AB6394

VA_LENS_INFO      = 0x090C5D30
OFF_FOCAL_ALT_PTR = 0x4E4
OFF_FOCAL_X10     = 0x4EE
OFF_FOCAL_MAX     = 0xA80
OFF_FOCAL_MIN     = 0xA82
VA_LENS_LIVE_BASE = 0x08E21ED8
VA_LIVE_LENS_OBJ  = SCRATCH + 0x1000  # 合法 4 字节对齐 DRAM 地址
VA_ZOOM_INFO      = 0x090C92E8
VA_REC_STATE      = 0x0B3939D8
VA_VIDEO_MODE     = 0x0B397588
VA_VIDEO_CUR_QID  = 0x08CC2038
VA_VIDEO_MOV_QID  = 0x08CC5534
VA_HDMI_RAW_EN    = 0x08CC59E6

VA_CALC_EXZOOM  = 0x065C8DB4
VA_JPEG_DESC_FN = 0x067422B2
VA_EXTELE_BOX2  = 0x0653D6E0

S5_PLG_UNLOADED = 7

# 全部 8 处 32-bit Thumb-2 BL Hook 位点（6 处 03_program + 2 处 07_postboot3 EXIF，0 Inline Hook！）
HOOK_SITES = (
    (0x065C14B8, 4, "EXTELE_BL_LV_RATIO"),
    (0x0653D744, 4, "EXTELE_BL_STILL_BOX2"),
    (0x06530488, 4, "EXTELE_BL_STILL_SHARED"),
    (0x06525B0A, 4, "EXTELE_BL_AF_SCALE"),
    (0x067425A6, 4, "JPEG_DESC_BL_SINGLE"),
    (0x06743044, 4, "JPEG_DESC_BL_ALT"),
)
PB3_HOOK_SITES = (
    (0x07804CB6, 4, "PB3_EXIF_35MM_HDR"),
    (0x07804CE4, 4, "PB3_EXIF_35MM_VAL"),
)

# 必须始终保持 100% 原厂未改动的敏感函数序言（证明 0 Inline Hook）
UNTOUCHED_FUNCS = (
    (VA_CALC_EXZOOM,  4, "calc_ex_zoom_ratio_1024"),
    (VA_JPEG_DESC_FN, 4, "jpeg_desc_build_fn"),
    (0x065C8D24,      4, "calc_dzoom_ratio_1024"),
)

K_LEFT, K_RIGHT, K_UP, K_DOWN, K_CENTER = 0x01, 0x02, 0x04, 0x08, 0x10
K_DELETE = 0x00000080
K_MOVIE  = 0x00000800
K_FN2    = 0x00100000


def stock_slice(prog_bytes: bytes, va: int, length: int, base: int = PROG_BASE) -> bytes:
    off = va - base
    return prog_bytes[off : off + length]


def assert_untouched_prologues(g: vq.GDB, prog_bytes: bytes, label: str) -> None:
    for va, length, name in UNTOUCHED_FUNCS:
        cur = g.rmem(va, length)
        exp = stock_slice(prog_bytes, va, length)
        assert cur == exp, f"[{label}] 禁止 Inline Hook {name} @ 0x{va:08X}! cur={cur.hex()} exp={exp.hex()}"


def assert_all_hooks_stock(g: vq.GDB, prog_bytes: bytes, label: str, pb3_bytes: bytes | None = None) -> None:
    assert_untouched_prologues(g, prog_bytes, label)
    for va, length, name in HOOK_SITES:
        cur = g.rmem(va, length)
        exp = stock_slice(prog_bytes, va, length)
        assert cur == exp, f"[{label}] {name} @ 0x{va:08X} 未还原为原厂: cur={cur.hex()} exp={exp.hex()}"
    if pb3_bytes is not None:
        for va, length, name in PB3_HOOK_SITES:
            cur = g.rmem(va, length)
            exp = stock_slice(pb3_bytes, va, length, PB3_BASE)
            assert cur == exp, f"[{label}] {name} @ 0x{va:08X} 未还原为原厂: cur={cur.hex()} exp={exp.hex()}"


def assert_all_bl_active(g: vq.GDB, prog_bytes: bytes, label: str, pb3_bytes: bytes | None = None) -> None:
    assert_untouched_prologues(g, prog_bytes, label)
    for va, length, name in HOOK_SITES:
        cur = g.rmem(va, length)
        exp = stock_slice(prog_bytes, va, length)
        assert cur != exp, f"[{label}] {name} @ 0x{va:08X} 未激活（仍为原厂指令）"
    if pb3_bytes is not None:
        for va, length, name in PB3_HOOK_SITES:
            cur = g.rmem(va, length)
            exp = stock_slice(pb3_bytes, va, length, PB3_BASE)
            assert cur != exp, f"[{label}] {name} @ 0x{va:08X} 未激活（仍为原厂指令）"


def run_pb3_exif_tag_07804c96(g: vq.GDB, h: dict, tag_id: int, orig_u16: int) -> int:
    """调用真实 07_postboot3.bin EXIF 标签序列化函数 0x07804C96，返回实际写入 IFD 缓冲区的值 (u16)。"""
    sp = SCRATCH + 0x7000
    ctx_va = SCRATCH + 0x1100
    buf_va = SCRATCH + 0x1200
    meta_wrap = SCRATCH + 0x1300
    meta_sub = SCRATCH + 0x1400
    meta_data = SCRATCH + 0x1500
    entry_va = SCRATCH + 0x1600

    g.wmem(ctx_va, struct.pack("<III", 0, buf_va, 0x4949))
    g.wmem(buf_va, b"\x00" * 32)
    g.wmem(meta_wrap, struct.pack("<6I", meta_sub, 0, 0, 0, 0, 16))
    sub_blob = bytearray(0xA0)
    struct.pack_into("<I", sub_blob, 0x8C, meta_data)
    g.wmem(meta_sub, bytes(sub_blob))
    md_blob = bytearray(0xC0)
    struct.pack_into("<H", md_blob, 168, orig_u16 & 0xFFFF)
    g.wmem(meta_data, bytes(md_blob))
    g.wmem(entry_va, struct.pack("<HHI", tag_id & 0xFFFF, 3, 1))
    g.wmem(sp, struct.pack("<I", 168))

    pc, _ = vq.run_thumb(
        g, 0x07804C96, sp, {RET_TRAP}, h,
        r0=ctx_va, r1=0, r2=meta_wrap, r3=entry_va, lr=RET_TRAP,
    )
    assert (pc & ~1) == (RET_TRAP & ~1), f"0x07804C96 未返回 RET_TRAP, pc=0x{pc:08X}"
    got_tag, got_type, got_cnt, got_val = struct.unpack("<HHIH", g.rmem(buf_va, 10))
    assert got_tag == tag_id and got_type == 3 and got_cnt == 1, (
        f"IFD 头异常: tag=0x{got_tag:X} type={got_type} cnt={got_cnt}"
    )
    return got_val


def set_lens_state(g: vq.GDB, f_x10: int, f_min: int, f_max: int, use_live_path: bool = True) -> None:
    g.wmem(VA_LENS_INFO + OFF_FOCAL_MAX, struct.pack("<H", f_max & 0xFFFF))
    g.wmem(VA_LENS_INFO + OFF_FOCAL_MIN, struct.pack("<H", f_min & 0xFFFF))
    g.wmem(VA_LENS_INFO + OFF_FOCAL_ALT_PTR, struct.pack("<I", 0))
    g.wmem(VA_LENS_LIVE_BASE + 0x50, struct.pack("<I", 0))

    if use_live_path:
        g.wmem(VA_LENS_INFO + OFF_FOCAL_X10, struct.pack("<H", 0))
        obj = bytearray(0x20)
        struct.pack_into("<HHH", obj, 0x0A, f_min & 0xFFFF, f_max & 0xFFFF, f_x10 & 0xFFFF)
        g.wmem(VA_LIVE_LENS_OBJ, bytes(obj))
        g.wmem(VA_LENS_LIVE_BASE + 0x04, struct.pack("<I", VA_LIVE_LENS_OBJ))
    else:
        g.wmem(VA_LENS_LIVE_BASE + 0x04, struct.pack("<I", 0))
        g.wmem(VA_LENS_INFO + OFF_FOCAL_X10, struct.pack("<H", f_x10 & 0xFFFF))


def set_rec_state(g: vq.GDB, recording: int) -> None:
    g.wmem(VA_REC_STATE, bytes([1 if recording else 0]))


def expected_0653d048_rect(w: int, h: int, q10: int) -> tuple[int, int, int, int]:
    if q10 == 1024:
        return (0, 0, w, h)
    cx = w >> 1
    cy = h >> 1
    cw = (((w << 10) // q10) + 1) & ~1
    ch = (((h << 10) // q10) + 1) & ~1
    x0 = cx - (cw >> 1)
    y0 = cy - (ch >> 1)
    x_even = x0 & ~1
    y_even = y0 & ~1
    cw_adj = cw + ((x0 - x_even) << 1)
    ch_adj = ch + ((y0 - y_even) << 1)
    return (cx - (cw_adj >> 1), cy - (ch_adj >> 1), cw_adj, ch_adj)


def run_isp_crop_0653d6e0_core(
    g: vq.GDB, h: dict, w: int = 6000, h_px: int = 4000, caller_lr: int = 0x065C243F
) -> tuple[int, int, int, int]:
    sp = SCRATCH + 0x2000
    ctx_va = SCRATCH + 0x100
    out_va = SCRATCH + 0x200
    ctx = bytearray(0x40)
    struct.pack_into("<H", ctx, 0x28, 2)
    g.wmem(ctx_va, bytes(ctx))
    g.wmem(out_va, b"\x00" * 16)
    g.wmem(sp, struct.pack("<4I", 0, 0, w, h_px))
    g.wmem(sp + 0x38, struct.pack("<4I", 0, 0, 0, caller_lr))
    g.wreg(4, ctx_va)
    g.wreg(6, out_va)
    stop_va = caller_lr & ~1
    g.bp(stop_va)
    try:
        pc, _ = vq.run_thumb(g, 0x0653D714, sp, {stop_va}, h)
        assert (pc & ~1) == stop_va, f"0x0653D714 未返回 0x{stop_va:08X}, pc=0x{pc:08X}"
    finally:
        g.unbp(stop_va)
    return struct.unpack("<4I", g.rmem(out_va, 16))


def run_q16_total_065c14b0(g: vq.GDB, h: dict) -> tuple[int, int]:
    sp = SCRATCH + 0x4000
    out_va = SCRATCH + 0x400
    g.wmem(VA_ZOOM_INFO, b"\x00" * 0x30)
    g.wmem(out_va, b"\x00" * 0x240)
    g.wmem(sp, struct.pack("<I", 0))
    g.wreg(4, out_va)
    g.wreg(6, VA_ZOOM_INFO)
    g.bp(0x065C14E8)
    try:
        pc, _ = vq.run_thumb(g, 0x065C14B0, sp, {0x065C14E8}, h, r0=0)
        assert (pc & ~1) == 0x065C14E8, f"0x065C14B0 未命中 0x065C14E8, pc=0x{pc:08X}"
    finally:
        g.unbp(0x065C14E8)
    ex_q10 = struct.unpack("<I", g.rmem(out_va + 0x20C, 4))[0]
    total_q16 = struct.unpack("<I", g.rmem(out_va + 0x114, 4))[0]
    return ex_q10, total_q16


def run_single_bl_site(g: vq.GDB, h: dict, bl_va: int) -> int:
    sp = SCRATCH + 0x5000
    arg_va = SCRATCH + 0x700
    g.wmem(arg_va, b"\x00" * 16)
    stop_va = bl_va + 4
    g.bp(stop_va)
    try:
        pc, rv = vq.run_thumb(g, bl_va, sp, {stop_va}, h, r0=arg_va)
        assert (pc & ~1) == stop_va, f"BL @ 0x{bl_va:08X} 未停在 0x{stop_va:08X}, pc=0x{pc:08X}"
    finally:
        g.unbp(stop_va)
    return rv


def run_jpeg_desc_bl(
    g: vq.GDB,
    h: dict,
    bl_va: int,
    orig_w: int,
    orig_h: int,
    stock_q10: int = 1024,
) -> tuple[int, int, int, int, int, int, int]:
    sp = SCRATCH + 0x6000
    desc_va = SCRATCH + 0x800
    g.wmem(desc_va, b"\x00" * 0x20)
    g.wmem(sp, struct.pack("<I", desc_va))

    stop_va = bl_va + 4

    def hle_067422b2(gdb: vq.GDB) -> None:
        r1 = gdb.rreg(1)
        r2 = gdb.rreg(2)
        cur_sp = gdb.rreg(13)
        out_p = struct.unpack("<I", gdb.rmem(cur_sp, 4))[0]
        sc_w = ((orig_w * r2) >> 10) & 0xFFFF
        sc_h = ((orig_h * r2) >> 10) & 0xFFFF
        blob = struct.pack("<HHHHHHII", orig_w, orig_h, orig_w, orig_h, sc_w, sc_h, r1, r2)
        gdb.wmem(out_p, blob)
        gdb.wreg(15, gdb.rreg(14) & ~1)

    h_local = dict(h)
    h_local[VA_JPEG_DESC_FN] = hle_067422b2
    g.bp(VA_JPEG_DESC_FN)
    g.bp(stop_va)
    try:
        pc, _ = vq.run_thumb(
            g, bl_va, sp, {stop_va}, h_local,
            r0=0x023A, r1=0, r2=stock_q10, r3=1,
        )
        assert (pc & ~1) == stop_va, f"0x{bl_va:08X} 未停在 0x{stop_va:08X}, pc=0x{pc:08X}"
    finally:
        g.unbp(VA_JPEG_DESC_FN)
        g.unbp(stop_va)

    w0, h2, w4, h6, w8, hA, _a1, rq = struct.unpack("<HHHHHHII", g.rmem(desc_va, 20))
    return w0, h2, w4, h6, w8, hA, rq


def press_key(g: vq.GDB, h: dict, b0: int) -> None:
    pkt = bytearray(0x58)
    struct.pack_into("<I", pkt, 4, b0)
    g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
    _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
    assert rv == 1, f"按键注入失败 b0=0x{b0:X}, rv={rv}"


def send_tap(g: vq.GDB, h: dict, b0: int) -> None:
    press_key(g, h, b0)
    press_key(g, h, 0)


def inject_live_pkt(g: vq.GDB, h: dict, b0_trig: int = 0, b1_trig: int = 0) -> int:
    pkt = bytearray(0x58)
    struct.pack_into("<I", pkt, 0x00, b0_trig)
    struct.pack_into("<I", pkt, 0x04, b0_trig)
    struct.pack_into("<I", pkt, 0x10, b1_trig)
    struct.pack_into("<I", pkt, 0x14, b1_trig)
    g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
    _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
    return rv


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="DC-S5 V2.90 hzoom.s5p v2.5 (ABI v3) 真实 Cortex-A7 QEMU 端到端验证")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    hzoom_bin = args.mods_dir / "hzoom.s5p"
    lut17_bin = args.mods_dir / "lut17.s5p"
    assert hzoom_bin.is_file(), f"未找到 {hzoom_bin}"
    assert lut17_bin.is_file(), f"未找到 {lut17_bin}"

    hzoom_bytes = hzoom_bin.read_bytes()
    magic, abi_maj = struct.unpack_from("<4sI", hzoom_bytes, 0)
    assert magic == b"S5P3" and abi_maj == 3, f"hzoom.s5p 非 ABI v3 S5P3: {magic!r} abi={abi_maj}"

    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    ui_state_addr = int(exp["g_ui_state"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1
    hot_load_fn = int(exp["s5_plugin_hot_load"], 16) | 1

    with tempfile.TemporaryDirectory(prefix="s5-hzoom-v3-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(LUMINOL_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        prog_bin = unpack_dir / "03_program.bin"
        prog_bytes = prog_bin.read_bytes()
        pb3_bin = unpack_dir / "07_postboot3.bin"
        pb3_bytes = pb3_bin.read_bytes()
        stock_power_off = stock_slice(prog_bytes, VA_POWER_OFF, 4)

        loads = [
            (prog_bin,                        0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        # ==================================================================
        # Run A: 全链路实测（ABI v3 + 共存 + 8 BL + EXIF 0xA405 + 4路焦距 + 热卸载/重载）
        # ==================================================================
        sd_a = {
            "A:\\S5_DK.BIN":       mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":  b"hzoom.s5p\nlut17.s5p\n",
            "A:\\MODS\\hzoom.s5p": hzoom_bytes,
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
        }
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_hzoom_e2e") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, _canvas = vq.make_hle(sd_a, vg)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            set_lens_state(g, 500, 24, 105, use_live_path=True)
            set_rec_state(g, 0)

            # Test 1: ABI v3 S5P3 共存加载 & 开机默认 OFF = 0/8 变焦 Hook & cfg_dirty==0
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 2 and "Z" in led["trace"], f"加载异常: {led}"
            rec_hz = next(r for r in led["records"] if r["name"] == "hzoom.s5p")
            plg_base = rec_hz["load_base"]
            arena_sz = rec_hz["payload_size"] + rec_hz["bss_size"]
            assert arena_sz < 10240, f"arena 过大: {arena_sz}"
            assert_all_hooks_stock(g, prog_bytes, "Boot Default OFF", pb3_bytes)
            ui_st = vq.read_ui_state(g, ui_state_addr)
            assert ui_st.get("cfg_dirty", 0) == 0, f"启动 KV 回放误置 cfg_dirty: {ui_st}"
            print(f"[PASS] Test 1 (ABI v3 S5P3 Boot OFF): loaded=2, trace='{led['trace']}', arena={arena_sz} B, 0/8 hooks, dirty=0")

            # Test 2: 打开大菜单切至 HYBRID / CROP，验证 8/8 BL 激活且 0 Inline Hook
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_key(g, h, 0)
            send_tap(g, h, K_CENTER)  # Row 0: OFF(0) -> HYBRID(1)
            assert_all_bl_active(g, prog_bytes, "UI HYBRID", pb3_bytes)
            send_tap(g, h, K_CENTER)  # Row 0: HYBRID(1) -> CROP(2), default 150%
            assert_all_bl_active(g, prog_bytes, "UI CROP", pb3_bytes)
            print("[PASS] Test 2 (8-BL Ex.Tele + Twin JPEG + PB3 EXIF Activation, 0 Inline): 8/8 BL active!")

            # Test 3: 真实固件 0x0653D6E0 -> 0x0653D744 -> 0x0653D048 @ 1.50x (Caller-LR 精准分流!)
            rect_lv = run_isp_crop_0653d6e0_core(g, h, 6000, 4000, caller_lr=0x065C243F)
            exp_150 = expected_0653d048_rect(6000, 4000, 1536)
            assert rect_lv == exp_150, f"LiveView 0x0653D744 裁切不符: got={rect_lv}, exp={exp_150}"
            rect_st1 = run_isp_crop_0653d6e0_core(g, h, 6000, 4000, caller_lr=0x067991D1)
            rect_st2 = run_isp_crop_0653d6e0_core(g, h, 6000, 4000, caller_lr=0x067992B3)
            assert rect_st1 == (0, 0, 6000, 4000) and rect_st2 == (0, 0, 6000, 4000), (
                f"Still Capture 未屏蔽 r²! st1={rect_st1}, st2={rect_st2}"
            )
            print(f"[PASS] Test 3 (0x0653D744 Caller-LR Filter): LV={rect_lv} (1.50x), Still1/2={rect_st1} (1.00x, 0 r²!)")

            # Test 4: 全部 4 处 Ex.Tele BL 站点 (LV Q16 / Box2 / Shared / AF)
            ex_q10, tot_q16 = run_q16_total_065c14b0(g, h)
            assert ex_q10 == 1536 and tot_q16 == (1536 << 6), f"LV Q16 异常: ex={ex_q10}, tot=0x{tot_q16:X}"
            shared_q10 = run_single_bl_site(g, h, 0x06530488)
            af_q10 = run_single_bl_site(g, h, 0x06525B0A)
            assert shared_q10 == 1536 and af_q10 == 1536, f"Shared/AF 返回异常: shared={shared_q10}, af={af_q10}"
            print(f"[PASS] Test 4 (All 4 Ex.Tele BL Sites): LV=1536(Q16=0x{tot_q16:X}), Shared={shared_q10}, AF={af_q10}")

            # Test 5: 双 JPEG 描述符 0x067425A6 & 0x06743044 三对宽高 + 真实 PB3 EXIF 0xA405 35mm 等效焦距
            set_lens_state(g, 240, 24, 105, use_live_path=True)
            send_tap(g, h, K_DOWN)  # Row 1: 倍率 = 150%
            for bl_va in (0x067425A6, 0x06743044):
                w0, h2, w4, h6, w8, hA, rq = run_jpeg_desc_bl(g, h, bl_va, 6000, 4000, 1024)
                assert (w0, h2, w4, h6, rq) == (3984, 2656, 3984, 2656, 1536) and w8 <= 6000 and hA <= 4000
            assert run_pb3_exif_tag_07804c96(g, h, 0xA405, 24) == 36, "1.50x EXIF 0xA405 应为 36mm!"
            assert run_pb3_exif_tag_07804c96(g, h, 0x9207, 5) == 5, "非 0xA405 EXIF 标签被误改!"
            for _ in range(2):
                send_tap(g, h, K_CENTER)  # 150 -> 200
            for bl_va in (0x067425A6, 0x06743044):
                w0, h2, w4, h6, w8, hA, rq = run_jpeg_desc_bl(g, h, bl_va, 6000, 4000, 1024)
                assert (w0, h2, w4, h6, rq) == (2976, 1984, 2976, 1984, 2048) and w8 <= 6000 and hA <= 4000
            assert run_pb3_exif_tag_07804c96(g, h, 0xA405, 24) == 48, "2.00x EXIF 0xA405 应为 48mm!"
            for _ in range(4):
                send_tap(g, h, K_CENTER)  # 200 -> 300
            for bl_va in (0x067425A6, 0x06743044):
                w0, h2, w4, h6, w8, hA, rq = run_jpeg_desc_bl(g, h, bl_va, 6000, 4000, 1024)
                assert (w0, h2, w4, h6, rq) == (1968, 1312, 1968, 1312, 3072) and w8 <= 6000 and hA <= 4000
            assert run_pb3_exif_tag_07804c96(g, h, 0xA405, 24) == 72, "3.00x EXIF 0xA405 应为 72mm!"
            assert run_pb3_exif_tag_07804c96(g, h, 0xA405, 36) == 108, "APS-C EXIF 0xA405 等效缩放异常!"
            w0s, h2s, w4s, h6s, _, _, rqs = run_jpeg_desc_bl(g, h, 0x067425A6, 3024, 2016, 1024)
            assert (w0s, h2s, w4s, h6s, rqs) == (3024, 2016, 3024, 2016, 3072), "S 档保护异常"
            w0h, h2h, w4h, h6h, _, _, rqh = run_jpeg_desc_bl(g, h, 0x06743044, 8496, 5664, 1024)
            assert (w0h, h2h, w4h, h6h, rqh) == (8496, 5664, 8496, 5664, 3072), "高分辨率保护异常"
            send_tap(g, h, K_DOWN)    # Row 2: 调倍切换快捷键
            send_tap(g, h, K_DOWN)    # Row 3: JPEG裁切输出
            send_tap(g, h, K_CENTER)  # 0 (原生裁切) -> 1 (仅倍率)
            w0r, h2r, w4r, h6r, _, _, rqr = run_jpeg_desc_bl(g, h, 0x067425A6, 6000, 4000, 1024)
            assert (w0r, h2r, w4r, h6r, rqr) == (6000, 4000, 6000, 4000, 3072), "仅倍率模式异常"
            send_tap(g, h, K_CENTER)  # 切回 0 (原生裁切)
            print("[PASS] Test 5 (Twin JPEG Desc 3-Pair Sync + PB3 EXIF 0xA405): 1.5x/2.0x/3.0x & APS-C OK!")

            # 切回 Row 0 -> OFF (验证 8/8 还原) -> HYBRID
            for _ in range(3):
                send_tap(g, h, K_UP)
            send_tap(g, h, K_CENTER)  # CROP(2) -> OFF(0)
            assert_all_hooks_stock(g, prog_bytes, "UI CROP->OFF", pb3_bytes)
            send_tap(g, h, K_CENTER)  # OFF(0) -> HYBRID(1)
            assert_all_bl_active(g, prog_bytes, "UI OFF->HYBRID", pb3_bytes)

            # Test 6: S5M2 Hybrid 全行程扫描
            sweep_cases = [
                ("24-105 @ 24mm wide (Live)",  240, 24, 105, True,  1024, (6000, 4000)),
                ("24-105 @ 64.5mm mid (Live)", 645, 24, 105, True,  2048, (2976, 1984)),
                ("24-105 @ 105mm tele (Live)", 1050, 24, 105, True, 3072, (1968, 1312)),
                ("20-60 @ 30mm (Live)",        300, 20,  60, True,  1536, (3984, 2656)),
                ("20-60 @ 40mm (Path3 fb)",    400, 20,  60, False, 2048, (2976, 1984)),
                ("prime 50mm",                 500, 50,  50, True,  1024, (6000, 4000)),
                ("no lens 0mm",                  0,  0,   0, True,  1024, (6000, 4000)),
                ("over-range 120mm",          1200, 24, 105, True,  3072, (1968, 1312)),
                ("inverted min/max",           400, 60,  20, True,  1024, (6000, 4000)),
            ]
            for label, fx10, fmin, fmax, live_p, exp_q10, (ew, eh) in sweep_cases:
                set_lens_state(g, fx10, fmin, fmax, use_live_path=live_p)
                got_q10 = run_single_bl_site(g, h, 0x06525B0A)
                assert got_q10 == exp_q10, f"Hybrid [{label}] 倍率不符: got={got_q10}, exp={exp_q10}"
                got_rect = run_isp_crop_0653d6e0_core(g, h, 6000, 4000)
                assert got_rect == expected_0653d048_rect(6000, 4000, exp_q10), f"Hybrid [{label}] 第二框不符"
                w0, h2, w4, h6, _, _, jrq = run_jpeg_desc_bl(g, h, 0x06743044, 6000, 4000, 1024)
                assert (w0, h2, w4, h6, jrq) == (ew, eh, ew, eh, exp_q10)
            print("[PASS] Test 6 (4-Path Live Focal + 24-105mm Hybrid 1-3x Sweep): Path1 & Path3 OK!")

            # Test 7 (#144 Bug 2): 录像期间 Hybrid 实时跟随镜头变焦环 + Crop 录像锁倍可控
            # 7A: 广角(24mm)起录 -> 拧至中焦(64.5mm) -> 拧至长焦(105mm)，Hybrid 必须实时裁切 (1.00x->2.00x->3.00x)
            set_lens_state(g, 240, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024
            set_rec_state(g, 1)
            set_lens_state(g, 645, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 2048, "广角起录拧中焦 Hybrid 未生效!"
            set_lens_state(g, 1050, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072, "广角起录拧长焦 Hybrid 未生效!"
            set_rec_state(g, 0)
            # 7B: 长焦(105mm)起录 -> 回拧至广角(24mm)，必须完整退回 1.00x (1024)，绝不卡在裁切倍率!
            set_lens_state(g, 1050, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072
            set_rec_state(g, 1)
            set_lens_state(g, 240, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024, "长焦起录回拧广角被卡死在裁切倍率!"
            set_rec_state(g, 0)
            # 7C: 手动开启「录像锁倍(裁切)」(Row 4) 后，Hybrid 依然实时随变焦环联动 (兼顾旧版 KV 升级!)
            for _ in range(4):
                send_tap(g, h, K_DOWN)  # Row 0 -> Row 4 (录像锁倍)
            send_tap(g, h, K_CENTER)    # OFF(0) -> ON(1)
            for _ in range(4):
                send_tap(g, h, K_UP)    # 回到 Row 0 (工作模式)
            set_lens_state(g, 240, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024
            set_rec_state(g, 1)
            set_lens_state(g, 1050, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072, "开启录像锁倍后误锁了 Hybrid 模式!"
            set_lens_state(g, 240, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024, "开启录像锁倍后 Hybrid 回拧广角失效!"
            set_rec_state(g, 0)
            # 7D: >4K 满宽视频（6K OG 0x00ED / 5.9K 0x00F4 / HDMI RAW）自动防死锁退回 1.00x + 拍照档红点前置哨兵
            set_lens_state(g, 1050, 24, 105, use_live_path=True)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072
            # 视频档 + 6K OG (0x00ED) -> 立即透传 1.00x
            g.wmem(VA_VIDEO_MODE, b"\x04")
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0x00ED))
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024, "视频档 6K OG 未自动退回 1.00x!"
            # 视频档 + 5.9K 30p (0x00F4) -> 立即透传 1.00x
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0x00F4))
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024, "视频档 5.9K 未自动退回 1.00x!"
            # 视频档 + 4K (0x00A3) -> 正常放行 Hybrid 3.00x
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0x00A3))
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072, "4K 视频误被 >4K 门控拦截!"
            # HDMI RAW 开启 -> 强制 1.00x
            g.wmem(VA_HDMI_RAW_EN, b"\x01")
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024, "HDMI RAW 未自动退回 1.00x!"
            g.wmem(VA_HDMI_RAW_EN, b"\x00")
            # 拍照档配置为 6K OG 时：平时拍照允许 3.00x；退出菜单回到 LiveView 后按红点录像键 (K_MOVIE) 抢先置 3s 1.00x 安全窗（且不吞键）
            g.wmem(VA_VIDEO_MODE, b"\x00")
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0x00ED))
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072, "拍照档平时不应被 >4K 视频配置误锁!"
            press_key(g, h, K_DELETE)  # 关闭菜单进入 LiveView 作用域
            inject_live_pkt(g, h, 0, 0)
            g.wmem(0x08A9288C, struct.pack("<H", 0x1001))
            g.wmem(0x08A928B4, struct.pack("<I", 1))
            g.wmem(0x08AA0F96, b"\x01")
            g.wmem(0x08AA0FF8, struct.pack("<I", 0))
            g.wmem(0x08AA1110, struct.pack("<I", 1))
            g.wmem(0x08AA1120, struct.pack("<I", 0))
            g.wmem(0x08AA0CA7, b"\x01")
            rv_mv = inject_live_pkt(g, h, b0_trig=K_MOVIE, b1_trig=0)
            assert rv_mv == 0, f"红点录像键被误吞 (期望 S5_KEY_PASS -> 原厂返回 0): rv={rv_mv}"
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024, "拍照档按红点起录 6K OG 未抢先归 1.00x!"
            # 推进 3100ms 后安全窗到期，自动恢复 3.00x
            cur_ms = struct.unpack("<I", g.rmem(ADDR_SYSTIM_MS, 4))[0]
            g.wmem(ADDR_SYSTIM_MS, struct.pack("<I", cur_ms + 3100))
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072, ">4K 前置安全窗到期后未恢复!"
            # 清理 >4K 模拟状态并重开菜单，保证后续 Test 8 在干净上下文运行
            g.wmem(VA_VIDEO_MODE, b"\x00")
            g.wmem(VA_VIDEO_CUR_QID, struct.pack("<H", 0))
            g.wmem(VA_VIDEO_MOV_QID, struct.pack("<H", 0))
            g.wmem(VA_HDMI_RAW_EN, b"\x00")
            inject_live_pkt(g, h, 0, 0)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_key(g, h, 0)
            print("[PASS] Test 7 (Video Recording Hybrid Live Zoom + Crop Rec-Lock + >4K Guard): wide<->tele & 6K/5.9K/HDMI-RAW safe OK!")

            # Test 8: 960x640 OpenVG 单页 7 项双语菜单渲染（0 GPU 泄漏）+ HUD 第二行零重叠校验 (#144 Bug 3)
            set_lens_state(g, 645, 24, 105, use_live_path=True)
            vg_pre = _canvas.snapshot_vg_state()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert _canvas.snapshot_vg_state() == vg_pre, "OpenVG GPU 状态泄漏!"
            non_black_px = int(np.sum(np.max(_canvas.fb[:, :, :3], axis=2) > 0.1))
            assert non_black_px > 20000, f"菜单渲染像素过少: {non_black_px}"
            _canvas.save_png(td_path / "hzoom_menu_qemu.png")

            # 关闭菜单 -> 触发 LiveView HUD 渲染 -> 验证 hzoom 角标落在 y=96..126，完全避开 dualiso y=58..88!
            press_key(g, h, K_DELETE)
            inject_live_pkt(g, h, 0, 0)
            g.wmem(0x08A9288C, struct.pack("<H", 0x1001))
            g.wmem(0x08A928B4, struct.pack("<I", 1))
            g.wmem(0x08AA0F96, b"\x01")
            g.wmem(0x08AA0FF8, struct.pack("<I", 0))
            g.wmem(0x08AA1110, struct.pack("<I", 1))
            g.wmem(0x08AA1120, struct.pack("<I", 0))
            g.wmem(0x08AA0CA7, b"\x01")
            _canvas.fb[:, :, :] = 0.0
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            dualiso_row_px = int(np.sum(np.max(_canvas.fb[58:89, 700:960, :3], axis=2) > 0.02))
            hzoom_row_px = int(np.sum(np.max(_canvas.fb[95:128, 700:960, :3], axis=2) > 0.02))
            assert dualiso_row_px == 0, f"hzoom HUD 与 dualiso (y=58..88) 重叠! px={dualiso_row_px}"
            assert hzoom_row_px > 400, f"hzoom HUD 未绘制于第二行 (y=96..126)! px={hzoom_row_px}"
            print(f"[PASS] Test 8 (Menu + HUD Row-2 DualISO Avoidance): menu_px={non_black_px}, dualiso_zone=0, row2_px={hzoom_row_px}")

            # 留存关闭菜单自动落盘的 HYBRID 持久化配置快照（供 Test 9B 冷启重启验证!）
            persisted_cfg_hybrid = dict(sd_a)

            # 重新打开菜单切至 CROP(2) 进行 Test 8B 拨轮调倍/锁倍/快捷键/一键回1x测试
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_key(g, h, 0)
            send_tap(g, h, K_CENTER)  # Row 0: HYBRID(1) -> CROP(2) (300%)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072
            press_key(g, h, K_DELETE)  # 关闭菜单回到 LiveView (持久化 CROP)
            inject_live_pkt(g, h, 0, 0)

            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x04)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072, "未进入调倍态时误拦截了后拨轮!"

            inject_live_pkt(g, h, b0_trig=K_FN2, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0)

            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x04)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3021
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x04)
            assert run_single_bl_site(g, h, 0x06525B0A) == 2970
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x08)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3021

            set_rec_state(g, 1)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x04)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3021
            set_rec_state(g, 0)

            inject_live_pkt(g, h, b0_trig=K_FN2, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x04)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3021

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_key(g, h, 0)
            send_tap(g, h, K_DOWN)
            send_tap(g, h, K_DOWN)
            send_tap(g, h, K_CENTER)  # Fn2 -> Fn1/DELETE
            press_key(g, h, K_DELETE)
            inject_live_pkt(g, h, 0, 0)

            inject_live_pkt(g, h, b0_trig=K_FN2, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x04)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3021

            inject_live_pkt(g, h, b0_trig=K_DELETE, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x04)
            assert run_single_bl_site(g, h, 0x06525B0A) == 2970
            inject_live_pkt(g, h, b0_trig=K_CENTER, b1_trig=0)
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0)
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024
            inject_live_pkt(g, h, b0_trig=0, b1_trig=0x08)
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024
            print("[PASS] Test 8B (Toggle + Rebind + SET Instant 1.00x Reset): pass/arm/step/lock/rebind/reset1x 100% OK!")

            # Test 9: ABI v3 DevLink 热卸载 (S5_DEINIT_UNLOAD + Arena 清零 + 8/8 还原) & 热重载
            name_va = SCRATCH + 0x900
            g.wmem(name_va, b"hzoom.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0, f"unload 失败: rc={rc_un}"
            led_u = vq.read_ledger(g, ledger_addr)
            rec_u = next(r for r in led_u["records"] if r["name"] == "hzoom.s5p")
            assert rec_u["status"] == S5_PLG_UNLOADED, f"预期 S5_PLG_UNLOADED(7), got={rec_u}"
            assert g.rmem(plg_base, 128) == b"\x00" * 128, "热卸载后插件 Arena 未清零!"
            assert_all_hooks_stock(g, prog_bytes, "Hot-Unload deinit", pb3_bytes)
            assert run_single_bl_site(g, h, 0x06525B0A) == 1024

            # 热重载回验证（因关闭菜单已将 CROP 模式持久化到 KV，热重载自动恢复 8/8 BL 激活）
            stage_va = 0x071C0000
            g.wmem(stage_va, hzoom_bytes)
            _, rc_rl = vq.run_thumb(
                g, hot_load_fn, 0x0A002FF0, {RET_TRAP}, h,
                r0=name_va, r1=stage_va, r2=len(hzoom_bytes), r3=0, lr=RET_TRAP,
            )
            assert rc_rl == 0, f"hot_load 失败: rc={rc_rl}"
            assert_all_bl_active(g, prog_bytes, "Post Hot-Reload Persisted CROP", pb3_bytes)
            print("[PASS] Test 9 (ABI v3 Hot-Unload + Arena Zero + Hot-Reload Persist): rc=0, 8/8 restored & re-armed OK!")

        # ==================================================================
        # Run A2 (Test 9B, #144 Bug 1): 跨关机冷启 KV 持久化恢复 HYBRID 模式
        # ==================================================================
        assert any("S5_UD_" in k.upper() for k in persisted_cfg_hybrid), (
            f"关闭菜单后未生成 KV 持久化文件: {list(persisted_cfg_hybrid.keys())}"
        )
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_hzoom_persist_reboot") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)
            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, _canvas = vq.make_hle(persisted_cfg_hybrid, vg)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)
            set_lens_state(g, 1050, 24, 105, use_live_path=True)
            set_rec_state(g, 0)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert_all_bl_active(g, prog_bytes, "Cold-Reboot Persisted HYBRID", pb3_bytes)
            assert run_single_bl_site(g, h, 0x06525B0A) == 3072, "冷启后 HYBRID 3.00x 未自动恢复!"
            ui_st_r = vq.read_ui_state(g, ui_state_addr)
            assert ui_st_r.get("cfg_dirty", 0) == 0, f"冷启持久化回放误置 cfg_dirty: {ui_st_r}"
            print("[PASS] Test 9B (Cold-Reboot Mode Persistence): HYBRID + 3.00x + 8/8 BL auto-restored, dirty=0!")

        # ==================================================================
        # Run B: PB3 延迟加载自愈 + 指纹失配 Fail-Closed + 关机休眠 (S5_DEINIT_POWER_OFF)
        # ==================================================================
        sd_b = {
            "A:\\S5_DK.BIN":       mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":  b"hzoom.s5p\n",
            "A:\\MODS\\hzoom.s5p": hzoom_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_hzoom_guards") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)
            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, _canvas = vq.make_hle(sd_b, vg)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            # Test 2C: 故意破坏 0x0653D6E0 序言指纹 -> 激活必须 Fail-Closed 拒绝 (0/8 写入!)
            orig_box2_prolog = g.rmem(VA_EXTELE_BOX2, 4)
            g.wmem(VA_EXTELE_BOX2, b"\x00\xbf\x00\xbf")
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_key(g, h, 0)
            send_tap(g, h, K_CENTER)  # 尝试切至 HYBRID，应因指纹失配拒绝并回退 OFF
            assert_all_hooks_stock(g, prog_bytes, "Bad Fingerprint Fail-Closed", pb3_bytes)
            g.wmem(VA_EXTELE_BOX2, orig_box2_prolog)
            print("[PASS] Test 2C (03_program Runtime Fingerprint Fail-Closed): mismatched prologue rejected with 0/8 hooks")

            # Test 2B: 清空 PB3 魔数 -> 仅挂 6 处 03_program BL，0/2 PB3 写入；恢复魔数+心跳后自愈至 8/8!
            g.wmem(PB3_BASE, struct.pack("<I", 0))
            send_tap(g, h, K_CENTER)  # OFF -> HYBRID (此时 03_program 正常，PB3 未加载)
            assert_all_bl_active(g, prog_bytes, "PB3 Absent 6/6 Active")
            for va, length, name in PB3_HOOK_SITES:
                assert g.rmem(va, length) == stock_slice(pb3_bytes, va, length, PB3_BASE), (
                    f"PB3 未加载时误写了 {name}!"
                )
            # 模拟 TID 254 加载完成 PB3，推进 250ms 心跳触发 S5SchedSvc 延迟自愈
            g.wmem(PB3_BASE, struct.pack("<I", PB3_LOAD_MAGIC))
            cur_ms = struct.unpack("<I", g.rmem(ADDR_SYSTIM_MS, 4))[0]
            g.wmem(ADDR_SYSTIM_MS, struct.pack("<I", cur_ms + 300))
            hb_stop = VA_HEARTBEAT + 4
            g.wmem(hb_stop, b"\x00\xbf\x00\xbf")
            g.bp(hb_stop)
            try:
                vq.run_thumb(g, VA_HEARTBEAT, 0x0A002FF0, {hb_stop}, h, lr=RET_TRAP)
            finally:
                g.unbp(hb_stop)
            assert_all_bl_active(g, prog_bytes, "PB3 Self-Healed 8/8", pb3_bytes)
            print("[PASS] Test 2B (PB3 S5_PB3_LOAD_MAGIC Guard + S5SchedSvc Self-Heal): 6/6 -> 8/8 OK!")

            # Test 10: 关机休眠热重启 (0x0644F9BE dram_sleep -> S5_DEINIT_POWER_OFF) 全量 8/8 还原
            g.wmem(VA_POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(VA_POWER_OFF + 4)
            vq.run_thumb(g, VA_POWER_OFF, 0x0A002FF0, {VA_POWER_OFF + 4}, h, lr=RET_TRAP)
            assert_all_hooks_stock(g, prog_bytes, "Warm-Reboot dram_sleep", pb3_bytes)
            assert g.rmem(VA_POWER_OFF, 4) == stock_power_off
            assert g.rmem(0x070FC000 + 0x0C, 1)[0] == 0
            print("[PASS] Test 10 (Warm-Reboot 0x0644F9BE dram_sleep): 8/8 BL + power_off + env->loaded=0 restored")

        # ==================================================================
        # Run C: 6 插件全家桶极限共存 (lut17+v_patch+wfm+cinhud+dualiso+hzoom)
        # ==================================================================
        stack_names = ["lut17.s5p", "v_patch.s5p", "wfm.s5p", "cinhud.s5p", "dualiso.s5p", "hzoom.s5p"]
        sd_c = {
            "A:\\S5_DK.BIN":      mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": ("\n".join(stack_names) + "\n").encode("ascii"),
        }
        for pn in stack_names:
            sd_c[f"A:\\MODS\\{pn}"] = (args.mods_dir / pn).read_bytes()
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_hzoom_6stack") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)
            vg = vq.OpenVGCanvas(960, 640)
            h, _counts, _canvas = vq.make_hle(sd_c, vg)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led6 = vq.read_ledger(g, ledger_addr)
            assert led6["loaded_count"] == 6 and "Z" in led6["trace"], f"6 插件加载失败: {led6}"
            assert_all_hooks_stock(g, prog_bytes, "6-Plugin Boot Default OFF", pb3_bytes)

            g.wmem(VA_POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(VA_POWER_OFF + 4)
            vq.run_thumb(g, VA_POWER_OFF, 0x0A002FF0, {VA_POWER_OFF + 4}, h, lr=RET_TRAP)
            assert_all_hooks_stock(g, prog_bytes, "6-Plugin Power-Off Restore", pb3_bytes)
            assert g.rmem(VA_POWER_OFF, 4) == stock_power_off
            print(f"[PASS] Test 11 (6-Plugin Full Stack Coexistence): loaded=6, trace='{led6['trace']}', clean restore OK")

    print(f"\n[DONE] ALL 15/15 hzoom.s5p v2.7 ABI v3 CORTEX-A7 QEMU E2E TESTS PASSED in {time.perf_counter() - t0:.2f}s!")


if __name__ == "__main__":
    main()
