#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Pixel-Level Verification for lut17.s5p.

Tests the REAL compiled ARMv7 Thumb-2 lut17.s5p running inside S5___V29_DEVKIT_BASE.bin + S5_DK.BIN:
  1. OpenVG 960x640 UI rendering of lut17.s5p ("高精度LUT" tab) -> out/lut17_ui.png
  2. Identity 17^3 LUT (A:\LUT\001.S5L, dither OFF): proves 0-error bit-exact 0..255 luma & neutral chroma
  3. High-precision 17^3 Cinema TealOrange (A:\LUT\002.S5L, dither ON vs OFF, 100% vs 50% strength):
     - Measures RMSE vs continuous float64 ground truth
     - Compares quantitatively against legacy 9^3 6-bit 0xBEEF quantization
     - Saves side-by-side visual comparison PNG -> out/lut17_qemu_compare.png
  4. Thumbnail (640x480) zero-overhead bypass, corrupt CRC32 S5L rejection (A:\LUT\004.S5L),
     Card Slot 2 fallback (B:\LUT\005.S5L Tri-X B&W), and atomic core_shutdown() restore!
"""

from __future__ import annotations

import argparse
import json
import math
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

import numpy as np
from PIL import Image

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import bake_s5l  # noqa: E402
import verify_qemu as vq  # noqa: E402

W, H = 1664, 720  # 1664 = 13 * 128 (exact Panasonic CDU 128-byte HW stride alignment!)
Y_ADDR = 0x10000000  # Bank 0 cached phys/VA (0x06000000..0x3FFFFFFF)
C_ADDR = 0x10200000
PARAM_ADDR = 0x0E000000
RET_TRAP = 0x0A003F00
VA_CDU_ENC = 0x068243C0
VA_CDU_A = 0x0677A6E6
VA_CDU_B = 0x06890D38
VA_LV_UPDATE_ALL = 0x066AE6EC
VA_LV_HLG_CALL = 0x066AE702
VA_LV_STYLE_CALL = 0x066AE7C4
VA_LV_APPLY_CALL = 0x066AE7DC
VA_LV_LUT_APPLY = 0x066AE6BC
VA_DAG_BUILD_NORMAL = 0x065406CA
VA_DAG_BUILD_ALT = 0x065406A4
VA_DAG_FN_NORMAL = 0x0653F322
VA_DAG_FN_ALT = 0x0653FD8C
VA_PB3_EXIF_SW_FN = 0x078B25D8
VA_PB3_EXIF_SW_CALL = 0x078B25EA
VA_PB3_EXIF_SW_GET = 0x078B043E
VA_PB3_EXIF_VER_CHK = 0x07855670
VA_PB3_EXIF_VER_PATCH = 0x07855624
ADDR_LIVE_CLOCK = 0x08AA047A  # Verified 0x06795EBE: u16 year, u8 mon,day,hr,min,sec


def clamp_u8(v: float) -> int:
    iv = int(round(v))
    return 0 if iv < 0 else (255 if iv > 255 else iv)


def clamp_s8(v: float) -> int:
    iv = int(round(v))
    return -128 if iv < -128 else (127 if iv > 127 else iv)


def rgb_to_ycbcr(r: int, g: int, b: int) -> tuple[int, int, int]:
    y = clamp_u8(0.299 * r + 0.587 * g + 0.114 * b)
    cb = clamp_s8(-0.168736 * r - 0.331264 * g + 0.5 * b)
    cr = clamp_s8(0.5 * r - 0.418688 * g - 0.081312 * b)
    return y, cb, cr


def ycbcr_to_rgb(y: int, cb: int, cr: int) -> tuple[int, int, int]:
    r = clamp_u8(y + 1.402 * cr)
    g = clamp_u8(y - 0.344136 * cb - 0.714136 * cr)
    b = clamp_u8(y + 1.772 * cb)
    return r, g, b


def make_test_nv16() -> tuple[bytes, bytes]:
    """Create a rich 1600x720 NV16 test chart:
    - Rows   0..179: Smooth 0..255 neutral gray ramp (exact 256-level test + banding test)
    - Rows 180..359: Smooth sky-blue gradient (classic 8-bit sky banding stress test)
    - Rows 360..539: Smooth warm skin-tone gradient (portrait highlight roll-off test)
    - Rows 540..719: 8 saturated Macbeth-style color bars (Red, Green, Blue, Cyan, Magenta, Yellow, Orange, Teal)
    """
    y_buf = bytearray(W * H)
    c_buf = bytearray(W * H)

    # Band 0: Exact 0..255 luma ramp (first 512 cols = 2 px per level 0..255; rest smooth sweep)
    row_y0 = bytearray(W)
    row_c0 = bytearray(W)
    for x in range(0, W, 2):
        lvl = (x // 2) if x < 512 else int(round(((x - 512) * 255) / (W - 512 - 2)))
        row_y0[x] = lvl
        row_y0[x + 1] = min(255, lvl + (1 if x >= 512 and (x & 2) else 0))
        row_c0[x] = 0
        row_c0[x + 1] = 0
    for r in range(0, 180):
        off = r * W
        y_buf[off:off + W] = row_y0
        c_buf[off:off + W] = row_c0

    # Band 1: Smooth sky-blue gradient (dark twilight -> bright cyan sky)
    row_y1 = bytearray(W)
    row_c1 = bytearray(W)
    for x in range(0, W, 2):
        t = x / (W - 2)
        rr = clamp_u8(20 + 135 * t)
        gg = clamp_u8(55 + 150 * t)
        bb = clamp_u8(125 + 125 * t)
        yv, cbv, crv = rgb_to_ycbcr(rr, gg, bb)
        row_y1[x] = yv
        row_y1[x + 1] = yv
        row_c1[x] = cbv & 0xFF
        row_c1[x + 1] = crv & 0xFF
    for r in range(180, 360):
        off = r * W
        y_buf[off:off + W] = row_y1
        c_buf[off:off + W] = row_c1

    # Band 2: Warm portrait skin-tone gradient (deep shadow -> specular highlight)
    row_y2 = bytearray(W)
    row_c2 = bytearray(W)
    for x in range(0, W, 2):
        t = x / (W - 2)
        rr = clamp_u8(45 + 205 * t)
        gg = clamp_u8(28 + 185 * t)
        bb = clamp_u8(20 + 165 * t)
        yv, cbv, crv = rgb_to_ycbcr(rr, gg, bb)
        row_y2[x] = yv
        row_y2[x + 1] = yv
        row_c2[x] = cbv & 0xFF
        row_c2[x + 1] = crv & 0xFF
    for r in range(360, 540):
        off = r * W
        y_buf[off:off + W] = row_y2
        c_buf[off:off + W] = row_c2

    # Band 3: 8 saturated color bars
    bars = [
        (210, 45, 45), (50, 185, 70), (45, 85, 220), (40, 195, 210),
        (205, 55, 195), (235, 215, 50), (235, 130, 40), (35, 135, 145),
    ]
    row_y3 = bytearray(W)
    row_c3 = bytearray(W)
    for x in range(0, W, 2):
        rr, gg, bb = bars[(x * 8) // W]
        yv, cbv, crv = rgb_to_ycbcr(rr, gg, bb)
        row_y3[x] = yv
        row_y3[x + 1] = yv
        row_c3[x] = cbv & 0xFF
        row_c3[x + 1] = crv & 0xFF
    for r in range(540, H):
        off = r * W
        y_buf[off:off + W] = row_y3
        c_buf[off:off + W] = row_c3

    return bytes(y_buf), bytes(c_buf)


def nv16_to_pil(y_bytes: bytes, c_bytes: bytes, w: int, h: int, scale: int = 2) -> Image.Image:
    ow, oh = w // scale, h // scale
    img = Image.new("RGB", (ow, oh))
    px = img.load()
    for oy in range(oh):
        row = oy * scale
        off = row * w
        for ox in range(ow):
            x = (ox * scale) & ~1
            yv = y_bytes[off + x]
            cb = c_bytes[off + x]
            cr = c_bytes[off + x + 1]
            if cb >= 128: cb -= 256
            if cr >= 128: cr -= 256
            px[ox, oy] = ycbcr_to_rgb(yv, cb, cr)
    return img


def make_cdu_param(
    y_addr: int, c_addr: int, w: int, h: int, fmt_48: int = 1, packed: int = 0,
    stride: int | None = None, ch: int = 0, is_est: bool = False,
    size_limit_flag: int | None = None, max_bytes: int | None = None,
) -> bytes:
    """Build verified 0xD0-byte Panasonic CDU hardware JPEG encode param struct (0x068243C0).

    `stride` overrides the natural 128-byte aligned stride, e.g. 2x/3x for the row-decimated
    rate-control estimate pass the camera runs over the same buffer before a JPEG-only still.
    `is_est` sets the hardware estimate flags verified in 03_program.bin @ 0x0689011E/0x068245B0
    (+0x58 = 1 size-limit/bit-count enable, +0x74 = 0xFFFFFFFF unlimited dummy bitstream)."""
    p = bytearray(0xD0)
    if stride is None:
        stride = (w + 127) & ~127
    struct.pack_into("<I", p, 0x00, ch)      # CDU channel (0 or 1)
    struct.pack_into("<I", p, 0x04, y_addr)  # y_addr
    struct.pack_into("<I", p, 0x08, c_addr)  # c_addr
    struct.pack_into("<I", p, 0x20, w)       # width
    struct.pack_into("<I", p, 0x24, h)       # height
    struct.pack_into("<I", p, 0x28, stride)  # y_stride
    struct.pack_into("<I", p, 0x2C, stride)  # c_stride
    struct.pack_into("<I", p, 0x3C, packed)  # 0=semi-planar Y+CbCr
    struct.pack_into("<I", p, 0x44, fmt_48)  # fmt_44
    struct.pack_into("<I", p, 0x48, fmt_48)  # 1=4:2:2 (NV16), 0=4:2:0 (NV12)
    struct.pack_into("<I", p, 0x4C, 0)       # dual_flag = 0
    if is_est:
        struct.pack_into("<I", p, 0x58, 1)           # CDU HW bit 19: estimate pass
        struct.pack_into("<I", p, 0x74, 0xFFFFFFFF)  # unlimited dummy bitstream
    if size_limit_flag is not None:
        struct.pack_into("<I", p, 0x58, size_limit_flag)
    if max_bytes is not None:
        struct.pack_into("<I", p, 0x74, max_bytes)
    return bytes(p)


def eval_ground_truth_rmse(
    orig_y: bytes, orig_c: bytes, out_y: bytes, out_c: bytes,
    rgb_fn, strength: float = 1.0,
) -> tuple[float, float]:
    """Compare QEMU NV16 output against continuous float64 ground truth across all 4 chart bands."""
    sq_y, sq_c, n = 0.0, 0.0, 0
    for row in (10, 11, 220, 221, 420, 421, 620, 621):
        off = row * W
        for x in range(0, W, 2):
            iy = orig_y[off + x]
            icb = orig_c[off + x]; icb = icb - 256 if icb >= 128 else icb
            icr = orig_c[off + x + 1]; icr = icr - 256 if icr >= 128 else icr
            r = max(0.0, min(255.0, iy + 1.402 * icr)) / 255.0
            g = max(0.0, min(255.0, iy - 0.344136 * icb - 0.714136 * icr)) / 255.0
            b = max(0.0, min(255.0, iy + 1.772 * icb)) / 255.0
            ro, go, bo = rgb_fn(r, g, b)
            r255, g255, b255 = ro * 255.0, go * 255.0, bo * 255.0
            gy = 0.299 * r255 + 0.587 * g255 + 0.114 * b255
            gcb = -0.168736 * r255 - 0.331264 * g255 + 0.5 * b255
            gcr = 0.5 * r255 - 0.418688 * g255 - 0.081312 * b255
            gy = iy + (gy - iy) * strength
            gcb = icb + (gcb - icb) * strength
            gcr = icr + (gcr - icr) * strength

            oy = out_y[off + x]
            ocb = out_c[off + x]; ocb = ocb - 256 if ocb >= 128 else ocb
            ocr = out_c[off + x + 1]; ocr = ocr - 256 if ocr >= 128 else ocr
            sq_y += (oy - gy) ** 2
            sq_c += 0.5 * ((ocb - gcb) ** 2 + (ocr - gcr) ** 2)
            n += 1
    return math.sqrt(sq_y / n), math.sqrt(sq_c / n)


def eval_legacy_beef9_rmse(orig_y: bytes, orig_c: bytes, s5l_bytes: bytes, rgb_fn) -> tuple[float, float]:
    """Simulate legacy 9^3 6-bit 0xBEEF -> 9^3 YCbCr pipeline for A/B quantitative comparison."""
    beef = struct.unpack_from("<1460H", s5l_bytes, bake_s5l.S5L_HEADER_SIZE)
    rgb9 = [(0, 0, 0)] * 729
    for i in range(729):
        off = bake_s5l.BEEF9_SLOT_OFF[i]
        w0 = beef[2 + off * 2]
        w1 = beef[2 + off * 2 + 1]
        r6 = w0 & 0x3F
        b6 = (w0 >> 6) & 0x3F
        g6 = ((w0 >> 12) & 0x0F) | ((w1 & 0x03) << 4)
        rgb9[i] = ((r6 << 2) | (r6 >> 4), (g6 << 2) | (g6 >> 4), (b6 << 2) | (b6 >> 4))

    def samp9(tbl, a, b, c):
        ai, aw = a >> 5, a & 31
        bi, bw = b >> 5, b & 31
        ci, cw = c >> 5, c & 31
        base = ci * 81 + bi * 9 + ai
        v0, v3 = tbl[base], tbl[base + 91]
        if aw >= bw:
            if bw >= cw:   v1, v2, w1, w2, w3 = tbl[base + 1], tbl[base + 10], aw, bw, cw
            elif aw >= cw: v1, v2, w1, w2, w3 = tbl[base + 1], tbl[base + 82], aw, cw, bw
            else:          v1, v2, w1, w2, w3 = tbl[base + 81], tbl[base + 82], cw, aw, bw
        else:
            if cw > bw:    v1, v2, w1, w2, w3 = tbl[base + 81], tbl[base + 90], cw, bw, aw
            elif cw > aw:  v1, v2, w1, w2, w3 = tbl[base + 9], tbl[base + 90], bw, cw, aw
            else:          v1, v2, w1, w2, w3 = tbl[base + 9], tbl[base + 10], bw, aw, cw
        return tuple(v0[k] + (((v1[k] - v0[k]) * w1 + (v2[k] - v1[k]) * w2 + (v3[k] - v2[k]) * w3 + 16) >> 5) for k in range(3))

    ycbcr9 = []
    for cr_i in range(9):
        cr = (255 if cr_i == 8 else cr_i * 32) - 128
        for cb_i in range(9):
            cb = (255 if cb_i == 8 else cb_i * 32) - 128
            for y_i in range(9):
                y = 255 if y_i == 8 else y_i * 32
                rr = clamp_u8(y + ((359 * cr + 128) >> 8))
                gg = clamp_u8(y - ((88 * cb + 183 * cr + 128) >> 8))
                bb = clamp_u8(y + ((454 * cb + 128) >> 8))
                ro, go, bo = samp9(rgb9, rr, gg, bb)
                yo = clamp_u8((77 * ro + 150 * go + 29 * bo + 128) >> 8)
                cbo = clamp_s8((-43 * ro - 85 * go + 128 * bo + 128) >> 8) + 128
                cro = clamp_s8((128 * ro - 107 * go - 21 * bo + 128) >> 8) + 128
                ycbcr9.append((yo, cbo, cro))

    out_y, out_c = bytearray(orig_y), bytearray(orig_c)
    for row in (10, 11, 220, 221, 420, 421, 620, 621):
        off = row * W
        for x in range(0, W, 2):
            iy = orig_y[off + x]
            icb = orig_c[off + x]; icb = icb - 256 if icb >= 128 else icb
            icr = orig_c[off + x + 1]; icr = icr - 256 if icr >= 128 else icr
            yo, cbo, cro = samp9(ycbcr9, iy, icb + 128, icr + 128)
            out_y[off + x] = yo
            out_c[off + x] = (cbo - 128) & 0xFF
            out_c[off + x + 1] = (cro - 128) & 0xFF
    return eval_ground_truth_rmse(orig_y, orig_c, bytes(out_y), bytes(out_c), rgb_fn, 1.0)


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for lut17.s5p"))
    args = ap.parse_args()
    t0 = time.perf_counter()
    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    lut17_bin = args.mods_dir / "lut17.s5p"
    # Verify strip cache maintenance uses DCCIMVAC (c7, c14, 1) rather than DCIMVAC (c7, c6, 1)
    # so upstream photo plugins chained in s5_photo.c never have dirty cache lines dropped.
    lut17_blob = lut17_bin.read_bytes()
    _plg_sz = struct.unpack_from("<I", lut17_blob, 12)[0]
    _plg_code = lut17_blob[32 : 32 + _plg_sz]
    _dcimvac, _dccimvac = 0, 0
    for _off in range(0, len(_plg_code) - 2, 2):
        _hw1, _hw2 = struct.unpack_from("<HH", _plg_code, _off)
        if _hw1 == 0xEE07:
            if (_hw2 & 0x0FFF) == 0x0F36:
                _dcimvac += 1
            elif (_hw2 & 0x0FFF) == 0x0F3E:
                _dccimvac += 1
    assert _dcimvac == 0 and _dccimvac > 0, (
        f"lut17.s5p cache maintenance gate failed: DCIMVAC={_dcimvac}, DCCIMVAC={_dccimvac}"
    )
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    core_shutdown_addr = int(exp["core_shutdown"], 16)

    orig_y, orig_c = make_test_nv16()
    s5l_id = bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "Identity Test")
    s5l_to = bake_s5l.bake_s5l_bytes(bake_s5l.preset_teal_orange, "Cinema TealOrange")
    s5l_nc = bake_s5l.bake_s5l_bytes(bake_s5l.preset_fuji_nc, "Classic Neg")
    s5l_bad = bytearray(s5l_nc); s5l_bad[100] ^= 0x01  # 1-bit corruption for CRC32 rejection test
    s5l_bw = bake_s5l.bake_s5l_bytes(bake_s5l.preset_bw_trix, "Tri-X B&W")
    s5l33_id = bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "ID 33", grid_size=33)
    s5l33_to = bake_s5l.bake_s5l_bytes(bake_s5l.preset_teal_orange, "TealOrange33", grid_size=33)

    with tempfile.TemporaryDirectory(prefix="s5-lut17-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin = unpack_dir / "05_postboot1.bin"
        pb3_bin = unpack_dir / "07_postboot3.bin"
        prog_raw = prog_bin.read_bytes()
        pb3_raw = pb3_bin.read_bytes()
        stock_a = prog_raw[VA_CDU_A - 0x06280000:VA_CDU_A - 0x06280000 + 4]
        stock_b = prog_raw[VA_CDU_B - 0x06280000:VA_CDU_B - 0x06280000 + 4]
        stock_hlg = prog_raw[VA_LV_HLG_CALL - 0x06280000:VA_LV_HLG_CALL - 0x06280000 + 4]
        stock_style = prog_raw[VA_LV_STYLE_CALL - 0x06280000:VA_LV_STYLE_CALL - 0x06280000 + 4]
        stock_apply = prog_raw[VA_LV_APPLY_CALL - 0x06280000:VA_LV_APPLY_CALL - 0x06280000 + 4]
        stock_dag_norm = prog_raw[VA_DAG_BUILD_NORMAL - 0x06280000:VA_DAG_BUILD_NORMAL - 0x06280000 + 4]
        stock_dag_alt = prog_raw[VA_DAG_BUILD_ALT - 0x06280000:VA_DAG_BUILD_ALT - 0x06280000 + 4]
        stock_pb3_exif = pb3_raw[VA_PB3_EXIF_SW_CALL - 0x07707000:VA_PB3_EXIF_SW_CALL - 0x07707000 + 4]

        y_in_path = td_path / "orig_y.bin"
        c_in_path = td_path / "orig_c.bin"
        y_in_path.write_bytes(orig_y)
        c_in_path.write_bytes(orig_c)

        # Generate real Panasonic 17^3 .VLT (0..4095) and Adobe 33^3 .CUB (float + DOMAIN_MIN/MAX)
        def make_vlt_bytes(fn, title: str = "TealOrange VLT", n: int = 17) -> bytes:
            lines = [f'TITLE "{title}"\n', "VLT_1D_LUT 0\n"]
            for bi in range(n):
                b = bi / (n - 1)
                for gi in range(n):
                    g = gi / (n - 1)
                    for ri in range(n):
                        ro, go, bo = fn(ri / (n - 1), g, b)
                        r12 = max(0, min(4095, int(round(ro * 4095.0))))
                        g12 = max(0, min(4095, int(round(go * 4095.0))))
                        b12 = max(0, min(4095, int(round(bo * 4095.0))))
                        lines.append(f"{r12} {g12} {b12}\n")
            return "".join(lines).encode("ascii")

        def make_cube_bytes(fn, title: str = "Kodak 2383", n: int = 33) -> bytes:
            lines = [
                f'TITLE "{title}"\n',
                f"LUT_3D_SIZE {n}\n",
                "DOMAIN_MIN 0.000000 0.000000 0.000000\n",
                "DOMAIN_MAX 1.000000 1.000000 1.000000\n",
            ]
            for bi in range(n):
                b = bi / (n - 1)
                for gi in range(n):
                    g = gi / (n - 1)
                    for ri in range(n):
                        ro, go, bo = fn(ri / (n - 1), g, b)
                        lines.append(f"{ro:.6f} {go:.6f} {bo:.6f}\n")
            return "".join(lines).encode("ascii")

        vlt_to_bytes = make_vlt_bytes(bake_s5l.preset_teal_orange, "VLT TealOrange", 17)
        cub_nc_bytes = make_cube_bytes(bake_s5l.preset_fuji_nc, "Kodak 2383", 33)
        cub_to_bytes = make_cube_bytes(bake_s5l.preset_teal_orange, "Cube TealOrange", 33)

        sd = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\001.S5L": s5l_id,
            "A:\\LUT\\002.S5L": s5l_to,
            "A:\\LUT\\003.S5L": s5l_nc,
            "A:\\LUT\\004.S5L": bytes(s5l_bad),
            "B:\\LUT\\005.S5L": s5l_bw,
            "A:\\LUT\\006.S5L": s5l33_id,
            "A:\\LUT\\007.S5L": s5l33_to,
            "A:\\LUT\\008.VLT": vlt_to_bytes,
            "A:\\LUT\\009.CUB": cub_nc_bytes,
        }

        loads = [
            (prog_bin, 0x06280000),
            (pb1_bin, 0x07267000),
            (pb3_bin, 0x07707000),
            (y_in_path, Y_ADDR),
            (c_in_path, C_ADDR),
        ]

        def run_shot(
            qb: vq.QemuBox, g: vq.GDB, h: dict,
            w: int = W, hgt: int = H, site: int = VA_CDU_A, fmt_48: int = 1,
            stride: int | None = None, ch: int = 0, is_est: bool = False,
            y_addr: int = Y_ADDR, c_addr: int = C_ADDR, read_back: bool = True,
            size_limit_flag: int | None = None, max_bytes: int | None = None,
        ) -> tuple[bytes, bytes]:
            g.wmem(PARAM_ADDR, make_cdu_param(
                y_addr, c_addr, w, hgt, fmt_48=fmt_48, stride=stride, ch=ch, is_est=is_est,
                size_limit_flag=size_limit_flag, max_bytes=max_bytes,
            ))
            g.bp(site + 4)
            _, rv = vq.run_thumb(g, site, 0x0A002FF0, {site + 4}, h, r0=PARAM_ADDR)
            assert rv == 0x12C, f"CDU enc return {rv:#x} != 0x12C"
            g.unbp(site + 4)
            if not read_back:
                return b"", b""
            yp = td_path / "out_y.bin"
            cp = td_path / "out_c.bin"
            c_h = hgt if fmt_48 else (hgt // 2)
            qb.qmp.cmd("pmemsave", {"val": y_addr, "size": w * hgt, "filename": str(yp)})
            qb.qmp.cmd("pmemsave", {"val": c_addr, "size": w * c_h, "filename": str(cp)})
            return yp.read_bytes(), cp.read_bytes()

        def dump_frame(
            qb: vq.QemuBox, fw: int = W, fh: int = H,
            y_addr: int = Y_ADDR, c_addr: int = C_ADDR, fmt_48: int = 1,
        ) -> tuple[bytes, bytes]:
            """Full fw x fh NV16/NV12 frame as it sits in RAM (natural stride == fw)."""
            yp = td_path / "frame_y.bin"
            cp = td_path / "frame_c.bin"
            c_h = fh if fmt_48 else (fh // 2)
            qb.qmp.cmd("pmemsave", {"val": y_addr, "size": fw * fh, "filename": str(yp)})
            qb.qmp.cmd("pmemsave", {"val": c_addr, "size": fw * c_h, "filename": str(cp)})
            return yp.read_bytes(), cp.read_bytes()

        # Helper to boot a fresh QemuBox with pristine NV16 already preloaded at Y_ADDR/C_ADDR!
        def boot_lut17(custom_sd: dict[str, bytes] | None = None, extra_loads=(), *, bank1_alias=False):
            qb = vq.QemuBox(qemu_bin, "3G", [*loads, *extra_loads], td_path / f"run_{time.time_ns()}")
            qb.__enter__()
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP, bank1_alias=bank1_alias)
            vg = vq.OpenVGCanvas(960, 640)
            h, c, canvas = vq.make_hle(sd if custom_sd is None else custom_sd, vg)
            # HLE stub for 0x068243C0 (cdu_jpeg_enc_start): simply returns 0x12C (CDU OK)
            def cdu_enc_stub(gg: vq.GDB) -> None:
                gg.wreg(0, 0x12C)
                gg.wreg(15, gg.rreg(14) & ~1)
            h[VA_CDU_ENC] = cdu_enc_stub
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, 0x06475E66]:
                g.bp(a)
            # Seed verified DC-S5 live camera clock RAM struct (2026-01-19 21:34:00)
            g.wmem(ADDR_LIVE_CLOCK, struct.pack("<HBBBBB", 2026, 1, 19, 21, 34, 0))
            # Trigger Stage-1 boot via soft key + pump 1 heartbeat for deferred lut17 catalog hydrate
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "lut17.s5p", f"Load failed: {led}"
            # Open Control Panel (focus lands directly on L1 "高精度LUT" -> Right List Row 0!)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)

            def key(b0: int = 0, b1: int = 0):
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                struct.pack_into("<I", pkt, 0x14, b1)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            return qb, g, h, c, canvas, key

        # Hardware-verified physical key masks (s5_ui_mgr.c ui_decode_phys_pkt):
        # pkt[1] (+0x04): 0x01=LEFT, 0x02=RIGHT, 0x04=UP, 0x08=DOWN, 0x10=SET
        # pkt[5] (+0x14): 0x01=DIAL_L (-1), 0x02=DIAL_R (+1)
        K_DOWN, K_SET = 0x08, 0x10

        # --- Scenario 1: Identity Bit-Exact Test (001.S5L, Dither OFF) + UI Render ---
        qb, g, h, c, canvas, key = boot_lut17()
        try:
            vg_pre = canvas.snapshot_vg_state()
            # Default mode is already 1 (SD: 001.S5L Identity)! Release guard, DOWN x7 -> row 7 (Bayer防断层): toggle OFF
            key(b0=0)
            for _ in range(7): key(b0=K_DOWN)
            key(b0=K_SET)
            # Render UI screenshot -> out/lut17_ui.png
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak!"
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_ui.png")

            # Shoot 1600x720 with Identity LUT (dither OFF)
            out_y, out_c = run_shot(qb, g, h)
            # Verify ALL 256 luma levels 0..255 on row 10 cols 0..511 are 100% BIT-EXACT!
            max_y_err = 0
            max_c_err = 0
            for lvl in range(256):
                oy = out_y[10 * W + lvl * 2]
                ocb = out_c[10 * W + lvl * 2]
                ocr = out_c[10 * W + lvl * 2 + 1]
                max_y_err = max(max_y_err, abs(oy - lvl))
                max_c_err = max(max_c_err, ocb if ocb < 128 else 256 - ocb, ocr if ocr < 128 else 256 - ocr)
            assert max_y_err == 0 and max_c_err == 0, f"Identity NOT bit-exact! max_y={max_y_err}, max_c={max_c_err}"
            print(f"[PASS] QEMU Test 1 (17^3 Identity 0..255 + UI): max_Y_err=0, max_C_err=0 (100% bit-exact!), UI saved -> out/lut17_ui.png")
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 2: High-Precision 17^3 Cinema TealOrange (002.S5L, 100% + Bayer ON) ---
        qb, g, h, c, _, key = boot_lut17()
        try:
            key(b0=0)
            key(b0=K_DOWN)  # row 1 (mode, default 1 = 001.S5L)
            key(b1=0x02)    # mode 1 -> 2 (SD: 002.S5L Cinema TealOrange)
            # Verify thumbnail bypass (640x480) BEFORE full shot
            thumb_y, thumb_c = run_shot(qb, g, h, w=640, hgt=480, site=VA_CDU_B)
            assert thumb_y == orig_y[:640 * 480] and thumb_c == orig_c[:640 * 480], "Thumbnail was modified!"
            # Now run full 1600x720 shot on Site B (0x06890D38) with 100% TealOrange + 2x2 Bayer dithering
            t_shot = time.perf_counter()
            to100_y, to100_c = run_shot(qb, g, h, site=VA_CDU_B)
            dt_shot = time.perf_counter() - t_shot
            rmse_y_17, rmse_c_17 = eval_ground_truth_rmse(orig_y, orig_c, to100_y, to100_c, bake_s5l.preset_teal_orange, 1.0)
            rmse_y_9, rmse_c_9 = eval_legacy_beef9_rmse(orig_y, orig_c, s5l_to, bake_s5l.preset_teal_orange)
            assert rmse_y_17 < 1.0 and rmse_c_17 < 1.0, f"17^3 RMSE too high: Y={rmse_y_17:.3f}, C={rmse_c_17:.3f}"
            assert rmse_y_17 < rmse_y_9 and rmse_c_17 < rmse_c_9, (
                f"17^3 ({rmse_y_17:.3f}/{rmse_c_17:.3f}) should beat legacy 9^3 6-bit ({rmse_y_9:.3f}/{rmse_c_9:.3f})!"
            )
            print(
                f"[PASS] QEMU Test 2 (Site B 0x06890D38 17^3 TealOrange 100% + 4x4 Bayer, 1600x720 in {dt_shot:.2f}s): "
                f"RMSE Y={rmse_y_17:.3f} (vs legacy 9^3 6-bit {rmse_y_9:.3f}, -{100*(1-rmse_y_17/rmse_y_9):.1f}% err), "
                f"RMSE C={rmse_c_17:.3f} (vs legacy 9^3 6-bit {rmse_c_9:.3f}, -{100*(1-rmse_c_17/rmse_c_9):.1f}% err) | Thumbnail bypass=OK!"
            )
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 3: Pass-2 Rate-Control Dedup + Strength 50% Blend (002.S5L @ 50%) ---
        qb, g, h, c, _, key = boot_lut17()
        try:
            key(b0=0)
            key(b0=K_DOWN)  # row 1 (mode)
            key(b1=0x02)    # mode 1 -> 2 (SD: 002.S5L)
            key(b0=K_DOWN)  # row 2 (LUT强度, default 100%, step 5%)
            for _ in range(10): key(b1=0x01)  # DIAL_L x10 -> 50%
            to50_y, to50_c = run_shot(qb, g, h, site=VA_CDU_B)
            # Simulate Panasonic Pass-2 rate-control retry on the EXACT same Y/C buffer!
            to50_y2, to50_c2 = run_shot(qb, g, h, site=VA_CDU_B)
            assert to50_y2 == to50_y and to50_c2 == to50_c, "Pass-2 retry double-baked the LUT!"
            rmse_y_50, rmse_c_50 = eval_ground_truth_rmse(orig_y, orig_c, to50_y, to50_c, bake_s5l.preset_teal_orange, 0.5)
            assert rmse_y_50 < 1.0 and rmse_c_50 < 1.0, f"50% blend RMSE too high: Y={rmse_y_50:.3f}, C={rmse_c_50:.3f}"
            print(f"[PASS] QEMU Test 3 (Site B Pass-2 Dedup=BIT-EXACT + 50% Strength Blend): RMSE Y={rmse_y_50:.3f}, C={rmse_c_50:.3f}!")
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 4: Corrupt CRC32 Reject + B:\ Fallback B&W (NV12 4:2:0!) + Unified S5_DK.LOG + Atomic Shutdown ---
        sd_s4 = dict(sd)
        sd_s4["A:\\S5_UD_A.BIN"] = vq.make_debug_kv_bytes(1)
        qb, g, h, c, _, key = boot_lut17(sd_s4)
        try:
            key(b0=0)
            key(b0=K_DOWN)  # row 1 (mode)
            for _ in range(3): key(b1=0x02)  # mode 1 -> 4 (SD: 004.S5L corrupt CRC32)
            bad_y, bad_c = run_shot(qb, g, h, site=VA_CDU_A)
            assert bad_y == orig_y and bad_c == orig_c, "Corrupt CRC32 S5L should NOT modify pixels!"
            key(b1=0x02)  # mode 4 -> 5 (SD: 005.S5L only on B:\ -> Tri-X B&W!)
            bw_y, bw_c = run_shot(qb, g, h, site=VA_CDU_A, fmt_48=0)  # NV12 4:2:0!
            # Check that all 8 saturated color bars (NV12 C row 310 = Y row 620) are desaturated (|Cb|,|Cr| <= 1)
            max_bw_chroma = 0
            for x in range(0, W, 2):
                cb = bw_c[310 * W + x]; cb = cb - 256 if cb >= 128 else cb
                cr = bw_c[310 * W + x + 1]; cr = cr - 256 if cr >= 128 else cr
                max_bw_chroma = max(max_bw_chroma, abs(cb), abs(cr))
            assert max_bw_chroma <= 1, f"B:\\LUT\\005.S5L NV12 B&W failed: max chroma={max_bw_chroma}"

            # Verify eglSwapBuffers/format_status does ZERO SD I/O and LUT17.LOG is never created!
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert "A:\\LUT17.LOG" not in sd_s4, "LUT17.LOG must NEVER be written (unified into A:\\S5_DK.LOG)!"
            # Close menu -> flushes unified A:\S5_DK.LOG containing [lut17] bake telemetry!
            key(b0=0x2000)
            assert "A:\\LUT17.LOG" not in sd_s4 and "A:\\S5_DK.LOG" in sd_s4, f"Unified S5_DK.LOG missing! files={list(sd_s4.keys())}"
            log_txt = sd_s4["A:\\S5_DK.LOG"].decode("utf-8", errors="replace")
            assert "[lut17] baked=1 DAG=1/0" in log_txt and f"{W}x{H}" in log_txt, f"Unexpected unified S5_DK.LOG:\n{log_txt}"
            assert "pri=222" in log_txt and "mono=1" in log_txt and f"rows={H}/0/0" in log_txt, (
                f"Expected V2 pri=222, mono=1, and exact non-double-counted rows={H}/0/0 in unified S5_DK.LOG:\n{log_txt}"
            )

            # Atomic core_shutdown() restores ALL 7 hooks (CDU A/B + DAG norm/alt + LV HLG/style/apply BLs) to exact stock bytes!
            _, rem = vq.run_thumb(g, core_shutdown_addr, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert rem == 0
            assert g.rmem(VA_CDU_A, 4) == stock_a and g.rmem(VA_CDU_B, 4) == stock_b
            assert g.rmem(VA_DAG_BUILD_NORMAL, 4) == stock_dag_norm
            assert g.rmem(VA_DAG_BUILD_ALT, 4) == stock_dag_alt
            assert g.rmem(VA_LV_HLG_CALL, 4) == stock_hlg
            assert g.rmem(VA_LV_STYLE_CALL, 4) == stock_style
            assert g.rmem(VA_LV_APPLY_CALL, 4) == stock_apply
            assert g.rmem(VA_PB3_EXIF_SW_CALL, 4) == stock_pb3_exif
            print(f"[PASS] QEMU Test 4 (CRC32 Reject + B:\\ NV12 B&W max_chroma={max_bw_chroma} + Unified S5_DK.LOG + Atomic Restore A/B/DAG2/LV3/EXIF): 100% PASS!")
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 5: Retro Quartz Red Date Stamp (Tri-X B&W + Red Stamp & Standalone LUT OFF Stamp) ---
        stamp_crops = []
        qb, g, h, c, canvas, key = boot_lut17()
        try:
            key(b0=0)
            key(b0=K_DOWN)                    # row 1 (当前LUT)
            for _ in range(4): key(b1=0x02)   # mode 1 -> 5 (B:\LUT\005.S5L Tri-X B&W)
            for _ in range(3): key(b0=K_DOWN) # row 4 (时间水印, default 0=关闭)
            key(b1=0x02)                      # fmt 0 -> 1 ('26  1 19)
            key(b0=K_DOWN)                    # row 5 (水印大小, default 1=中)
            key(b1=0x02)                      # size 1 -> 2 (大, crisp detail at 1664x720)
            # Re-render UI showing live "'26  1 19" preview under renamed "LUT" tab!
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_ui.png")

            st_y, st_c = run_shot(qb, g, h, site=VA_CDU_B)
            # Verify top-left remains B&W (|Cb|,|Cr| <= 1) while bottom-right has vivid glowing red LED!
            max_tl_c = 0
            for x in range(0, 400, 2):
                cb = st_c[620 * W + x]; cb = cb - 256 if cb >= 128 else cb
                cr = st_c[620 * W + x + 1]; cr = cr - 256 if cr >= 128 else cr
                max_tl_c = max(max_tl_c, abs(cb), abs(cr))
            max_br_cr, min_br_cb, red_px, min_stamp_y = -128, 127, 0, 255
            for row in range(H - 120, H):
                off = row * W
                for x in range(W - 480, W, 2):
                    cb = st_c[off + x]; cb = cb - 256 if cb >= 128 else cb
                    cr = st_c[off + x + 1]; cr = cr - 256 if cr >= 128 else cr
                    if cr > max_br_cr: max_br_cr = cr
                    if cb < min_br_cb: min_br_cb = cb
                    if cr >= 40 and cb <= -15:
                        red_px += 1
                        y_px = st_y[off + x]
                        if y_px < min_stamp_y: min_stamp_y = y_px
            assert max_tl_c <= 1, f"Tri-X B&W outside stamp not neutral: {max_tl_c}"
            # Note: with reference-calibrated 35mm film-gate margins, stamp lands over light-gray
            # Tri-X band (~Y=170..180); Screen+DIR glow stays luminous (min_stamp_y >= 150, never darkened!)
            assert max_br_cr >= 48 and min_br_cb <= -20 and red_px >= 180 and min_stamp_y >= 150, (
                f"Red quartz stamp missing or darkened! max_cr={max_br_cr}, min_cb={min_br_cb}, "
                f"red_px={red_px}, min_y={min_stamp_y}"
            )
            im_st1 = nv16_to_pil(st_y, st_c, W, H, scale=1).crop((W - 480, H - 120, W, H))
            stamp_crops.append(im_st1)

            # Now test Standalone Mode (LUT OFF!) on pure-black film frame with Formats 1, 2, 3
            dark_y_p = td_path / "dark_y.bin"
            dark_c_p = td_path / "dark_c.bin"
            dark_y_p.write_bytes(bytes(W * H))
            dark_c_p.write_bytes(bytes(W * H))
            for _ in range(5): key(b0=0x04)   # UP x5 -> row 0 (启用直出LUT)
            key(b0=K_SET)                     # toggle LUT OFF!
            for _ in range(4): key(b0=K_DOWN) # row 4 (时间水印, currently 1)

            for fmt_idx in (1, 2, 3):
                g.wmem(Y_ADDR + (H - 130) * W, bytes(130 * W))
                g.wmem(C_ADDR + (H - 130) * W, bytes(130 * W))
                dy, dc = run_shot(qb, g, h, site=VA_CDU_B)
                # Pass-2 retry in standalone stamp-only mode (!do_lut && do_stamp) must NOT double-stamp!
                dy2, dc2 = run_shot(qb, g, h, site=VA_CDU_B)
                assert dy2 == dy and dc2 == dc, f"Standalone stamp-only fmt={fmt_idx} double-stamped on Pass-2 retry!"
                # Verify standalone stamp ran even with LUT OFF, with both glowing core & soft halation!
                d_red, d_halo = 0, 0
                for row in range(H - 120, H):
                    off = row * W
                    for x in range(W - 480, W, 2):
                        cr = dc[off + x + 1]; cr = cr - 256 if cr >= 128 else cr
                        if cr >= 40: d_red += 1
                        elif cr >= 10: d_halo += 1
                assert d_red >= 180 and d_halo >= 120, (
                    f"Standalone LUT-OFF stamp fmt={fmt_idx} failed: red_px={d_red}, halo_px={d_halo}"
                )
                stamp_crops.append(nv16_to_pil(dy, dc, W, H, scale=1).crop((W - 480, H - 120, W, H)))
                if fmt_idx < 3:
                    key(b1=0x02)  # advance format 1->2->3

            # Also verify NV12 4:2:0 (fmt_48=0) 2x2 tiled glow path end-to-end on Cortex-A7!
            # Fresh ISP frame in reused DRAM pool: update row 0 so LRU row0_fp distinguishes it from fmt=3.
            g.wmem(Y_ADDR, b"\x08" * 64)
            g.wmem(Y_ADDR + (H - 130) * W, bytes(130 * W))
            g.wmem(C_ADDR + ((H // 2) - 66) * W, bytes(66 * W))
            _, dc_nv12 = run_shot(qb, g, h, site=VA_CDU_B, fmt_48=0)
            nv12_red, nv12_halo = 0, 0
            for row in range((H // 2) - 60, H // 2):
                off = row * W
                for x in range(W - 480, W, 2):
                    cr = dc_nv12[off + x + 1]; cr = cr - 256 if cr >= 128 else cr
                    if cr >= 40: nv12_red += 1
                    elif cr >= 10: nv12_halo += 1
            assert nv12_red >= 90 and nv12_halo >= 60, (
                f"NV12 4:2:0 quartz stamp failed: red_px={nv12_red}, halo_px={nv12_halo}"
            )

            print(
                f"[PASS] QEMU Test 5 (Retro Quartz Red Date Stamp: Tri-X B&W+Red Cr={max_br_cr}, Cb={min_br_cb}, "
                f"red_px={red_px} + Standalone NV16 Fmt 1/2/3 & NV12 4:2:0 red={nv12_red}, halo={nv12_halo}): 100% PASS!"
            )
        finally:
            qb.__exit__(None, None, None)

        # Save zoomed visual proof of all 4 quartz stamp renders -> out/lut17_stamp_preview.png
        st_sheet = Image.new("RGB", (480 * 2 + 12, 120 * 2 + 12), (24, 24, 24))
        for idx, crop in enumerate(stamp_crops):
            st_sheet.paste(crop, ((idx % 2) * 492, (idx // 2) * 132))
        st_sheet_path = DEVKIT_ROOT / "out" / "lut17_stamp_preview.png"
        st_sheet.resize((st_sheet.width * 2, st_sheet.height * 2), Image.Resampling.NEAREST).save(st_sheet_path)

        # --- Scenario 6: True 33^3 Direct-YCbCr Identity (Bit-Exact!) + 33^3 TealOrange Accuracy vs 17^3 ---
        qb, g, h, c, _, key = boot_lut17()
        try:
            key(b0=0)
            key(b0=K_DOWN)                    # row 1 (当前LUT, currently 1)
            for _ in range(5): key(b1=0x02)   # mode 1 -> 6 (A:\LUT\006.S5L: 33^3 Identity!)
            for _ in range(6): key(b0=K_DOWN) # row 7 (Bayer防断层) -> toggle OFF for bit-exact identity
            key(b0=K_SET)
            id33_y, id33_c = run_shot(qb, g, h, site=VA_CDU_B)
            max_y33, max_c33 = 0, 0
            for lvl in range(256):
                oy = id33_y[10 * W + lvl * 2]
                ocb = id33_c[10 * W + lvl * 2]
                ocr = id33_c[10 * W + lvl * 2 + 1]
                max_y33 = max(max_y33, abs(oy - lvl))
                max_c33 = max(max_c33, ocb if ocb < 128 else 256 - ocb, ocr if ocr < 128 else 256 - ocr)
            assert max_y33 == 0 and max_c33 == 0, f"33^3 Identity NOT bit-exact! max_y={max_y33}, max_c={max_c33}"

            # Re-enable Bayer, switch to mode 7 (A:\LUT\007.S5L: 33^3 TealOrange)
            key(b0=K_SET)
            for _ in range(6): key(b0=0x04)   # UP x6 -> row 1 (当前LUT)
            key(b1=0x02)                      # 6 -> 7 (007.S5L)
            run_shot(qb, g, h, w=640, hgt=480, site=VA_CDU_B)  # reset Pass-2 dedup
            to33_y, to33_c = run_shot(qb, g, h, site=VA_CDU_B)
            rmse_y_33, rmse_c_33 = eval_ground_truth_rmse(orig_y, orig_c, to33_y, to33_c, bake_s5l.preset_teal_orange, 1.0)
            assert rmse_y_33 < 0.85 and rmse_c_33 < 0.85, f"33^3 RMSE too high: Y={rmse_y_33:.3f}, C={rmse_c_33:.3f}"
            print(
                f"[PASS] QEMU Test 6 (True 33^3 Identity max_err=0 + 33^3 TealOrange): "
                f"RMSE Y={rmse_y_33:.3f} (vs 17^3 {rmse_y_17:.3f}), RMSE C={rmse_c_33:.3f} (vs 17^3 {rmse_c_17:.3f})!"
            )
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 7: Real Firmware 0x066AE6EC Live View ISP Sync Survival ---
        # Tests: (a) UI toggle ON, (b) ISO/param resync clobbering 0x08CC576A/B/C to 0,
        # (c) HLG photo style (0x0C) bypass, (d) 0x08AA45B5 suppression deferral + recovery,
        # (e) Playback mode (0x08AA0CA7==2) isolation + Rec recovery, (f) clean disable & restore!
        qb, g, h, c, _, key = boot_lut17()
        try:
            STOCK_SLOT1_PTR = 0x0E001200
            g.wmem(STOCK_SLOT1_PTR, struct.pack("<HH", 0xBEEF, 1))
            g.wmem(0x08A9D47C + 4, struct.pack("<I", STOCK_SLOT1_PTR))
            g.wmem(0x08AA0CA7, b"\x01")  # disp_mode = 1 (Live View / Rec)
            g.wmem(0x08AA45B5, b"\x00")  # suppressed = 0
            g.wmem(0x08CC1864, b"\x00")  # photo_style = 0x00 (Standard)

            lv_calls: list[dict] = []
            orig_lv_apply = h[VA_LV_LUT_APPLY]

            def trace_lv_apply(gg: vq.GDB) -> None:
                orig_lv_apply(gg)
                lv_calls.append({
                    "slot": gg.rreg(0),
                    "lcd": gg.rreg(1),
                    "hdmi": gg.rreg(2),
                    "force_dirty": gg.rmem(0x08A9D471, 2),
                    "lcd_dirty": gg.rmem(0x08AA0CB6, 1)[0],
                    "hdmi_dirty": gg.rmem(0x08AA0CB9, 1)[0],
                    "va_type": struct.unpack("<II", gg.rmem(0x08BDC310, 8)),
                    "slot1_ptr": struct.unpack("<I", gg.rmem(0x08A9D47C + 4, 4))[0],
                })
                # Emulate avio_plane_log_change clearing force_dirty & updating va_type on real HW
                gg.wmem(0x08A9D471, b"\x00\x00")
                gg.wmem(0x08AA0CB6, b"\x00")
                gg.wmem(0x08AA0CB9, b"\x00")
                gg.wmem(0x08BDC310, struct.pack("<II", 1 if gg.rreg(1) else 0, 1 if gg.rreg(2) else 0))

            h[VA_LV_LUT_APPLY] = trace_lv_apply

            # 7A. Enable 实时预览 (row 3) in DevKit UI
            key(b0=0)
            for _ in range(3): key(b0=K_DOWN)  # row 0 -> row 3 (实时预览)
            key(b0=K_SET)                      # s_lv_sync = 1
            assert len(lv_calls) == 1, f"Expected 1 lv_lut_apply on enable, got {lv_calls}"
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (1, 1, 1)
            assert lv_calls[-1]["force_dirty"] == b"\x01\x01"
            assert lv_calls[-1]["slot1_ptr"] != STOCK_SLOT1_PTR
            beef_ptr = lv_calls[-1]["slot1_ptr"]

            # 7B. Simulate ISO / Shutter / Aperture / WB change (0x0645A9B2 resets 0x08CC576A/B/C=0 -> 0x066AE6EC!)
            g.wmem(0x08CC576A, b"\x00\x00\x00")
            g.wmem(0x08CC1864, b"\x00")  # Standard (non-V-Log!)
            vq.run_thumb(g, VA_LV_UPDATE_ALL, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(lv_calls) == 2, f"0x066AE6EC after ISO clobber did not call lv_lut_apply! calls={lv_calls}"
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (1, 1, 1), (
                f"ISO clobber broke LV preview! got {lv_calls[-1]}"
            )
            assert lv_calls[-1]["force_dirty"] == b"\x01\x01", "First boot sync should force-refresh hardware!"
            assert g.rmem(0x08CC576A, 3) == b"\x00\x00\x00", "Should NOT pollute stock 0x08CC576A/B/C!"

            # Second ISO change should stay (1, 1, 1) WITHOUT redundant force_dirty (zero flicker!)
            vq.run_thumb(g, VA_LV_UPDATE_ALL, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(lv_calls) == 3
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (1, 1, 1)
            assert lv_calls[-1]["force_dirty"] == b"\x00\x00", "Steady-state ISO change should not thrash force_dirty!"

            # 7C. HLG photo style (0x0C) with s_all_styles==1 MUST bypass HLG VA (0x066AE702) and apply LUT!
            g.wmem(0x08CC1864, b"\x0C")  # HLG
            vq.run_thumb(g, VA_LV_UPDATE_ALL, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(lv_calls) == 4, f"HLG photo style bypassed LV LUT! calls={lv_calls}"
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (1, 1, 1)
            g.wmem(0x08CC1864, b"\x00")

            # 7D. Suppression deferral (0x08AA45B5 == 1 during LUT switch -> clears -> 0x066AE6EC force-pushes!)
            g.wmem(0x08AA45B5, b"\x01")
            for _ in range(2): key(b0=0x04)  # UP x2 -> row 1 (当前LUT)
            key(b1=0x02)                     # mode 1 -> 2 while suppressed!
            assert len(lv_calls) == 4, "Should defer lv_lut_apply while 0x08AA45B5 != 0!"
            assert g.rmem(0x08A9D471, 2) == b"\x00\x00", "Must NOT leave force_dirty stuck at 1 while suppressed!"
            g.wmem(0x08AA45B5, b"\x00")
            vq.run_thumb(g, VA_LV_UPDATE_ALL, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(lv_calls) == 5
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (1, 1, 1)
            assert lv_calls[-1]["force_dirty"] == b"\x01\x01", "Deferred dirty LUT must force-push once suppression clears!"

            # 7E. Playback / Auto Review HOLD (0x08AA0CA7 == 2):
            #   - MUST restore stock slot1_ptr (never leak s_beef_act into Playback)
            #   - MUST suppress V-Log View Assist (1, 1, 1) -> (0, 0, 0) while lut17 is baking JPEGs,
            #     preventing V-Log Playback/Auto-Review double-LUT & zoom AVIO 3D-LUT thrashing!
            g.wmem(0x08AA0CA7, b"\x02")
            g.bp(VA_LV_APPLY_CALL + 4)
            vq.run_thumb(g, VA_LV_APPLY_CALL, 0x0A002FF0, {VA_LV_APPLY_CALL + 4}, h, r0=1, r1=1, r2=1)
            g.unbp(VA_LV_APPLY_CALL + 4)
            assert len(lv_calls) == 6
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (0, 0, 0), (
                f"Playback V-Log View Assist was not suppressed (would double-LUT & thrash zoom)! got {lv_calls[-1]}"
            )
            assert lv_calls[-1]["slot1_ptr"] == STOCK_SLOT1_PTR, (
                f"Playback did not restore stock slot1_ptr! got 0x{lv_calls[-1]['slot1_ptr']:08X}"
            )
            # Return to Live View (disp_mode = 1) -> 0x066AE6EC immediately restores (1, 1, 1) + force_dirty!
            g.wmem(0x08AA0CA7, b"\x01")
            vq.run_thumb(g, VA_LV_UPDATE_ALL, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(lv_calls) == 7
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (1, 1, 1)
            assert lv_calls[-1]["force_dirty"] == b"\x01\x01", "Return from Playback should force-refresh LV LUT!"
            assert lv_calls[-1]["slot1_ptr"] == beef_ptr

            # 7F. Suppressed disable (0x08AA45B5 == 1) -> recovery when suppression clears (s_lv_pending_disable)
            #     On Standard style (0x00), real 0x066AE6EC branches to 0x066AE79A -> 0x066AE540(0, 0) + 0x066AE4FE(0, 0)
            #     (bypassing 0x066AE7DC!), so lut17_lv_hlg_gate MUST have set force_dirty=(1,1) before 0x066AE540 runs!
            VA_LV_LCD_SET = 0x066AE540
            lcd_off_calls: list[dict] = []
            def trace_lcd_set(gg: vq.GDB) -> None:
                lcd_off_calls.append({
                    "r0": gg.rreg(0),
                    "r1": gg.rreg(1),
                    "force_dirty": gg.rmem(0x08A9D471, 2),
                    "slot1_ptr": struct.unpack("<I", gg.rmem(0x08A9D47C + 4, 4))[0],
                })
                gg.wmem(0x08A9D471, b"\x00\x00")
                gg.wmem(0x08BDC310, struct.pack("<I", 1 if gg.rreg(1) else 0))
                gg.wreg(15, gg.rreg(14) & ~1)
            h[VA_LV_LCD_SET] = trace_lcd_set
            g.bp(VA_LV_LCD_SET)

            g.wmem(0x08AA45B5, b"\x01")
            for _ in range(2): key(b0=K_DOWN)  # row 1 -> row 3 (实时预览)
            key(b0=K_SET)                      # s_lv_sync = 0 while suppressed!
            assert len(lv_calls) == 7 and len(lcd_off_calls) == 0, "Suppressed disable must defer HW call!"
            assert struct.unpack("<I", g.rmem(0x08A9D47C + 4, 4))[0] == STOCK_SLOT1_PTR
            g.wmem(0x08AA45B5, b"\x00")
            vq.run_thumb(g, VA_LV_UPDATE_ALL, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(lcd_off_calls) == 1, f"Deferred disable on Standard style did not reach 0x066AE540! calls={lcd_off_calls}"
            assert (lcd_off_calls[-1]["r0"], lcd_off_calls[-1]["r1"]) == (0, 0)
            assert lcd_off_calls[-1]["force_dirty"] == b"\x01\x01", "Deferred disable recovery MUST set force_dirty!"
            assert lcd_off_calls[-1]["slot1_ptr"] == STOCK_SLOT1_PTR
            g.unbp(VA_LV_LCD_SET)
            h.pop(VA_LV_LCD_SET, None)

            # 7G. Direct non-suppressed enable -> clean disable: keeps va_type intact before call, sets force_dirty!
            key(b0=K_SET)                      # s_lv_sync = 1
            assert len(lv_calls) == 8 and (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (1, 1, 1)
            key(b0=K_SET)                      # s_lv_sync = 0
            assert len(lv_calls) == 9
            assert (lv_calls[-1]["slot"], lv_calls[-1]["lcd"], lv_calls[-1]["hdmi"]) == (0, 0, 0)
            assert lv_calls[-1]["force_dirty"] == b"\x01\x01", "Disable MUST set force_dirty so HW actually turns off!"
            assert lv_calls[-1]["va_type"] == (1, 1), "Disable must NOT pre-zero va_type before lv_lut_apply(0,0,0)!"
            assert lv_calls[-1]["slot1_ptr"] == STOCK_SLOT1_PTR, (
                f"Disable failed to restore stock slot1_ptr! got 0x{lv_calls[-1]['slot1_ptr']:08X}"
            )
            print(
                f"[PASS] QEMU Test 7 (Real 0x066AE6EC LV ISP Sync: ISO-clobber survival + HLG bypass + "
                f"0x08AA45B5 defer/disable recovery + Playback V-Log double-LUT suppression, beef=0x{beef_ptr:08X}): 100% PASS!"
            )
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 8: JPEG-only rate-control estimate passes (DC-S5 V2.9 hardware fidelity) ---
        # Verified 03_program.bin @ 0x0654B73C..0x0654B770 & 0x06800C0C:
        #   - 1025 <= h <= 2001 -> k=2; h > 2001 -> k=3; est_h = ((h // k) + 7) & ~7 (MCU-8 up)
        #   - Alternate path 0x06541D46 uses est_h = (h // k) & ~7 (MCU-8 down -> Pass 2 tail rows)
        #   - param+0x58 == 1 & param+0x74 == 0xFFFFFFFF tag estimate passes
        #   - CH 0 & CH 1 interleave in burst shooting; DRAM pool reuses (Y_ADDR, C_ADDR) across shots
        def boot_mode(mode_steps: int):
            for kv in ("A:\\S5_UD_A.BIN", "A:\\S5_UD_B.BIN"):
                sd.pop(kv, None)                           # default settings (Bayer ON)
            qb, g, h, c, _, key = boot_lut17()
            key(b0=0)
            key(b0=K_DOWN)                                 # row 1 (LUT槽位)
            for _ in range(mode_steps): key(b1=0x02)       # 1 -> 2 (17^3 TealOrange) or 1 -> 7 (33^3)
            return qb, g, h, key

        def rows_mod(buf: bytes, fw: int, fh: int, ph: int, step: int) -> bytes:
            return b"".join(buf[r * fw:(r + 1) * fw] for r in range(ph, fh, step))

        # 8A: k=3 with non-divisible height FH=1540 -> firmware MCU-8 up est_h=((1540//3)+7)&~7=520
        #     (ceil=514 != 520!), 17^3 & 33^3 + Bayer + synthetic replays + fresh Shot 2 DRAM pool reuse!
        FW3, FH3, step3 = 1024, 1540, 3
        est_h3_up = ((FH3 // step3) + 7) & ~7  # 520 (real 0x0654B760 formula!)
        ref17_y, ref17_c = b"", b""
        for grid, mode_steps in ((17, 1), (33, 6)):
            qb, g, h, _ = boot_mode(mode_steps)
            try:
                pre_y, pre_c = dump_frame(qb, FW3, FH3)
                ref_y, ref_c = run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B)
            finally:
                qb.__exit__(None, None, None)
            assert ref_y != pre_y, f"{grid}^3 reference shot was not baked"
            if grid == 17:
                ref17_y, ref17_c = ref_y, ref_c

            qb, g, h, _ = boot_mode(mode_steps)
            try:
                assert dump_frame(qb, FW3, FH3) == (pre_y, pre_c), "preloaded frame differs between boots"
                # (1) Hardware estimate pass (MCU-8 up est_h=520, is_est=True)
                run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * step3, is_est=True, read_back=False)
                e_y, e_c = dump_frame(qb, FW3, FH3)
                assert rows_mod(e_y, FW3, FH3, 0, step3) == rows_mod(ref_y, FW3, FH3, 0, step3), \
                    f"{grid}^3 k=3 estimate pass did not bake rows 0 mod 3 like a full pass"
                assert rows_mod(e_c, FW3, FH3, 0, step3) == rows_mod(ref_c, FW3, FH3, 0, step3)
                for ph in (1, 2):
                    assert rows_mod(e_y, FW3, FH3, ph, step3) == rows_mod(pre_y, FW3, FH3, ph, step3), \
                        f"{grid}^3 k=3 estimate pass touched rows {ph} mod 3"
                # (2) Full pass -> bit-identical to single full pass on ALL 1540 rows
                run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, read_back=False)
                f_y, f_c = dump_frame(qb, FW3, FH3)
                bad = sum(1 for r in range(FH3) if f_y[r * FW3:(r + 1) * FW3] != ref_y[r * FW3:(r + 1) * FW3]
                          or f_c[r * FW3:(r + 1) * FW3] != ref_c[r * FW3:(r + 1) * FW3])
                assert bad == 0, f"{grid}^3 k=3 MCU-8 up est+full != single pass on {bad}/{FH3} rows"
                # (3) Synthetic replayed estimate/full retry on untouched baked buffer must skip (st=5)
                run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * step3, is_est=False, read_back=False)
                run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, is_est=False, read_back=False)
                assert dump_frame(qb, FW3, FH3) == (f_y, f_c), f"{grid}^3 replayed pass re-baked the frame"
                # (4) Shot 2 reusing EXACT SAME (Y_ADDR, C_ADDR) with NO intervening EXIF thumb!
                #     Write fresh unbaked pixels at row 0 & row 1 -> must NOT skip as st=5!
                g.wmem(Y_ADDR, pre_y[:FW3 * 6])
                g.wmem(C_ADDR, pre_c[:FW3 * 6])
                run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * step3, is_est=True, read_back=False)
                run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, is_est=False, read_back=False)
                s2_y, s2_c = dump_frame(qb, FW3, 6)
                assert s2_y == ref_y[:FW3 * 6] and s2_c == ref_c[:FW3 * 6], \
                    f"{grid}^3 Shot 2 reusing DRAM pool without EXIF thumb was falsely skipped or double-baked!"
            finally:
                qb.__exit__(None, None, None)

        # 8B: Even step k=2 (S-size / 65:24 M: 1025<=h<=2001) testing BOTH MCU-8 UP (est_h=520)
        #     and 0x06541D46 MCU-8 DOWN (est_h=512 -> exercises Pass 2 phase-0 tail rows 1024..1028!)
        #     with 2x2 Bayer ON (proves Pass 1 even-k Bayer parity fix!)
        FW2, FH2, step2 = 1024, 1030, 2
        qb, g, h, _ = boot_mode(1)  # 17^3 TealOrange + Bayer ON
        try:
            ref2_y, ref2_c = run_shot(qb, g, h, w=FW2, hgt=FH2, site=VA_CDU_B)
        finally:
            qb.__exit__(None, None, None)
        for label, est_h2 in (("MCU-8 UP", ((FH2 // step2) + 7) & ~7), ("MCU-8 DOWN", (FH2 // step2) & ~7)):
            qb, g, h, _ = boot_mode(1)
            try:
                run_shot(qb, g, h, w=FW2, hgt=est_h2, site=VA_CDU_B, stride=FW2 * step2, is_est=True, read_back=False)
                run_shot(qb, g, h, w=FW2, hgt=FH2, site=VA_CDU_B, is_est=False, read_back=False)
                f2_y, f2_c = dump_frame(qb, FW2, FH2)
                bad2 = sum(1 for r in range(FH2) if f2_y[r * FW2:(r + 1) * FW2] != ref2_y[r * FW2:(r + 1) * FW2]
                           or f2_c[r * FW2:(r + 1) * FW2] != ref2_c[r * FW2:(r + 1) * FW2])
                assert bad2 == 0, f"k=2 {label} (est_h={est_h2}) != single pass on {bad2}/{FH2} rows!"
            finally:
                qb.__exit__(None, None, None)

        # 8C: 24MP-wide stride (w=6000, nat_stride=6016, k=3 -> est_stride=18048 > 16384!)
        #     on tightly-packed zero-padding Y+C (c_addr == y_addr + FH6 * 6016), plus
        #     dual-channel burst interleaving (CH 0 + CH 1 + CH 0 160x120 EXIF thumb) & NV12 st=7!
        W6, S6, FH6 = 6000, 6016, 1540
        EST_H6 = ((FH6 // 3) + 7) & ~7  # 520 (rounds 6 rows past 514 -> tests tight-pack clamp!)
        Y6_ADDR = 0x11000000
        C6_ADDR = Y6_ADDR + FH6 * S6    # zero padding between Y and C!
        probe_rows = (0, 1, 2, 3, 4, 5, 1537, 1538, 1539)
        pat_y = {r: bytes(((r * 37 + x * 13) & 0xFF) for x in range(W6)) for r in probe_rows}
        pat_c = {r: bytes(((r * 19 + x * 7 + 64) & 0xFF) for x in range(W6)) for r in probe_rows}

        qb, g, h, _ = boot_mode(1)
        try:
            for r in probe_rows:
                g.wmem(Y6_ADDR + r * S6, pat_y[r])
                g.wmem(C6_ADDR + r * S6, pat_c[r])
            run_shot(qb, g, h, w=W6, hgt=FH6, site=VA_CDU_B, stride=S6, y_addr=Y6_ADDR, c_addr=C6_ADDR, read_back=False)
            ref6_y = {r: g.rmem(Y6_ADDR + r * S6, W6) for r in probe_rows}
            ref6_c = {r: g.rmem(C6_ADDR + r * S6, W6) for r in probe_rows}
            assert ref6_y[0] != pat_y[0] and ref6_y[1539] != pat_y[1539], "6000px reference pass did not bake!"

            # Restore pristine tightly-packed 6000px buffer and run 18048-stride estimate + full pass
            run_shot(qb, g, h, w=160, hgt=120, site=VA_CDU_B, ch=0, read_back=False)
            for r in probe_rows:
                g.wmem(Y6_ADDR + r * S6, pat_y[r])
                g.wmem(C6_ADDR + r * S6, pat_c[r])
            run_shot(qb, g, h, w=W6, hgt=EST_H6, site=VA_CDU_B, stride=S6 * 3, ch=0, is_est=True,
                     y_addr=Y6_ADDR, c_addr=C6_ADDR, read_back=False)
            assert g.rmem(Y6_ADDR + 0 * S6, W6) == ref6_y[0], "6000px est_stride=18048 Pass 1 was rejected!"
            assert g.rmem(Y6_ADDR + 1539 * S6, W6) == ref6_y[1539], "6000px tight-pack Pass 1 missed row 1539!"
            assert g.rmem(Y6_ADDR + 1 * S6, W6) == pat_y[1], "6000px Pass 1 touched row 1!"
            assert g.rmem(C6_ADDR + 0 * S6, W6) == ref6_c[0], "6000px tight-pack Pass 1 corrupted C row 0!"
            run_shot(qb, g, h, w=W6, hgt=FH6, site=VA_CDU_B, stride=S6, ch=0, is_est=False,
                     y_addr=Y6_ADDR, c_addr=C6_ADDR, read_back=False)
            for r in probe_rows:
                assert g.rmem(Y6_ADDR + r * S6, W6) == ref6_y[r] and g.rmem(C6_ADDR + r * S6, W6) == ref6_c[r], \
                    f"6000px est(18048)+full mismatch on row {r}!"

            # Dual-channel burst interleaving: CH 0 Buffer A + CH 1 Buffer B + CH 0 160x120 EXIF thumb!
            YB_ADDR, CB_ADDR = 0x10400000, 0x10600000
            g.wmem(Y_ADDR, pre_y[:FW3 * 6]); g.wmem(C_ADDR, pre_c[:FW3 * 6])
            g.wmem(YB_ADDR, pre_y[:FW3 * 6]); g.wmem(CB_ADDR, pre_c[:FW3 * 6])
            # Prime ref for Buffer B (identical layout to Buffer A)
            run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * step3, ch=0, is_est=True,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * step3, ch=1, is_est=True,
                     y_addr=YB_ADDR, c_addr=CB_ADDR, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, ch=0, is_est=False,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False)
            # CH 0 encodes 160x120 EXIF thumb while CH 1 is STILL between Pass 1 and Pass 2!
            run_shot(qb, g, h, w=160, hgt=120, site=VA_CDU_B, ch=0, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, ch=1, is_est=False,
                     y_addr=YB_ADDR, c_addr=CB_ADDR, read_back=False)
            # Both CH 0 and CH 1 buffers must match single-pass 17^3 reference bit-for-bit on rows 0..5!
            assert g.rmem(Y_ADDR, FW3 * 6) == ref17_y[:FW3 * 6] and g.rmem(C_ADDR, FW3 * 6) == ref17_c[:FW3 * 6], \
                "Dual-channel CH 0 burst frame corrupted!"
            assert g.rmem(YB_ADDR, FW3 * 6) == ref17_y[:FW3 * 6] and g.rmem(CB_ADDR, FW3 * 6) == ref17_c[:FW3 * 6], \
                "Dual-channel CH 1 burst frame double-baked after CH 0 EXIF thumb!"

            # NV12 (fmt_48=0) decimated estimate (st=7: untouched!) -> NV12 full pass (baked once)
            g.wmem(Y_ADDR, orig_y[:W * 16]); g.wmem(C_ADDR, orig_c[:W * 8])
            nv12_pre_y = g.rmem(Y_ADDR, W * 16)
            run_shot(qb, g, h, w=W, hgt=512, site=VA_CDU_B, fmt_48=0, stride=W * 2, ch=0, is_est=True, read_back=False)
            assert g.rmem(Y_ADDR, W * 16) == nv12_pre_y, "NV12 decimated estimate (st=7) modified pixels!"
            run_shot(qb, g, h, w=W, hgt=H, site=VA_CDU_B, fmt_48=0, ch=0, is_est=False, read_back=False)
            assert g.rmem(Y_ADDR, W * 16) != nv12_pre_y, "NV12 full pass after st=7 did not bake!"
        finally:
            qb.__exit__(None, None, None)

        print(
            "[PASS] QEMU Test 8 (DC-S5 V2.9 rate-control estimate: k=3 MCU-8 up + 17^3/33^3 + DRAM pool reuse, "
            "k=2 MCU-8 up/down Bayer parity, 6000px stride=18048 tight-pack, CH0/CH1 burst interleave, NV12 st=7): 100% PASS!"
        )

        # --- Scenario 9: Post-Capture Preview Race & Remaining Double-LUT Hardening ---
        # Tests ALL 4 remaining double-LUT fixes verified in 03_program.bin:
        #   9A. DAG serialization post-hooks (0x065406CA & 0x065406A4): serializes Resizer (kind=1)
        #       ahead of CDU Estimate/Final (kind=4/5) on shared Main YUV (including Bank 1 alias)
        #       while remaining strictly cycle-free when a Resizer already depends on CDU!
        #   9B. 8-slot LRU s_prev same-channel eviction resistance: CH 0 Main Pass 1 -> CH 0 160x120
        #       EXIF thumb -> CH 0 1920x1280 MPF preview -> CH 0 Shot 2 Pass 1 -> Shot 1/2 Pass 2!
        #   9C. Size-limited non-estimate final retry (param+0x58==1, param+0x74==0x200000): skipped!
        #   9D. Sequential different-step decimated estimates (k=3 then k=2) -> full pass: bit-exact!
        qb, g, h, key = boot_mode(1)  # 17^3 TealOrange + Bayer ON (cursor at Row 1: LUT槽位)
        try:
            # 9A. Core Photo Service DAG serialization @ VA_DAG_BUILD_NORMAL & VA_DAG_BUILD_ALT
            #     Verifies topological reorder + ctx->cfg[0x1F0..0x208] remap + faithful 0x063FD3B8
            #     single-pass forward-scan completion + refcount==0 zero-overhead stock bypass!
            DAG_CTX = 0x0E010000
            DAG_STAGES = 0x0E010100
            DAG_DESCS = 0x0E012000
            DAG_CNT_PTR = 0x0E013000
            DAG_CFG = 0x0E013400

            DESC_MAIN = DAG_DESCS + 0x000
            DESC_EST  = DAG_DESCS + 0x100
            DESC_MPF  = DAG_DESCS + 0x200

            def build_mock_dag(gg: vq.GDB) -> None:
                # Populate 3 YUV src_desc structs (+0x00 valid=1, +0x08 y_addr, +0x0C c_addr)
                gg.wmem(DESC_MAIN, struct.pack("<IIII", 1, 0, 0x10000000, 0x10200000))
                gg.wmem(DESC_EST,  struct.pack("<IIII", 1, 0, 0x90000000, 0x90200000))  # Bank 1 alias!
                gg.wmem(DESC_MPF,  struct.pack("<IIII", 1, 0, 0x12000000, 0x12100000))

                # Populate ctx->cfg stage index slots (0x1F0..0x208 matching 0x0653F322)
                cfg_buf = bytearray(0x220)
                struct.pack_into("<I", cfg_buf, 0x1F0, 1)     # Auto Review Resizer
                struct.pack_into("<I", cfg_buf, 0x1F4, 3)     # MPF Preview Resizer (will remap 3 -> 2!)
                struct.pack_into("<I", cfg_buf, 0x1F8, 0xFF)  # Unused sentinel
                struct.pack_into("<I", cfg_buf, 0x1FC, 0)     # Unused zero
                struct.pack_into("<I", cfg_buf, 0x200, 5)     # Downstream Resizer
                struct.pack_into("<I", cfg_buf, 0x204, 4)     # CDU Final
                struct.pack_into("<I", cfg_buf, 0x208, 3)     # Last Resizer (will remap 3 -> 2!)
                gg.wmem(DAG_CFG, bytes(cfg_buf))

                ctx_buf = bytearray(0x40)
                struct.pack_into("<I", ctx_buf, 0x14, DAG_STAGES)
                struct.pack_into("<I", ctx_buf, 0x24, DAG_CFG)
                gg.wmem(DAG_CTX, bytes(ctx_buf))

                stages = bytearray(6 * 0xE0)
                def set_stage(idx: int, dep: int, kind: int, src_desc: int) -> None:
                    base = idx * 0xE0
                    struct.pack_into("<I", stages, base + 0x00, 1)
                    struct.pack_into("<I", stages, base + 0x0C, dep)
                    struct.pack_into("<I", stages, base + 0x10, kind)
                    struct.pack_into("<I", stages, base + 0x20, 0xA0 + idx)  # Integrity marker
                    struct.pack_into("<I", stages, base + 0xCC, src_desc)

                set_stage(0, 0,        0x0B, 0)          # ISP capture
                set_stage(1, 1 << 0,   1,    DESC_MAIN)  # Auto Review Resizer (pristine Main YUV)
                set_stage(2, 1 << 0,   4,    DESC_EST)   # CDU Main Estimate (initially BEFORE Stage 3!)
                set_stage(3, 1 << 0,   1,    DESC_MAIN)  # MPF Preview Resizer (0x0653F5BC race!)
                set_stage(4, 1 << 2,   5,    DESC_MAIN)  # CDU Main Final (depends on Stage 2)
                set_stage(5, 1 << 4,   1,    DESC_MAIN)  # Downstream Resizer depending on Stage 4 (cycle test!)
                gg.wmem(DAG_STAGES, bytes(stages))
                gg.wmem(DAG_CNT_PTR, struct.pack("<I", 6))
                gg.wreg(15, gg.rreg(14) & ~1)

            def sim_fw_063fd3b8(deps_list: list[int]) -> tuple[list[int], list[int]]:
                """Faithful replica of 03_program.bin @ 0x063FD3B8..0x063FD4BE single-pass forward scan."""
                n = len(deps_list)
                st = [1] * n
                fin = [-1] * n
                step = 0
                for _ in range(n + 1):
                    done_mask = 0  # Cleared at top of every scan pass!
                    launched = False
                    for i in range(n):
                        if st[i] == 1 and (deps_list[i] & ~done_mask) == 0:
                            st[i] = 2
                            launched = True
                        if st[i] == 4:
                            done_mask |= (1 << i)
                    if not launched:
                        break
                    for i in range(n):
                        if st[i] == 2:
                            st[i] = 4
                            fin[i] = step
                    step += 1
                return st, fin

            h[VA_DAG_FN_NORMAL] = build_mock_dag
            h[VA_DAG_FN_ALT] = build_mock_dag
            g.bp(VA_DAG_FN_NORMAL)
            g.bp(VA_DAG_FN_ALT)

            for dag_label, dag_call in (("normal 0x065406CA", VA_DAG_BUILD_NORMAL), ("alt 0x065406A4", VA_DAG_BUILD_ALT)):
                g.bp(dag_call + 4)
                vq.run_thumb(g, dag_call, 0x0A002FF0, {dag_call + 4}, h, r0=DAG_CTX, r1=DAG_CNT_PTR)
                g.unbp(dag_call + 4)
                deps = [struct.unpack("<I", g.rmem(DAG_STAGES + i * 0xE0 + 0x0C, 4))[0] for i in range(6)]
                kinds = [struct.unpack("<I", g.rmem(DAG_STAGES + i * 0xE0 + 0x10, 4))[0] for i in range(6)]
                marks = [struct.unpack("<I", g.rmem(DAG_STAGES + i * 0xE0 + 0x20, 4))[0] for i in range(6)]
                # Expected topological order: orig [0, 1, 3, 2, 4, 5] (orig-3 moved ahead of CDU Est orig-2!)
                assert marks == [0xA0, 0xA1, 0xA3, 0xA2, 0xA4, 0xA5], (
                    f"{dag_label}: Unexpected topological stage order marks={[hex(m) for m in marks]}"
                )
                assert kinds == [0x0B, 1, 1, 4, 5, 1], f"{dag_label}: kind array mismatch: {kinds}"
                assert deps[3] == ((1 << 0) | (1 << 1) | (1 << 2)), (
                    f"{dag_label}: Reordered CDU Est (idx 3) dep_mask wrong: 0x{deps[3]:x} (expected 0x07)"
                )
                assert deps[4] == ((1 << 1) | (1 << 2) | (1 << 3)), (
                    f"{dag_label}: Reordered CDU Final (idx 4) dep_mask wrong: 0x{deps[4]:x} (expected 0x0e)"
                )
                assert deps[2] == (1 << 0) and deps[5] == (1 << 4), (
                    f"{dag_label}: Resizer dep_mask mutated unexpectedly: {deps}"
                )
                for i in range(6):
                    allowed = 0 if i == 0 else ((1 << i) - 1)
                    assert (deps[i] & ~allowed) == 0, f"{dag_label}: Forward dep bit in stage {i}: 0x{deps[i]:x}"
                fw_st, fw_fin = sim_fw_063fd3b8(deps)
                assert fw_st == [4] * 6, f"{dag_label}: 0x063FD3B8 simulator deadlocked! state={fw_st}, deps={deps}"
                assert fw_fin[1] < fw_fin[3] and fw_fin[2] < fw_fin[3] and fw_fin[3] < fw_fin[4] < fw_fin[5]
                cfg_vals = struct.unpack("<7I", g.rmem(DAG_CFG + 0x1F0, 28))
                assert cfg_vals == (1, 2, 0xFF, 0, 5, 4, 2), (
                    f"{dag_label}: ctx->cfg index remap wrong: {cfg_vals}"
                )

            # Verify zero-overhead refcount == 0 bypass when lut17 is disabled (stock parallel DAG untouched)
            key(b0=0x04)  # UP -> Row 0 (启用直出LUT)
            key(b0=K_SET) # OFF -> Core dag_serialize_refcount drops to 0
            g.bp(VA_DAG_BUILD_NORMAL + 4)
            vq.run_thumb(g, VA_DAG_BUILD_NORMAL, 0x0A002FF0, {VA_DAG_BUILD_NORMAL + 4}, h, r0=DAG_CTX, r1=DAG_CNT_PTR)
            g.unbp(VA_DAG_BUILD_NORMAL + 4)
            bypass_marks = [struct.unpack("<I", g.rmem(DAG_STAGES + i * 0xE0 + 0x20, 4))[0] for i in range(6)]
            bypass_deps = [struct.unpack("<I", g.rmem(DAG_STAGES + i * 0xE0 + 0x0C, 4))[0] for i in range(6)]
            bypass_cfg = struct.unpack("<7I", g.rmem(DAG_CFG + 0x1F0, 28))
            assert bypass_marks == [0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5], f"Bypass touched order: {bypass_marks}"
            assert bypass_deps[2] == (1 << 0) and bypass_deps[4] == (1 << 2), f"Bypass touched deps: {bypass_deps}"
            assert bypass_cfg == (1, 3, 0xFF, 0, 5, 4, 3), f"Bypass touched cfg: {bypass_cfg}"
            key(b0=K_SET) # Re-enable ON for 9B-9D!

            # 9B. 8-slot LRU s_prev SAME-channel (CH 0) eviction resistance:
            #     Shot 1 Pass 1 -> 160x120 EXIF thumb -> 1920x1280 MPF -> Shot 2 Pass 1 -> Shot 1 & 2 Pass 2!
            YM_ADDR, CM_ADDR = 0x10800000, 0x10B00000  # 1920x1280 MPF buffer
            YB_ADDR, CB_ADDR = 0x10400000, 0x10600000  # Shot 2 Main buffer
            g.wmem(Y_ADDR, pre_y[:FW3 * 6]); g.wmem(C_ADDR, pre_c[:FW3 * 6])
            g.wmem(YB_ADDR, pre_y[:FW3 * 6]); g.wmem(CB_ADDR, pre_c[:FW3 * 6])
            run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * step3, ch=0, is_est=True,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False)
            # Same-channel EXIF thumb + MPF preview + Shot 2 estimate between Shot 1 Pass 1 and Pass 2!
            run_shot(qb, g, h, w=160, hgt=120, site=VA_CDU_B, ch=0, read_back=False)
            run_shot(qb, g, h, w=1920, hgt=1280, site=VA_CDU_B, ch=0,
                     y_addr=YM_ADDR, c_addr=CM_ADDR, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * step3, ch=0, is_est=True,
                     y_addr=YB_ADDR, c_addr=CB_ADDR, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, ch=0, is_est=False,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, ch=0, is_est=False,
                     y_addr=YB_ADDR, c_addr=CB_ADDR, read_back=False)
            assert g.rmem(Y_ADDR, FW3 * 6) == ref17_y[:FW3 * 6] and g.rmem(C_ADDR, FW3 * 6) == ref17_c[:FW3 * 6], \
                "8-slot LRU CH 0 Shot 1 double-baked after same-channel EXIF thumb + MPF + Shot 2!"
            assert g.rmem(YB_ADDR, FW3 * 6) == ref17_y[:FW3 * 6] and g.rmem(CB_ADDR, FW3 * 6) == ref17_c[:FW3 * 6], \
                "8-slot LRU CH 0 Shot 2 corrupted!"

            # 9C. Size-limited non-estimate final retry (param+0x58 == 1, param+0x74 == 0x200000):
            #     Must NOT be misclassified as hw_is_est==1 and double-baked!
            run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, ch=0, is_est=False,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False,
                     size_limit_flag=1, max_bytes=0x00200000)
            assert g.rmem(Y_ADDR, FW3 * 6) == ref17_y[:FW3 * 6] and g.rmem(C_ADDR, FW3 * 6) == ref17_c[:FW3 * 6], \
                "Size-limited final retry (+0x58=1, +0x74=0x200000) falsely treated as hw_is_est and double-baked!"

            # 9D. Sequential different-step decimated estimates (k=3 then k=2 on SAME buffer) -> full pass:
            #     k=2 pass must skip untouched (st=7) so full pass produces bit-exact single-pass output!
            g.wmem(Y_ADDR, pre_y[:FW3 * 12]); g.wmem(C_ADDR, pre_c[:FW3 * 12])
            est_h2_on3 = ((FH3 // 2) + 7) & ~7
            run_shot(qb, g, h, w=FW3, hgt=est_h3_up, site=VA_CDU_B, stride=FW3 * 3, ch=0, is_est=True,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=est_h2_on3, site=VA_CDU_B, stride=FW3 * 2, ch=0, is_est=True,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False)
            run_shot(qb, g, h, w=FW3, hgt=FH3, site=VA_CDU_B, ch=0, is_est=False,
                     y_addr=Y_ADDR, c_addr=C_ADDR, read_back=False)
            assert g.rmem(Y_ADDR, FW3 * 12) == ref17_y[:FW3 * 12] and g.rmem(C_ADDR, FW3 * 12) == ref17_c[:FW3 * 12], \
                "Different-step decimated estimates (k=3 -> k=2 -> full) double-baked common rows!"

            # --- Scenario 10: Real 07_postboot3.bin (0x078B25D8) EXIF Software (0x0131) Injection ---
            assert g.rmem(VA_PB3_EXIF_SW_CALL, 4) != stock_pb3_exif, (
                "Core did not install pb3_exif_sw_call hook @ 0x078B25EA!"
            )
            EXIF_BASE = 0x0E100000
            EXIF_HDR = EXIF_BASE + 0x0000
            EXIF_CUR = EXIF_BASE + 0x0040
            EXIF_TAG = EXIF_BASE + 0x0080
            EXIF_APP1 = EXIF_BASE + 0x1000
            EXIF_STOCK_STR = EXIF_BASE + 0x0100
            g.wmem(EXIF_STOCK_STR, b"Ver.#.#  \x00")

            def exif_ver_chk_stub(gg: vq.GDB) -> None:
                gg.wreg(0, 0)
                gg.wreg(15, gg.rreg(14) & ~1)

            def exif_ver_patch_stub(gg: vq.GDB) -> None:
                gg.wmem(gg.rreg(1), b"2")
                gg.wmem(gg.rreg(2), b"9")
                gg.wreg(0, 0)
                gg.wreg(15, gg.rreg(14) & ~1)

            def exif_sw_get_stub(gg: vq.GDB) -> None:
                gg.wmem(gg.rreg(1), struct.pack("<I", 10))
                gg.wreg(0, EXIF_STOCK_STR)
                gg.wreg(15, gg.rreg(14) & ~1)

            h[VA_PB3_EXIF_VER_CHK] = exif_ver_chk_stub
            h[VA_PB3_EXIF_VER_PATCH] = exif_ver_patch_stub
            h[VA_PB3_EXIF_SW_GET] = exif_sw_get_stub
            g.bp(VA_PB3_EXIF_VER_CHK)
            g.bp(VA_PB3_EXIF_VER_PATCH)
            g.bp(VA_PB3_EXIF_SW_GET)

            def invoke_pb3_exif_sw() -> tuple[str, int, int]:
                g.wmem(EXIF_APP1, b"\x00" * 0x300)
                g.wmem(EXIF_HDR, struct.pack("<III", 0, EXIF_APP1, 0))  # little-endian II
                g.wmem(EXIF_CUR, struct.pack("<6I", 0, 0, 0, 0, 0, 0x200))
                g.wmem(EXIF_TAG, struct.pack("<HHIII", 0x0131, 2, 0, 0, 0x078B25D9))
                _, rc = vq.run_thumb(
                    g, VA_PB3_EXIF_SW_FN, RET_TRAP, {RET_TRAP}, h,
                    r0=EXIF_HDR, r1=0x20, r2=EXIF_CUR, r3=EXIF_TAG, lr=RET_TRAP,
                )
                assert rc == 0, f"0x078B25D8 returned error {rc}"
                tag_id, typ, cnt, val_off = struct.unpack("<HHII", g.rmem(EXIF_APP1 + 0x20, 12))
                assert tag_id == 0x0131 and typ == 2 and val_off == 0x200, (
                    f"Bad IFD0 0x0131 entry: tag={tag_id:#x} type={typ} cnt={cnt} off={val_off:#x}"
                )
                next_off = struct.unpack("<I", g.rmem(EXIF_CUR + 0x14, 4))[0]
                raw_s = g.rmem(EXIF_APP1 + 0x200, cnt)
                return raw_s.decode("ascii"), cnt, next_off

            # 10A. 002.S5L @ 100% -> "Ver.2.9 | Cinema TealOrange\0"
            g.wmem(Y_ADDR, orig_y[:W * 16])
            g.wmem(C_ADDR, orig_c[:W * 16])
            run_shot(qb, g, h, w=W, hgt=H, site=VA_CDU_B, ch=0, is_est=False, read_back=False)
            sw_100, cnt_100, cur_100 = invoke_pb3_exif_sw()
            assert sw_100 == "Ver.2.9 | Cinema TealOrange\x00", f"Unexpected EXIF 100%: {sw_100!r}"
            assert cur_100 == 0x200 + ((cnt_100 + 1) & ~1), f"Bad EXIF cursor align: {cur_100:#x}"

            # 10B. Strength 50% + TimeStamp ON -> "Ver.2.9 | Cinema TealOrange (50%) | TimeStamp\0"
            key(b0=K_DOWN)
            key(b0=K_DOWN)  # row 2 (LUT强度)
            for _ in range(10):
                key(b1=0x01)  # 100% -> 50%
            for _ in range(2):
                key(b0=K_DOWN)  # row 4 (时间水印)
            key(b1=0x02)  # stamp fmt 0 -> 1
            g.wmem(Y_ADDR, orig_y[:W * 16])
            g.wmem(C_ADDR, orig_c[:W * 16])
            run_shot(qb, g, h, w=W, hgt=H, site=VA_CDU_B, ch=0, is_est=False, read_back=False)
            sw_50_dt, cnt_50_dt, cur_50_dt = invoke_pb3_exif_sw()
            assert sw_50_dt == "Ver.2.9 | Cinema TealOrange (50%) | TimeStamp\x00", f"Unexpected EXIF 50%+TimeStamp: {sw_50_dt!r}"
            assert cur_50_dt == 0x200 + ((cnt_50_dt + 1) & ~1)

            # 10C. LUT OFF + TimeStamp ON -> "Ver.2.9 | TimeStamp\0"
            for _ in range(4):
                key(b0=0x04)  # K_UP -> row 0 (启用直出LUT)
            key(b0=K_SET)     # OFF
            g.wmem(Y_ADDR, orig_y[:W * 16])
            g.wmem(C_ADDR, orig_c[:W * 16])
            run_shot(qb, g, h, w=W, hgt=H, site=VA_CDU_B, ch=0, is_est=False, read_back=False)
            sw_stmp, _, _ = invoke_pb3_exif_sw()
            assert sw_stmp == "Ver.2.9 | TimeStamp\x00", f"Unexpected EXIF TimeStamp-only: {sw_stmp!r}"

            # 10D. LUT OFF + DateStamp OFF -> exact stock "Ver.2.9  \0" (len=10)
            for _ in range(4):
                key(b0=K_DOWN)  # row 4 (时间水印)
            key(b1=0x01)  # stamp fmt 1 -> 0
            sw_stock, cnt_stock, _ = invoke_pb3_exif_sw()
            assert sw_stock == "Ver.2.9  \x00" and cnt_stock == 10, f"Unexpected EXIF stock fallback: {sw_stock!r}"
            print(f"[PASS] QEMU Test 10 (Real pb3 0x078B25D8 EXIF Software 0x0131): 100%='{sw_100[:-1]}', 50%+Date='{sw_50_dt[:-1]}', Stamp='{sw_stmp[:-1]}', Stock='{sw_stock[:-1]}'!")
        finally:
            qb.__exit__(None, None, None)

        print(
            "[PASS] QEMU Test 9 (DAG Serialization 0x065406CA/0x065406A4 + Cycle-Safety + "
            "8-Slot LRU Same-CH Burst + Size-Limit Retry + Multi-Step Decimated Skip): 100% PASS!"
        )

        # --- Scenario 11: Runtime .VLT/.CUB Streaming Parse + 9^3/17^3/33^3 Rebake + Persistent A:\LUT\CACHE\*.S5L ---
        qb, g, h, c, _, key = boot_lut17()
        try:
            EXIF_BASE = 0x0E100000
            EXIF_HDR = EXIF_BASE + 0x0000
            EXIF_CUR = EXIF_BASE + 0x0040
            EXIF_TAG = EXIF_BASE + 0x0080
            EXIF_APP1 = EXIF_BASE + 0x1000
            EXIF_STOCK_STR = EXIF_BASE + 0x0100
            g.wmem(EXIF_STOCK_STR, b"Ver.#.#  \x00")
            h[VA_PB3_EXIF_VER_CHK] = lambda gg: (gg.wreg(0, 0), gg.wreg(15, gg.rreg(14) & ~1))
            h[VA_PB3_EXIF_VER_PATCH] = lambda gg: (
                gg.wmem(gg.rreg(1), b"2"), gg.wmem(gg.rreg(2), b"9"), gg.wreg(0, 0), gg.wreg(15, gg.rreg(14) & ~1)
            )
            h[VA_PB3_EXIF_SW_GET] = lambda gg: (
                gg.wmem(gg.rreg(1), struct.pack("<I", 10)), gg.wreg(0, EXIF_STOCK_STR), gg.wreg(15, gg.rreg(14) & ~1)
            )
            for va_s in (VA_PB3_EXIF_VER_CHK, VA_PB3_EXIF_VER_PATCH, VA_PB3_EXIF_SW_GET):
                g.bp(va_s)

            # 11A. Select 008.VLT (mode 1 -> 8): rebake 9^3 + 17^3 Direct-YCbCr & write A:\LUT\CACHE\008V.S5L
            key(b0=K_DOWN)  # row 1 (LUT槽位)
            for _ in range(7):
                key(b1=0x02)  # mode 1 -> 8 (A:\LUT\008.VLT)
            cache_vlt = sd.get("A:\\LUT\\CACHE\\008V.S5L")
            assert cache_vlt is not None and len(cache_vlt) == bake_s5l.S5L_TOTAL_SIZE, (
                f"008V.S5L cache missing or wrong size: {None if cache_vlt is None else len(cache_vlt)}"
            )
            c_magic, c_ver, c_flags, c_crc = struct.unpack_from("<4I", cache_vlt, 0)
            cach_tag = struct.unpack_from("<5I", cache_vlt, 40)
            assert c_magic == bake_s5l.S5L_MAGIC and c_ver == 1 and (c_flags & 0x03) == 0x03
            assert cach_tag[0] == 0x48434143 and cach_tag[1] == len(vlt_to_bytes) and cach_tag[4] == 17
            import zlib as _zlib
            assert (_zlib.crc32(cache_vlt[64:]) & 0xFFFFFFFF) == c_crc, "008V.S5L cache CRC mismatch!"

            vlt_y, vlt_c = run_shot(qb, g, h, site=VA_CDU_B)
            rv_y, rv_c = eval_ground_truth_rmse(orig_y, orig_c, vlt_y, vlt_c, bake_s5l.preset_teal_orange, 1.0)
            assert rv_y < 1.0 and rv_c < 1.0, f"Runtime 17^3 .VLT rebake RMSE too high: Y={rv_y:.3f}, C={rv_c:.3f}"

            # 11B. Select 009.CUB (mode 8 -> 9): stream-parse 33^3 .CUB, rebake 9^3+33^3 & write A:\LUT\CACHE\009C.S5L
            key(b1=0x02)  # mode 8 -> 9 (A:\LUT\009.CUB)
            cache_cub = sd.get("A:\\LUT\\CACHE\\009C.S5L")
            assert cache_cub is not None and len(cache_cub) == bake_s5l.S5L33_TOTAL_SIZE, (
                f"009C.S5L cache missing or wrong size: {None if cache_cub is None else len(cache_cub)}"
            )
            c_magic2, _, c_flags2, c_crc2 = struct.unpack_from("<4I", cache_cub, 0)
            cach_tag2 = struct.unpack_from("<5I", cache_cub, 40)
            assert c_magic2 == bake_s5l.S5L_MAGIC and (c_flags2 & 0x05) == 0x05
            assert cach_tag2[0] == 0x48434143 and cach_tag2[1] == len(cub_nc_bytes) and cach_tag2[4] == 33
            assert (_zlib.crc32(cache_cub[64:]) & 0xFFFFFFFF) == c_crc2, "009C.S5L cache CRC mismatch!"

            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            cub_y, cub_c = run_shot(qb, g, h, site=VA_CDU_B)
            rc_y, rc_c = eval_ground_truth_rmse(orig_y, orig_c, cub_y, cub_c, bake_s5l.preset_fuji_nc, 1.0)
            assert rc_y < 0.6 and rc_c < 0.6, f"Runtime 33^3 .CUB rebake RMSE too high: Y={rc_y:.3f}, C={rc_c:.3f}"

            # Check EXIF Software string reflects parsed .CUB TITLE ("Kodak 2383")
            g.wmem(EXIF_APP1, b"\x00" * 0x280)
            g.wmem(EXIF_HDR, struct.pack("<III", 0, EXIF_APP1, 0))
            g.wmem(EXIF_CUR, struct.pack("<6I", 0, 0, 0, 0, 0, 0x200))
            g.wmem(EXIF_TAG, struct.pack("<HHIII", 0x0131, 2, 0, 0, 0x078B25D9))
            _, ex_rc = vq.run_thumb(g, VA_PB3_EXIF_SW_FN, RET_TRAP, {RET_TRAP}, h,
                                    r0=EXIF_HDR, r1=0x20, r2=EXIF_CUR, r3=EXIF_TAG, lr=RET_TRAP)
            assert ex_rc == 0
            _, _, ex_cnt, _ = struct.unpack("<HHII", g.rmem(EXIF_APP1 + 0x20, 12))
            ex_str = g.rmem(EXIF_APP1 + 0x200, ex_cnt).decode("ascii")
            assert ex_str == "Ver.2.9 | Kodak 2383\x00", f"Unexpected .CUB EXIF Software: {ex_str!r}"

            # 11C. Switch away (008.VLT) and back (009.CUB) -> CACHE HIT using S5_SEEK_SET/END!
            key(b1=0x01)  # 9 -> 8
            seeks_before = c["fs_seek"]
            key(b1=0x02)  # 8 -> 9 (cache hit!)
            assert c["fs_seek"] > seeks_before, "Cache hit validation did not invoke Panasonic S5_SEEK!"
            assert sd["A:\\LUT\\CACHE\\009C.S5L"] == cache_cub, "Cache hit rewrote 009C.S5L unexpectedly!"
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            cub_hit_y, cub_hit_c = run_shot(qb, g, h, site=VA_CDU_B)
            assert cub_hit_y == cub_y and cub_hit_c == cub_c, "Cache-loaded 009.CUB output differs from rebake!"

            # 11D. Mutate A:\LUT\009.CUB in-place -> automatic cache invalidation + fresh rebake!
            sd["A:\\LUT\\009.CUB"] = cub_to_bytes
            key(b1=0x01)  # 9 -> 8
            key(b1=0x02)  # 8 -> 9 (must detect changed source, rebake, and overwrite 009C.S5L!)
            cache_cub_new = sd["A:\\LUT\\CACHE\\009C.S5L"]
            assert cache_cub_new != cache_cub and len(cache_cub_new) == bake_s5l.S5L33_TOTAL_SIZE
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            cub_new_y, cub_new_c = run_shot(qb, g, h, site=VA_CDU_B)
            rn_y, rn_c = eval_ground_truth_rmse(orig_y, orig_c, cub_new_y, cub_new_c, bake_s5l.preset_teal_orange, 1.0)
            assert rn_y < 0.6 and rn_c < 0.6, f"Invalidated 33^3 .CUB rebake RMSE too high: Y={rn_y:.3f}, C={rn_c:.3f}"

            # 11E. .VLT with LUT_3D_SIZE 33 BEFORE VLT_1D_LUT 0 must stay 33^3 (not overwritten by VLT_ -> 17)!
            def make_vlt33_ordered_bytes(fn, title: str = "VLT33 Ordered", n: int = 33) -> bytes:
                lines = [f'TITLE "{title}"\n', f"LUT_3D_SIZE {n}\n", "VLT_1D_LUT 0\n"]
                for bi in range(n):
                    b = bi / (n - 1)
                    for gi in range(n):
                        g = gi / (n - 1)
                        for ri in range(n):
                            ro, go, bo = fn(ri / (n - 1), g, b)
                            r12 = max(0, min(4095, int(round(ro * 4095.0))))
                            g12 = max(0, min(4095, int(round(go * 4095.0))))
                            b12 = max(0, min(4095, int(round(bo * 4095.0))))
                            lines.append(f"{r12} {g12} {b12}\n")
                return "".join(lines).encode("ascii")

            vlt33_ordered = make_vlt33_ordered_bytes(bake_s5l.preset_fuji_nc)
            vlt33_path = td_path / "008.VLT"
            vlt33_path.write_bytes(vlt33_ordered)
            host_grid, host_triplets, _ = bake_s5l.load_cube_or_vlt(vlt33_path)
            assert host_grid == 33 and len(host_triplets) == 33 ** 3, (
                f"PC baker misread the 33^3 VLT as {host_grid}^3 ({len(host_triplets)} nodes)"
            )

            sd["A:\\LUT\\008.VLT"] = vlt33_ordered
            key(b1=0x01)  # 9 -> 8 (A:\LUT\008.VLT updated 33^3)
            cache_vlt33 = sd.get("A:\\LUT\\CACHE\\008V.S5L")
            assert cache_vlt33 is not None and len(cache_vlt33) == bake_s5l.S5L33_TOTAL_SIZE, (
                f"VLT with LUT_3D_SIZE 33 before VLT_1D_LUT 0 downgraded to 17^3! len={None if cache_vlt33 is None else len(cache_vlt33)}"
            )
            assert struct.unpack_from("<5I", cache_vlt33, 40)[4] == 33

            # 11F. Non-[0,1] DOMAIN_MIN/MAX normalizes INPUT coords + un-dotted integer entries don't flip is_vlt!
            def dom_linear(r: float, g: float, b: float) -> tuple[float, float, float]:
                f = lambda x: max(0.0, min(1.0, (x - 0.1) / 0.8))
                return f(r), f(g), f(b)

            n_dom = 33
            dom_lines = [
                'TITLE "Domain Input"\n',
                f"LUT_3D_SIZE {n_dom}\n",
                "DOMAIN_MIN 0.1 0.1 0.1\n",
                "DOMAIN_MAX 0.9 0.9 0.9\n",
            ]
            for bi in range(n_dom):
                bf = bi / (n_dom - 1)
                for gi in range(n_dom):
                    gf = gi / (n_dom - 1)
                    for ri in range(n_dom):
                        rf = ri / (n_dom - 1)
                        if (ri in (0, n_dom - 1)) and (gi in (0, n_dom - 1)) and (bi in (0, n_dom - 1)):
                            dom_lines.append(f"{int(round(rf))} {int(round(gf))} {int(round(bf))}\n")
                        else:
                            dom_lines.append(f"{rf:.6f} {gf:.6f} {bf:.6f}\n")
            sd["A:\\LUT\\009.CUB"] = "".join(dom_lines).encode("ascii")
            key(b1=0x02)  # 8 -> 9 (A:\LUT\009.CUB with DOMAIN_MIN 0.1 / DOMAIN_MAX 0.9)
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            dom_y, dom_c = run_shot(qb, g, h, site=VA_CDU_B)
            rdom_y, rdom_c = eval_ground_truth_rmse(orig_y, orig_c, dom_y, dom_c, dom_linear, 1.0)
            assert rdom_y < 0.8 and rdom_c < 0.8, (
                f"DOMAIN_MIN/MAX input-domain RMSE too high: Y={rdom_y:.3f}, C={rdom_c:.3f}"
            )

            # 11G. Native Q.Menu Photo Style change immediately updates EXIF via live on_exif callback (no CDU needed!)
            def read_exif_sw_live() -> str:
                g.wmem(EXIF_APP1, b"\x00" * 0x280)
                g.wmem(EXIF_HDR, struct.pack("<III", 0, EXIF_APP1, 0))
                g.wmem(EXIF_CUR, struct.pack("<6I", 0, 0, 0, 0, 0, 0x200))
                g.wmem(EXIF_TAG, struct.pack("<HHIII", 0x0131, 2, 0, 0, 0x078B25D9))
                _, rc_ex = vq.run_thumb(g, VA_PB3_EXIF_SW_FN, RET_TRAP, {RET_TRAP}, h,
                                        r0=EXIF_HDR, r1=0x20, r2=EXIF_CUR, r3=EXIF_TAG, lr=RET_TRAP)
                assert rc_ex == 0
                _, _, cnt_ex, _ = struct.unpack("<HHII", g.rmem(EXIF_APP1 + 0x20, 12))
                return g.rmem(EXIF_APP1 + 0x200, cnt_ex).decode("ascii")

            for _ in range(5):
                key(b0=K_DOWN)  # row 1 -> row 6 (生效格调)
            key(b1=0x01)        # 1 (全部照片格调) -> 0 (仅V-Log/自定)
            g.wmem(0x08CC1864, b"\x0A")  # V-Log (0x0A)
            assert read_exif_sw_live() == "Ver.2.9 | Domain Input\x00"
            g.wmem(0x08CC1864, b"\x00")  # Standard via Q.Menu (no Luminol menu, no CDU pass!)
            assert read_exif_sw_live() == "Ver.2.9  \x00", "Native Q.Menu switch did not clear EXIF via on_exif!"
            g.wmem(0x08CC1864, b"\x0A")  # Back to V-Log
            assert read_exif_sw_live() == "Ver.2.9 | Domain Input\x00"

            print(
                f"[PASS] QEMU Test 11 (Runtime .VLT 17/33^3 RMSE={rv_y:.3f}/{rv_c:.3f} + "
                f".CUB 33^3 RMSE={rc_y:.3f}/{rc_c:.3f} + DOMAIN_MIN/MAX RMSE={rdom_y:.3f}/{rdom_c:.3f} + "
                f"Live Q.Menu on_exif + CACHE Hit & Invalidation): 100% PASS!"
            )
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 12: Guarded Native Directory Discovery (api->dir_list, Arbitrary Filenames, Zero LIST.TXT) ---
        sd_arb = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\PORTRA.VLT": vlt_to_bytes,
            "B:\\LUT\\KODAK23.CUB": cub_nc_bytes,
            "A:\\LUT\\CINEMA.S5L": s5l_bw,
            # Guard hazards that MUST be filtered or safely rejected without polluting catalog:
            "A:\\LUT\\._PORTRA.VLT": vlt_to_bytes,
            "A:\\LUT\\EMPTY.VLT": b"",
            "A:\\LUT\\NOTES.TXT": b"not a lut",
            "A:\\LUT\\CACHE\\OLD.S5L": s5l_id,
            "A:\\LUT\\LONG_EXFAT_NAME.CUBE": cub_to_bytes,
        }
        qb, g, h, c, _, key = boot_lut17(sd_arb)
        try:
            assert c["fs_find"] >= 2 and c["fs_find_close"] == c["fs_find"], (
                f"Expected dir_list find/close balance: {c}"
            )
            # Alphabetical merge across A:/B:: [1] CINEMA.S5L (A:), [2] KODAK23.CUB (B:), [3] PORTRA.VLT (A:)
            bw_y, bw_c = run_shot(qb, g, h, site=VA_CDU_B)
            rbw_y, rbw_c = eval_ground_truth_rmse(orig_y, orig_c, bw_y, bw_c, bake_s5l.preset_bw_trix, 1.0)
            assert rbw_y < 1.2 and rbw_c < 1.2, f"CINEMA.S5L RMSE too high: Y={rbw_y:.3f}, C={rbw_c:.3f}"

            key(b0=K_DOWN)  # row 1 (LUT槽位)
            key(b1=0x02)    # mode 1 -> 2 (B:\LUT\KODAK23.CUB)
            cache_b = sd_arb.get("B:\\LUT\\CACHE\\KODAK23C.S5L")
            assert cache_b is not None and len(cache_b) == bake_s5l.S5L33_TOTAL_SIZE, (
                f"B:\\LUT\\CACHE\\KODAK23C.S5L missing or wrong size: {None if cache_b is None else len(cache_b)}"
            )
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            kod_y, kod_c = run_shot(qb, g, h, site=VA_CDU_B)
            rk_y, rk_c = eval_ground_truth_rmse(orig_y, orig_c, kod_y, kod_c, bake_s5l.preset_fuji_nc, 1.0)
            assert rk_y < 0.6 and rk_c < 0.6, f"B:\\LUT\\KODAK23.CUB RMSE too high: Y={rk_y:.3f}, C={rk_c:.3f}"

            key(b1=0x02)    # mode 2 -> 3 (A:\LUT\PORTRA.VLT)
            cache_a = sd_arb.get("A:\\LUT\\CACHE\\PORTRAV.S5L")
            assert cache_a is not None and len(cache_a) == bake_s5l.S5L_TOTAL_SIZE, (
                f"A:\\LUT\\CACHE\\PORTRAV.S5L missing or wrong size: {None if cache_a is None else len(cache_a)}"
            )
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            por_y, por_c = run_shot(qb, g, h, site=VA_CDU_B)
            rp_y, rp_c = eval_ground_truth_rmse(orig_y, orig_c, por_y, por_c, bake_s5l.preset_teal_orange, 1.0)
            assert rp_y < 1.0 and rp_c < 1.0, f"A:\\LUT\\PORTRA.VLT RMSE too high: Y={rp_y:.3f}, C={rp_c:.3f}"

            # Upper-bound check: S5_UI_INT clamps at int_max == 3, so +1 then -1 x3 MUST land on mode 0 (OFF)!
            key(b1=0x02)    # stays clamped at 3 if s_catalog_cnt == 3 (would become 4 if leaked!)
            for _ in range(3):
                key(b1=0x01)
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            off_y, off_c = run_shot(qb, g, h, site=VA_CDU_B)
            assert off_y == orig_y and off_c == orig_c, "Catalog leaked extra entry beyond expected 3 slots!"
            print(
                f"[PASS] QEMU Test 12 (api->dir_list Arbitrary Filenames A:/B: + Guard Filters + Cache): "
                f"CINEMA RMSE={rbw_y:.3f}, KODAK23 RMSE={rk_y:.3f}/{rk_c:.3f}, PORTRA RMSE={rp_y:.3f}/{rp_c:.3f}!"
            )
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 13: NV12 Vertical-Transition Chroma Averaging (17^3 & 33^3 NEON + Scalar Tail) + 33^3 Mono ---
        import zlib as _z13

        def make_y_to_cb_s5l(grid: int, title: str) -> bytes:
            """Synthetic S5L where every node maps (Y,Cb,Cr) -> (Y_in, Cb_out=Y_in, Cr_out=128)."""
            step = 8 if grid == 33 else 16
            beef = bytearray(bake_s5l.S5L_BEEF9_SIZE)
            struct.pack_into("<HH", beef, 0, 0xBEEF, 1)
            ycbcr = bytearray(grid * grid * grid * 4)
            idx = 0
            for _cr in range(grid):
                for _cb in range(grid):
                    for yi in range(grid):
                        yv = 255 if yi == grid - 1 else (yi * step)
                        struct.pack_into("<I", ycbcr, idx * 4, yv | (yv << 8) | (128 << 16))
                        idx += 1
            body = bytes(beef) + bytes(ycbcr)
            crc = _z13.crc32(body) & 0xFFFFFFFF
            flags = bake_s5l.S5L_FLAG_BEEF9 | (bake_s5l.S5L_FLAG_YCBCR33 if grid == 33 else bake_s5l.S5L_FLAG_YCBCR17)
            hdr = bytearray(bake_s5l.S5L_HEADER_SIZE)
            struct.pack_into("<4I", hdr, 0, bake_s5l.S5L_MAGIC, bake_s5l.S5L_VERSION, flags, crc)
            t_b = title.encode("ascii")[:23]
            hdr[16:16 + len(t_b)] = t_b
            return bytes(hdr) + body

        s5l_ycb17 = make_y_to_cb_s5l(17, "NV12 Y2Cb 17")
        s5l_ycb33 = make_y_to_cb_s5l(33, "NV12 Y2Cb 33")
        s5l_bw33  = bake_s5l.bake_s5l_bytes(bake_s5l.preset_bw_trix, "Tri-X BW 33", grid_size=33)

        sd_nv12 = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\S5_UD_A.BIN": vq.make_debug_kv_bytes(1),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\001.S5L": s5l_ycb17,
            "A:\\LUT\\002.S5L": s5l_ycb33,
            "A:\\LUT\\003.S5L": s5l_bw33,
        }
        W13, H13, S13 = 1026, 512, 1152  # 1026 = 64*16 + 2 (hits NEON + scalar tail!), 1152 = 9*128 HW stride
        nv12_y_in = bytearray(S13 * H13)
        nv12_c_in = bytearray(S13 * (H13 // 2))  # Neutral Cb=0, Cr=0 (signed)
        # Pair 0 (rows 0,1): Y0=0 (Cb=-128), Y1=240 (Cb=+112) -> exact (-128 + 112) >> 1 = -8 (0xF8)
        nv12_y_in[0 * S13 : 0 * S13 + W13] = bytes([0]) * W13
        nv12_y_in[1 * S13 : 1 * S13 + W13] = bytes([240]) * W13
        # Pair 1 (rows 2,3): Y0=127 (Cb=-1), Y1=128 (Cb=0) -> exact (-1 + 0) >> 1 = -1 (0xFF)
        nv12_y_in[2 * S13 : 2 * S13 + W13] = bytes([127]) * W13
        nv12_y_in[3 * S13 : 3 * S13 + W13] = bytes([128]) * W13
        # Pair 2 (rows 4,5): Y0=0 (Cb=-128), Y1=16 (Cb=-112) -> exact (-128 + -112) >> 1 = -120 (0x88)
        nv12_y_in[4 * S13 : 4 * S13 + W13] = bytes([0]) * W13
        nv12_y_in[5 * S13 : 5 * S13 + W13] = bytes([16]) * W13

        qb, g, h, c, _, key = boot_lut17(sd_nv12)
        try:
            # Turn Bayer dither OFF (Page 2 row 7) so Y=127 interpolates deterministically
            key(b0=0)
            for _ in range(7):
                key(b0=K_DOWN)
            key(b0=K_SET)  # Bayer dither OFF
            for _ in range(6):
                key(b0=0x04)  # UP -> row 1 (当前LUT, currently 1 = 001.S5L 17^3)

            for label, mode_step in (("17^3", False), ("33^3", True)):
                if mode_step:
                    key(b1=0x02)  # 1 -> 2 (002.S5L 33^3)
                g.wmem(Y_ADDR, bytes(nv12_y_in))
                g.wmem(C_ADDR, bytes(nv12_c_in))
                run_shot(qb, g, h, w=W13, hgt=H13, site=VA_CDU_B, fmt_48=0, stride=S13, read_back=False)
                out_c0 = g.rmem(C_ADDR + 0 * S13, W13)
                out_c1 = g.rmem(C_ADDR + 1 * S13, W13)
                out_c2 = g.rmem(C_ADDR + 2 * S13, W13)
                exp_p0 = bytes([0xF8, 0x00]) * (W13 // 2)  # Cb=-8, Cr=0
                exp_p1 = bytes([0xFF, 0x00]) * (W13 // 2)  # Cb=-1, Cr=0
                exp_p2 = bytes([0x88, 0x00]) * (W13 // 2)  # Cb=-120, Cr=0
                assert out_c0 == exp_p0, (
                    f"NV12 {label} pair0 (Y=0/240) chroma mismatch! got head={out_c0[:4].hex()} tail={out_c0[-4:].hex()}"
                )
                assert out_c1 == exp_p1, (
                    f"NV12 {label} pair1 (Y=127/128) chroma rounding mismatch! got head={out_c1[:4].hex()} tail={out_c1[-4:].hex()}"
                )
                assert out_c2 == exp_p2, (
                    f"NV12 {label} pair2 (Y=0/16) chroma mismatch! got head={out_c2[:4].hex()} tail={out_c2[-4:].hex()}"
                )

            # 33^3 Monochrome B&W fast path (mode 2 -> 3): verify NV16 & NV12 max_chroma == 0 and mono=1 in log!
            key(b1=0x02)  # 2 -> 3 (003.S5L 33^3 Tri-X BW)
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            bw33_y, bw33_c = run_shot(qb, g, h, site=VA_CDU_B, fmt_48=1)
            assert max(bw33_c) == 0 and min(bw33_c) == 0, "33^3 NV16 mono chroma not exact 0!"
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c[:W * (H // 2)])
            _, bw33_nv12_c = run_shot(qb, g, h, site=VA_CDU_B, fmt_48=0)
            assert max(bw33_nv12_c[:W * (H // 2)]) == 0, "33^3 NV12 mono chroma not exact 0!"
            key(b0=0x2000)  # Close menu -> flushes unified A:\S5_DK.LOG
            assert "A:\\LUT17.LOG" not in sd_nv12
            log13 = sd_nv12.get("A:\\S5_DK.LOG", b"").decode("utf-8", errors="replace")
            assert "g=33" in log13 and "mono=1" in log13 and "pri=222" in log13, f"Bad 33^3 mono log:\n{log13}"
            print("[PASS] QEMU Test 13 (NV12 17^3/33^3 Vertical Chroma Avg NEON+Tail=0-LSB EXACT + 33^3 Mono NV16/NV12): 100% PASS!")
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 14: Luminol Exit (Back / DeleteLong / Touch / Half-Shutter), Screen-Gated HUD & AF Mode Hijack ---
        qb, g, h, c, canvas, key = boot_lut17()
        try:
            g.wmem(0x08AA45B5, b"\x00")
            g.wmem(0x08CC1864, b"\x00")

            def set_gui_screen(
                screen_id: int,
                *,
                rec: int = 1,
                busy: int = 0,
                lv_act: int = 1,
                disp_en: int = 1,
                disp_supp: int = 0,
                disp_mode: int = 1,
            ) -> None:
                g.wmem(0x08A9288C, struct.pack("<H", screen_id))
                g.wmem(0x08AA1110, struct.pack("<I", rec))
                g.wmem(0x08AA1120, struct.pack("<I", busy))
                g.wmem(0x08A928B4, struct.pack("<I", lv_act))
                g.wmem(0x08AA0F96, struct.pack("<B", disp_en))
                g.wmem(0x08AA0FF8, struct.pack("<I", disp_supp))
                g.wmem(0x08AA0CA7, struct.pack("<B", disp_mode))

            def seed_liveview_bg() -> np.ndarray:
                """Draw a rich synthetic Live View landscape + subtle bottom exposure strip."""
                yy = np.linspace(0.0, 1.0, 640, dtype=np.float32)[:, None]
                xx = np.linspace(0.0, 1.0, 960, dtype=np.float32)[None, :]
                r = np.clip(0.16 + 0.58 * (1.0 - yy) * xx + 0.12 * np.sin(xx * 6.0), 0.0, 1.0)
                gg = np.clip(0.24 + 0.42 * np.sin(yy * 2.8) + 0.18 * (1.0 - xx), 0.0, 1.0)
                b = np.clip(0.45 + 0.40 * (1.0 - yy) * (1.0 - 0.5 * xx), 0.0, 1.0)
                fb = np.ones((640, 960, 4), dtype=np.float32)
                fb[:, :, 0] = r
                fb[:, :, 1] = gg
                fb[:, :, 2] = b
                # Subtle simulated camera bottom HUD bar (y=568..640) & top icon bar (y=0..52)
                fb[568:640, :, :3] *= 0.28
                fb[0:52, :, :3] *= 0.55
                canvas.fb[:, :, :] = fb
                return fb.copy()

            def phys_tick(b0: int = 0, b1: int = 0, touch: int = 0, b0_rep: int = 0) -> int:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                struct.pack_into("<I", pkt, 8, b0_rep)
                struct.pack_into("<I", pkt, 0x14, b1)
                struct.pack_into("<I", pkt, 0x4C, touch)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                return rv

            def read_exif_sw_hud() -> str:
                E_APP1, E_HDR, E_CUR, E_TAG = 0x0E010000, 0x0E011000, 0x0E011100, 0x0E011200
                g.wmem(E_APP1, b"\x00" * 0x280)
                g.wmem(E_HDR, struct.pack("<III", 0, E_APP1, 0))
                g.wmem(E_CUR, struct.pack("<6I", 0, 0, 0, 0, 0, 0x200))
                g.wmem(E_TAG, struct.pack("<HHIII", 0x0131, 2, 0, 0, 0x078B25D9))
                _, rc_ex = vq.run_thumb(g, VA_PB3_EXIF_SW_FN, RET_TRAP, {RET_TRAP}, h,
                                        r0=E_HDR, r1=0x20, r2=E_CUR, r3=E_TAG, lr=RET_TRAP)
                assert rc_ex == 0
                _, _, cnt_ex, _ = struct.unpack("<HHII", g.rmem(E_APP1 + 0x20, 12))
                return g.rmem(E_APP1 + 0x200, cnt_ex).decode("ascii")

            # 14.0. Luminol Control Panel exit via Back (b0 0x80), Long-Delete (b1 0x1000),
            #       Touchscreen Back (pkt[19] 0x40), and Half-Shutter S1 (b0 0x100 close + passthrough)!
            set_gui_screen(0x5020, rec=1, busy=1, lv_act=0, disp_en=0, disp_supp=1, disp_mode=1)
            assert phys_tick(b0=0x00000080) == 1, "KEY_DELETE (b0 0x80) did not consume Back inside Luminol!"
            orig_before = c["orig_phys"]
            assert phys_tick(b0=0) == 0 and c["orig_phys"] == orig_before + 1, "Luminol did not close after KEY_DELETE!"

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            assert phys_tick(b1=0x00001000) == 1, "KEY_DELETE_LONG (b1 0x1000) did not consume inside Luminol!"
            orig_before = c["orig_phys"]
            assert phys_tick(b0=0) == 0 and c["orig_phys"] == orig_before + 1, "Luminol did not close after KEY_DELETE_LONG!"

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            assert phys_tick(touch=0x00000040) == 1, "Touchscreen Back (pkt[19] 0x40) did not consume inside Luminol!"
            orig_before = c["orig_phys"]
            assert phys_tick(b0=0) == 0 and c["orig_phys"] == orig_before + 1, "Luminol did not close after Touch Back!"

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            orig_before = c["orig_phys"]
            assert phys_tick(b0=0x00000100) == 0, "Half-Shutter S1 inside Luminol was blocked instead of passing through!"
            assert c["orig_phys"] == orig_before + 1, "Half-Shutter S1 inside Luminol did not reach native firmware gate!"
            orig_before = c["orig_phys"]
            assert phys_tick(b0=0) == 0 and c["orig_phys"] == orig_before + 1, "Luminol remained open after Half-Shutter S1!"

            # 14A. Settings / Setup Menu (0x5020) hides LUT HUD completely AND ignores AF Mode trigger!
            assert phys_tick(b0=0x00200000) == 0, "AF Mode button (b0=0x00200000) should pass through on Settings Menu!"
            bg_ref = seed_liveview_bg()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert np.allclose(canvas.fb[:, :, :3], bg_ref[:, :, :3], atol=1e-5), \
                "LUT HUD leaked pixels onto Settings / Main Menu screen!"

            # 14B. Switch to Live View Shooting (0x1001): press real DC-S5 [•] AF Mode (b0=0x00200000) -> opens picker!
            set_gui_screen(0x1001, rec=1, busy=0, lv_act=1, disp_en=1, disp_supp=0, disp_mode=1)
            vg_pre = canvas.snapshot_vg_state()
            bg_ref = seed_liveview_bg()
            assert phys_tick(b0=0x00200000) == 1, "DC-S5 AF Mode (b0=0x00200000) hotkey did not open HUD picker!"
            # Hold auto-repeat (b0_rep=0x00200000) MUST consume without bounce-closing the picker!
            assert phys_tick(b0=0, b0_rep=0x00200000) == 1, "AF Mode auto-repeat was not consumed!"
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak in HUD picker!"
            # Right side of Live View (x >= 450) MUST remain 100% untouched (proves ZERO solid vgClear!)
            assert np.allclose(canvas.fb[:, 450:, :3], bg_ref[:, 450:, :3], atol=1e-5), \
                "HUD picker overwrote unobstructed right Live View area (possible vgClear leak)!"
            # Inside card center (e.g. y=200, x=200) MUST differ from background AND stay translucent (not pure 0!)
            diff_in_card = np.abs(canvas.fb[200:260, 120:320, :3] - bg_ref[200:260, 120:320, :3]).max()
            assert diff_in_card > 0.05, "LUT selector card did not render (or bounce-closed on repeat)!"
            # Fresh second press of [•] (b0=0x00200000) closes picker cleanly
            assert phys_tick(b0=0x00200000) == 1, "Second AF Mode press did not close HUD picker!"
            bg_ref = seed_liveview_bg()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert np.allclose(canvas.fb[80:480, :, :3], bg_ref[80:480, :, :3], atol=1e-5), \
                "HUD picker did not close cleanly on second AF Mode press!"
            # Legacy bit (b0=0x00020000) still works as an alias to open picker for 14C
            assert phys_tick(b0=0x00020000) == 1, "Legacy AF Mode alias (b0=0x00020000) did not open HUD picker!"
            bg_ref = seed_liveview_bg()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert np.abs(canvas.fb[200:260, 120:320, :3] - bg_ref[200:260, 120:320, :3]).max() > 0.05
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_picker_open.png")

            # 14C. Switch LUT via Dial CW (b1=0x02) -> verify ZERO dial leak into 0x0663E3A6, then LEFT x4 -> 80%
            orig_before = c["orig_phys"]
            assert phys_tick(b1=0x02) == 1, "DIAL_R not consumed by expanded HUD picker!"
            # Same-tick dial dispatch (0x0663E3A6) MUST ALSO be blocked!
            vq.run_thumb(g, 0x0663E3A6, 0x0A002FF0, {RET_TRAP}, h, r0=0x0A002FF0 + 0x48, lr=RET_TRAP)
            assert c["orig_phys"] == orig_before, "Dial event leaked past HUD into native camera 0x0663E3A6!"
            phys_tick(b0=0)
            # First step lands on the next series header (does not apply); second reaches the LUT.
            assert phys_tick(b1=0x02) == 1, "Second DIAL_R not consumed by expanded HUD picker!"
            phys_tick(b0=0)
            for _ in range(4):
                assert phys_tick(b0=0x01) == 1  # LEFT x4 -> 80%
            # Render updated expanded picker showing slot 2/8 (Cinema TealOrange) @ 80%
            seed_liveview_bg()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_picker_open.png")
            ex_after = read_exif_sw_hud()
            assert "Cinema TealOrange" in ex_after and "(80%)" in ex_after, f"Unexpected EXIF after HUD pick: {ex_after!r}"

            # 14D. Half-Shutter S1 (b0=0x00000100) MUST collapse picker to 1-line badge AND pass through (rv == 0)!
            orig_before = c["orig_phys"]
            assert phys_tick(b0=0x00000100) == 0, "Half-Shutter S1 was blocked instead of passing through!"
            assert c["orig_phys"] == orig_before + 1, "Half-Shutter S1 did not reach native firmware gate!"
            bg_ref = seed_liveview_bg()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leak in HUD badge!"
            # Card upper area (y=80..480) MUST be completely clear now (only minimal bottom-left 1-line pill drawn!)
            assert np.allclose(canvas.fb[80:480, :, :3], bg_ref[80:480, :, :3], atol=1e-5), \
                "Collapsed LUT picker left stale pixels in upper area!"
            badge_diff = np.abs(canvas.fb[520:565, 20:320, :3] - bg_ref[520:565, 20:320, :3]).max()
            assert badge_diff > 0.05, "Collapsed 1-line LUT badge was not rendered!"
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_picker_badge.png")

            # Verify shooting with Cinema TealOrange @ 80% selected from HUD actually bakes pixels accurately!
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            p_y, p_c = run_shot(qb, g, h, site=VA_CDU_B)
            rp_y, rp_c = eval_ground_truth_rmse(orig_y, orig_c, p_y, p_c, bake_s5l.preset_teal_orange, 0.8)
            assert rp_y < 1.0 and rp_c < 1.0, f"HUD-selected LUT shoot RMSE too high: {rp_y:.3f}/{rp_c:.3f}"

            # 14E. Playback (0x3001, disp_mode=2) & Return to Settings (0x5020) hide HUD completely AND ignore trigger!
            for label_scr, scr_id, dm in (("Playback", 0x3001, 2), ("Settings", 0x5020, 1)):
                set_gui_screen(scr_id, disp_mode=dm)
                assert phys_tick(b0=0x00200000) == 0, f"AF Mode trigger should pass through during {label_scr}!"
                bg_ref = seed_liveview_bg()
                vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                assert np.allclose(canvas.fb[:, :, :3], bg_ref[:, :, :3], atol=1e-5), \
                    f"LUT HUD drew over {label_scr} screen!"

            # 14F. Surgical bit-level consume (AF Mode + Half-Shutter S1) + Luminol Key Learn -> Lens Fn rebind
            set_gui_screen(0x1001, rec=1, busy=0, lv_act=1, disp_en=1, disp_supp=0, disp_mode=1)
            orig_before = c["orig_phys"]
            # Both AF Mode (0x00200000) & Half-Shutter S1 (0x00000100) in one packet:
            # AF Mode toggles picker open and is surgically stripped; S1 collapses picker and passes through to firmware!
            assert phys_tick(b0=0x00200000 | 0x00000100) == 0, "Concurrent AF Mode + S1 should pass S1 through!"
            assert c["orig_phys"] == orig_before + 1, "S1 did not reach native firmware gate!"
            pkt_b0_after = struct.unpack("<I", g.rmem(0x0A002FF0 + 0x48 + 4, 4))[0]
            assert pkt_b0_after == 0x00000100, f"Expected surgical strip 0x00000100, got 0x{pkt_b0_after:08X}"

            # Open Luminol -> L1(LEFT) -> 全局设置(DOWN) -> L2(RIGHT) -> 按键映射(DOWN x2) -> Row 0 (RIGHT) -> SET (Learn)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            assert phys_tick(b0=0) == 1
            for seq_b0 in (0x01, K_DOWN, 0x02, K_DOWN, K_DOWN, 0x02, K_SET):
                assert phys_tick(b0=seq_b0) == 1, f"Luminol key nav step 0x{seq_b0:X} failed"
            # Learn dialog active -> capture Lens Fn (b1=0x8000)
            assert phys_tick(b1=0x8000) == 1, "Key Learn did not capture Lens Fn!"
            # Exit Luminol via Half-Shutter S1 -> back to Live View
            assert phys_tick(b0=0x00000100) == 0
            assert phys_tick(b0=0) == 0

            # Now Lens Fn (b1=0x8000) MUST open the LUT picker HUD, and old AF Mode (0x00200000) MUST pass through!
            assert phys_tick(b1=0x8000) == 1, "Rebound Lens Fn did not open LUT picker!"
            bg_ref = seed_liveview_bg()
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert not np.allclose(canvas.fb[:, :, :3], bg_ref[:, :, :3], atol=1e-5), \
                "LUT picker did not render after Lens Fn Key Learn!"
            assert phys_tick(b0=0x00000100) == 0, "Half-Shutter S1 did not collapse rebound picker!"
            orig_before = c["orig_phys"]
            assert phys_tick(b0=0x00200000) == 0 and c["orig_phys"] == orig_before + 1, \
                "Old AF Mode key should pass through after rebinding to Lens Fn!"

            print(
                f"[PASS] QEMU Test 14 (Luminol Exit + Screen-Gated HUD + Surgical Consume + Key Learn Rebind + AF/LensFn Hijack): "
                f"shoot @80% RMSE={rp_y:.3f}/{rp_c:.3f} -> out/lut17_picker_open.png & out/lut17_picker_badge.png!"
            )
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 15: Photo-Style-Aware Picker Filter (S5L header tag, .CUB #LUMIXPHOTOSTYLE, title suffix) ---
        # Round-trip the new S5L +0x3F photo_style byte through bake_s5l first.
        s5l_std_hdr = bake_s5l.bake_s5l_bytes(bake_s5l.preset_teal_orange, "Std Hdr", style=bake_s5l.S5L_STYLE_STD)
        assert s5l_std_hdr[bake_s5l.S5L_STYLE_OFFSET] == bake_s5l.S5L_STYLE_STD
        assert s5l_id[bake_s5l.S5L_STYLE_OFFSET] == bake_s5l.S5L_STYLE_NONE
        assert struct.unpack_from("<I", s5l_std_hdr, 12)[0] == zlib.crc32(s5l_std_hdr[64:]) & 0xFFFFFFFF
        cub_nat_bytes = make_cube_bytes(bake_s5l.preset_fuji_nc, "Nat Cube", 17).replace(
            b"LUT_3D_SIZE", b"#LUMIXPHOTOSTYLE NAT\nLUT_3D_SIZE", 1)
        cub_nat_path = td_path / "nat.cube"
        cub_nat_path.write_bytes(cub_nat_bytes)
        assert bake_s5l.read_lumix_photo_style(cub_nat_path) == bake_s5l.S5L_STYLE_NAT
        sd_flt = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\001.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "Plain A"),
            "A:\\LUT\\002.S5L": s5l_std_hdr,
            "A:\\LUT\\003.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_fuji_nc, "Log Title (VLOG)"),
            "A:\\LUT\\004.CUB": cub_nat_bytes,
            "A:\\LUT\\005.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_bw_trix, "Std Two", style=bake_s5l.S5L_STYLE_STD),
            "A:\\LUT\\006.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "Log Hdr", style=bake_s5l.S5L_STYLE_VLOG),
        }
        all_titles = ["Plain A", "Std Hdr", "Log Title (VLOG)", "Nat Cube", "Std Two", "Log Hdr"]
        # Native V2.90 menu IDs are independent of the on-disk S5L tag numbers.
        extra_styles = {
            0x01: (4, "Vivid"), 0x03: (9, "Monochrome"),
            0x04: (10, "L.Monochrome"), 0x05: (7, "Landscape"), 0x06: (8, "Portrait"),
            0x09: (15, "Like709"), 0x0C: (16, "Like2100"), 0x0D: (11, "L.Monochrome D"),
            0x0E: (6, "Flat"), 0x0F: (13, "Cinelike D2"), 0x10: (14, "Cinelike V2"),
            0x1C: (5, "L.ClassicNeo"), 0x1D: (12, "L.Monochrome S"),
        }
        for slot, (tag, title) in enumerate(extra_styles.values(), 7):
            tagged = bytearray(s5l_id)
            tagged[16:40] = title.encode("ascii").ljust(24, b"\x00")
            tagged[bake_s5l.S5L_STYLE_OFFSET] = tag
            sd_flt[f"A:\\LUT\\{slot:03d}.S5L"] = bytes(tagged)
            all_titles.append(title)
        qb, g, h, c, canvas, key = boot_lut17(sd_flt)
        try:
            g.wmem(0x08AA45B5, b"\x00")

            def flt_tick(b0: int = 0, b1: int = 0) -> int:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                struct.pack_into("<I", pkt, 0x14, b1)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                return rv

            def flt_active_title() -> str:
                E_APP1, E_HDR, E_CUR, E_TAG = 0x0E010000, 0x0E011000, 0x0E011100, 0x0E011200
                g.wmem(E_APP1, b"\x00" * 0x280)
                g.wmem(E_HDR, struct.pack("<III", 0, E_APP1, 0))
                g.wmem(E_CUR, struct.pack("<6I", 0, 0, 0, 0, 0, 0x200))
                g.wmem(E_TAG, struct.pack("<HHIII", 0x0131, 2, 0, 0, 0x078B25D9))
                _, rc_ex = vq.run_thumb(g, VA_PB3_EXIF_SW_FN, RET_TRAP, {RET_TRAP}, h,
                                        r0=E_HDR, r1=0x20, r2=E_CUR, r3=E_TAG, lr=RET_TRAP)
                assert rc_ex == 0
                _, _, cnt_ex, _ = struct.unpack("<HHII", g.rmem(E_APP1 + 0x20, 12))
                txt = g.rmem(E_APP1 + 0x200, cnt_ex).decode("ascii", errors="replace").rstrip("\x00")
                # "Ver.2.9 | <lut17 note>" -> note (empty when the LUT is off -> stock "Ver.2.9")
                parts = txt.split(" | ")
                return parts[1].strip() if len(parts) > 1 else ""

            def picker_ring(style_byte: int, png: str | None = None) -> list[str]:
                """Open the picker in style_byte and DIAL_R once around the visible ring.

                DIAL_R also steps over the non-applying series header rows; only a change of
                the active LUT title counts as a visited entry."""
                g.wmem(0x08CC1864, bytes([style_byte]))
                assert flt_tick(b0=0x00200000) == 1, "AF Mode did not open the LUT picker"
                flt_tick(b0=0)
                seen: list[str] = []
                last = flt_active_title()
                for _ in range(2 * len(all_titles) + 4):
                    assert flt_tick(b1=0x02) == 1, "DIAL_R not consumed by the LUT picker"
                    flt_tick(b0=0)
                    t = flt_active_title()
                    if t == last:
                        continue  # landed on a series header row (does not change the LUT)
                    if t == "Plain A" and seen:
                        break
                    seen.append(t)
                    last = t
                if png:
                    # Step forward onto the first tagged LUT (skipping series headers), render on
                    # a cleared frame, then step back the same number of times to "Plain A".
                    steps = 0
                    for _ in range(2 * len(all_titles) + 4):
                        assert flt_tick(b1=0x02) == 1
                        flt_tick(b0=0)
                        steps += 1
                        if flt_active_title() != "Plain A":
                            break
                    canvas.fb[:, :, :3] = 0.0
                    canvas.fb[:, :, 3] = 1.0
                    vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                    canvas.save_png(DEVKIT_ROOT / "out" / png)
                    for _ in range(steps):
                        assert flt_tick(b1=0x01) == 1  # DIAL_L: restore "Plain A" for the next ring
                        flt_tick(b0=0)
                assert flt_tick(b0=0x00000100) == 0, "Half-shutter did not collapse the LUT picker"
                flt_tick(b0=0)
                return seen

            # 生效格调 (row 6) default 全部照片格调 -> SET once -> 匹配当前格调 (LUT_APPLY_MATCH)
            key(b0=0)
            for _ in range(6):
                key(b0=K_DOWN)
            key(b0=K_SET)

            # Leave the Luminol panel and enter Live View shooting (s_mode starts at 001 "Plain A", untagged)
            assert flt_tick(b0=0x00000100) == 0
            flt_tick(b0=0)
            g.wmem(0x08A9288C, struct.pack("<H", 0x1001))
            g.wmem(0x08AA1110, struct.pack("<I", 1))
            g.wmem(0x08AA1120, struct.pack("<I", 0))
            g.wmem(0x08A928B4, struct.pack("<I", 1))
            g.wmem(0x08AA0F96, struct.pack("<B", 1))
            g.wmem(0x08AA0FF8, struct.pack("<I", 0))
            g.wmem(0x08AA0CA7, struct.pack("<B", 1))
            g.wmem(0x08CC1864, b"\x00")
            t0_title = flt_active_title()
            assert t0_title == "Plain A", f"Unexpected start LUT {t0_title!r}"

            # 15A. Picker lists only LUTs for the current style ("" = row 0 / LUT off; untagged "Plain A" always)
            expect = {
                0x00: ["", "Plain A", "Std Hdr", "Std Two"],                 # Standard: S5L header tag
                0x0A: ["", "Plain A", "Log Title (VLOG)", "Log Hdr"],        # V-Log: title suffix + header tag
                0x0B: ["", "Plain A", "Log Title (VLOG)", "Log Hdr"],        # Stock V-Log family alias
                0x02: ["", "Plain A", "Nat Cube"],                           # Natural: .CUB #LUMIXPHOTOSTYLE
                0x07: ["", "Plain A"],                                       # Legacy Cinelike D is distinct from D2
                0x08: ["", "Plain A"],                                       # Legacy Cinelike V is distinct from V2
                0x11: ["", "Plain A"],                                       # Standard(HLG) is distinct from Standard
                0x30: ["", "Plain A"],                                       # unclassified: untagged only
            }
            expect.update({ps: ["", "Plain A", title] for ps, (_, title) in extra_styles.items()})
            pngs = {0x00: "lut17_picker_filter_std.png", 0x0A: "lut17_picker_filter_vlog.png",
                    0x02: "lut17_picker_filter_nat.png"}
            for ps, exp_ring in expect.items():
                ring = picker_ring(ps, pngs.get(ps))
                assert sorted(ring + ["Plain A"]) == sorted(exp_ring), (
                    f"Photo style 0x{ps:02X}: picker visited {ring!r}, expected {exp_ring!r}"
                )

            # 15B. A tagged LUT is only APPLIED in its own style: pick "Std Hdr" in Standard, then switch to V-Log
            g.wmem(0x08CC1864, b"\x00")
            assert flt_tick(b0=0x00200000) == 1
            flt_tick(b0=0)
            assert flt_tick(b1=0x02) == 1  # Plain A -> Std series header
            flt_tick(b0=0)
            assert flt_tick(b1=0x02) == 1  # Std series header -> Std Hdr
            flt_tick(b0=0)
            assert flt_tick(b0=0x00000100) == 0
            flt_tick(b0=0)
            assert flt_active_title() == "Std Hdr"
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            std_y, std_c = run_shot(qb, g, h, site=VA_CDU_B)
            assert (std_y, std_c) != (orig_y, orig_c), "Std Hdr was not applied in Standard"
            g.wmem(0x08CC1864, b"\x0A")  # camera switched to V-Log
            assert flt_active_title() == "", "Std Hdr EXIF note must be dropped in V-Log"
            g.wmem(Y_ADDR, orig_y)
            g.wmem(C_ADDR, orig_c)
            vl_y, vl_c = run_shot(qb, g, h, site=VA_CDU_B)
            assert vl_y == orig_y and vl_c == orig_c, "Standard-tagged LUT must not touch a V-Log shot"
            seed_bg = canvas.fb.copy()
            canvas.fb[:, :, :3] = 0.0
            canvas.fb[:, :, 3] = 1.0
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_badge_style_mismatch.png")
            canvas.fb[:, :, :] = seed_bg
            g.wmem(0x08CC1864, b"\x00")  # back to Standard: applied again
            assert flt_active_title() == "Std Hdr"
            assert flt_tick(b0=0x00200000) == 1
            flt_tick(b0=0)
            assert flt_tick(b1=0x01) == 1  # Std Hdr -> Std series header
            flt_tick(b0=0)
            assert flt_tick(b1=0x01) == 1  # Std series header -> Plain A
            flt_tick(b0=0)
            assert flt_tick(b0=0x00000100) == 0
            flt_tick(b0=0)
            assert flt_active_title() == "Plain A"

            # 15C. 生效格调 -> SET x2 (匹配当前格调 -> 仅V-Log/自定 -> 全部照片格调): full catalog again in V-Log
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(b0=0)
            for _ in range(6):  # panel reopens on row 0 -> row 6 (生效格调)
                key(b0=K_DOWN)
            key(b0=K_SET)
            key(b0=K_SET)
            assert flt_tick(b0=0x00000100) == 0
            flt_tick(b0=0)
            ring_all = picker_ring(0x0A)
            assert sorted(ring_all + ["Plain A"]) == sorted([""] + all_titles), (
                f"生效格调=全部照片格调 should list every LUT, got {ring_all!r}"
            )
            print("[PASS] QEMU Test 15 (生效格调=匹配当前格调: S5L hdr / .CUB #LUMIXPHOTOSTYLE / title suffix tags, "
                  "all 16 supported tags, V-Log alias, legacy Cinelike/HLG Photo/unknown fallback, mismatched LUT not applied, "
                  "全部照片格调 -> full list) -> out/lut17_picker_filter_{std,vlog,nat}.png")
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 16: measured High Resolution JPEG layouts, both image banks ---
        high_sd = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\001.S5L": s5l33_to,
        }
        # Width, full height, pitch, estimate height, captured channel, final size limit.
        high_layouts = (
            (12000, 8000, 14592, 2672, 0, 22117376),  # 3:2 XL
            (10656, 8000, 14592, 2672, 0, 21533184),  # 4:3 XL
            (12000, 6736, 14592, 2248, 1, 22609920),  # 16:9 XL
            (8000, 8000, 10496, 2672, 0, 18204160),   # 1:1 XL
            (7552, 5662, 10496, 1888, 0, 11580416),   # 4:3 LL, observed height
            (7552, 5664, 10496, 1888, 0, 11580416),   # 4:3 LL, nominal height
            (8496, 4784, 10496, 1600, 1, 12712960),   # 16:9 LL
            (5664, 5664, 6400, 1888, 0, 9317888),    # 1:1 LL
        )
        guard = b"\xA5" * 128
        for high_w, high_h, high_pitch, est_h, stock_ch, max_bytes in high_layouts:
            plane_size = high_h * high_pitch
            initial_rows = [np.full((2, high_pitch), 0xA5, dtype=np.uint8) for _ in range(2)]
            x = np.arange(high_w)
            for parity in (0, 1):
                initial_rows[0][parity, :high_w] = 24 + ((x + parity * 43) % 192)
                initial_rows[1][parity, :high_w:2] = 42 + parity * 35
                initial_rows[1][parity, 1:high_w:2] = 211 - parity * 44

            high_images = []
            for label, rows in zip(("y", "c"), initial_rows):
                path = td_path / f"highres_{label}_in.bin"
                with path.open("wb") as stream:
                    stream.truncate(plane_size + len(guard))
                    stream.seek(plane_size)
                    stream.write(guard)
                data = np.memmap(path, mode="r+", dtype=np.uint8, shape=(high_h, high_pitch))
                data[0::2] = rows[0]
                data[1::2] = rows[1]
                data.flush()
                del data
                high_images.append(path)

            est_last_row = (min(est_h, (high_h + 2) // 3) - 1) * 3
            last_other_row = high_h - 1
            if last_other_row % 3 == 0:
                last_other_row -= 1
            jobs = [(False, stock_ch, max_bytes), (True, 1 - stock_ch, max_bytes)]
            if (high_w, high_h) == (12000, 8000):
                jobs = [(False, 0, max_bytes), (False, 1, 24928256), (True, 0, 21609984)]
            for bank1, channel, limit in jobs:
                high_y = 0x40000000 if bank1 else 0x30000000
                physical = (high_y, high_y + plane_size + len(guard))
                cpu_vas = tuple(base + 0x80000000 if bank1 else base for base in physical)
                qb, g, h, _, _, _ = boot_lut17(high_sd, extra_loads=zip(high_images, physical), bank1_alias=bank1)
                try:
                    g.wmem(0x08CC1864, b"\x0A")  # V-Log
                    run_shot(qb, g, h, w=high_w, hgt=est_h, site=VA_CDU_B, ch=channel,
                             stride=3 * high_pitch, y_addr=physical[0], c_addr=physical[1],
                             is_est=True, read_back=False)
                    baked_rows = []
                    for base, rows in zip(cpu_vas, initial_rows):
                        # Pass 1 (est_k=3) bakes rows 0, 3, 6, 9, ... hitting ALL 4 phases mod 4:
                        #   row 0 -> phase 0, row 9 -> phase 1, row 6 -> phase 2, row 3 -> phase 3!
                        baked = [g.rmem(base + index * high_pitch, high_pitch) for index in (0, 9, 6, 3)]
                        assert all(row[:high_w] != rows[ph % 2, :high_w].tobytes() for ph, row in enumerate(baked))
                        assert g.rmem(base + high_pitch, high_pitch) == rows[1].tobytes()
                        assert g.rmem(base + est_last_row * high_pitch, high_pitch) == baked[est_last_row % 4]
                        assert g.rmem(base + last_other_row * high_pitch, high_pitch) == rows[last_other_row % 2].tobytes()
                        assert g.rmem(base + plane_size, len(guard)) == guard
                        baked_rows.append(baked)

                    final_job = dict(w=high_w, hgt=high_h, site=VA_CDU_B, ch=channel,
                                     stride=high_pitch, y_addr=physical[0], c_addr=physical[1],
                                     size_limit_flag=0, max_bytes=limit, read_back=False)
                    run_shot(qb, g, h, **final_job)
                    for label, pa, va, baked, original in zip(("y", "c"), physical, cpu_vas, baked_rows, initial_rows):
                        path = td_path / f"highres-{label}-out.bin"
                        qb.qmp.cmd("pmemsave", {"val": pa, "size": plane_size, "filename": str(path)})
                        data = np.memmap(path, mode="r", dtype=np.uint8, shape=(high_h, high_pitch))
                        for phase, row in enumerate(baked):
                            assert row[high_w:] == original[phase % 2, high_w:].tobytes()
                            assert np.all(data[phase::4] == np.frombuffer(row, dtype=np.uint8)), (
                                f"{high_w}x{high_h} CH{channel} {label} phase={phase} has missing, double-baked, or out-of-width pixels"
                            )
                        del data
                        assert g.rmem(va + plane_size, len(guard)) == guard

                    run_shot(qb, g, h, **final_job)
                    for base, baked in zip(cpu_vas, baked_rows):
                        assert g.rmem(base, high_pitch) == baked[0], "High Resolution encoder retry applied LUT again"
                finally:
                    qb.__exit__(None, None, None)
            print(f"[PASS] QEMU 16 High Resolution {high_w}x{high_h}, pitch {high_pitch}, both memory banks")
        print("[PASS] QEMU Test 16 (High Resolution JPEG: every physical row baked once, 4x4 Bayer phase intact, padding intact)")

        # --- Scenario 17: Issue #102 — 33^3 V-Log 4x4 Anti-Banding + 2D Chroma Bayer + NEON/Scalar Parity ---
        def vlog_film_preset(r: float, g: float, b: float) -> tuple[float, float, float]:
            def _v2r(v: float) -> float:
                lin = (v - 0.125) / 5.6 if v < 0.181 else (10.0 ** ((v - 0.598206) / 0.241514)) - 0.00873
                lin = max(0.0, lin) * 1.15
                y = (lin * (2.51 * lin + 0.03)) / (lin * (2.43 * lin + 0.59) + 0.14)
                return max(0.0, min(1.0, y ** (1.0 / 2.2)))
            return (_v2r(r), _v2r(g), _v2r(b))

        s5l33_vlog = bake_s5l.bake_s5l_bytes(vlog_film_preset, "VLog33 Film", grid_size=33)
        # Non-16-aligned width W17=1030 (64*16 + 6 scalar tail pixels!) x H17=512 (HW stride=1152)
        W17, S17, H17 = 1030, 1152, 512
        y17_in = bytearray(H17 * S17)
        c17_in = bytearray(H17 * S17)
        # Rows 0..15: 96 V-Log gray steps (Y=48..143), each repeated across 8 cols -> 8x16 blocks;
        #             cols 1024..1029 mirror cols 0..5 to assert 0-LSB NEON vs scalar-tail parity!
        for r in range(16):
            off = r * S17
            for step in range(96):
                val = 48 + step
                x0 = step * 8
                y17_in[off + x0 : off + x0 + 8] = bytes([val]) * 8
            y17_in[off + 1024 : off + 1030] = y17_in[off : off + 6]
        # Rows 16..31: constant color patch (Y=96, Cb=-15, Cr=+15) across full row (incl. scalar tail)
        for r in range(16, 32):
            off = r * S17
            y17_in[off : off + W17] = bytes([96]) * W17
            c17_in[off : off + W17] = bytes([(-15) & 0xFF, 15]) * (W17 // 2)

        sd_17 = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\001.S5L": s5l33_vlog,
        }
        qb, g, h, _, _, key = boot_lut17(sd_17)
        try:
            key(b0=0)
            for _ in range(7):
                key(b0=K_DOWN)  # row 7 (Bayer防断层, default ON; auto-selects Std vs V-Log Strong)

            mode_stats = {}
            # Test sequence:
            #   1. Bayer ON + Standard (0x00) -> auto LUT_DITHER_STD (4x4 +-0.625 LSB)
            #   2. Bayer ON + V-Log    (0x0A) -> auto LUT_DITHER_STRONG (4x4 +-1.50 LSB)
            #   3. Bayer OFF (K_SET) + V-Log  -> LUT_DITHER_OFF (+4 exact rounding)
            for m_name, ps_byte, toggle_off in (("std", 0x00, False), ("strong", 0x0A, False), ("off", 0x0A, True)):
                g.wmem(0x08CC1864, bytes([ps_byte]))
                if toggle_off:
                    key(b0=K_SET)  # Bayer ON -> OFF
                # Reset Pass-2 dedup via thumbnail & reload pristine test frame
                run_shot(qb, g, h, w=160, hgt=120, site=VA_CDU_B, read_back=False)
                g.wmem(Y_ADDR, bytes(y17_in))
                g.wmem(C_ADDR, bytes(c17_in))
                run_shot(qb, g, h, w=W17, hgt=H17, site=VA_CDU_B, stride=S17, read_back=False)
                oy = g.rmem(Y_ADDR, 32 * S17)
                oc = g.rmem(C_ADDR, 32 * S17)

                # 1. 0-LSB NEON vs scalar-tail parity (cols 0..5 vs 1024..1029) across ALL 32 test rows!
                for r in range(32):
                    off = r * S17
                    assert oy[off + 1024 : off + 1030] == oy[off : off + 6], (
                        f"Mode {m_name} row {r} Y NEON/scalar tail mismatch!"
                    )
                    assert oc[off + 1024 : off + 1030] == oc[off : off + 6], (
                        f"Mode {m_name} row {r} C NEON/scalar tail mismatch!"
                    )

                # 2. Measure 33^3 V-Log neutral gray banding across 96 steps (Y=48..143)
                zero_d = 0
                lvls = set()
                for step in range(96):
                    x0 = step * 8
                    tile = [oy[r * S17 + x0 + c] for r in range(4) for c in range(4)]
                    if min(tile) == max(tile):
                        zero_d += 1
                    lvls.update(tile)
                slvls = sorted(lvls)
                max_gap = max(b - a for a, b in zip(slvls, slvls[1:]))

                # 3. Verify 2D horizontal chroma dithering across adjacent 4:2:2 chroma pairs on row 16..19
                c_horiz_span = max(
                    len({oc[r * S17 + x] for x in (0, 2, 4, 6)})
                    for r in range(16, 20)
                )
                mode_stats[m_name] = (zero_d, len(slvls), max_gap, c_horiz_span)

            off_zd, off_dist, off_gap, _ = mode_stats["off"]
            std_zd, std_dist, std_gap, std_ch = mode_stats["std"]
            str_zd, str_dist, str_gap, str_ch = mode_stats["strong"]
            assert off_zd == 96 and off_gap >= 2, f"OFF baseline unexpected: {mode_stats['off']}"
            assert std_zd == 0 and std_dist >= off_dist + 40, f"STD 4x4 still collapsing: {mode_stats['std']} vs {mode_stats['off']}"
            assert str_zd == 0 and str_gap == 1 and str_dist >= std_dist, f"STRONG V-Log failed gap=1: {mode_stats['strong']}"
            assert std_ch >= 2 and str_ch >= 2, f"NV16 horizontal 2D chroma Bayer missing! std={std_ch}, str={str_ch}"
            print(
                f"[PASS] QEMU Test 17 (Issue #102 33^3 V-Log 4x4 Bayer + 2D Chroma + NEON/Scalar Parity): "
                f"OFF(zeroD={off_zd}/96, lvls={off_dist}, gap={off_gap}) -> "
                f"STD(zeroD={std_zd}/96, lvls={std_dist}, gap={std_gap}, c2D={std_ch}) -> "
                f"STRONG(zeroD={str_zd}/96, lvls={str_dist}, gap={str_gap}, c2D={str_ch})!"
            )
        finally:
            qb.__exit__(None, None, None)

        # --- Scenario 18: Picker series headers & fold state (CENTER toggles, remembered per session) ---
        sd_fold = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\001.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "Fuji A"),
            "A:\\LUT\\002.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_teal_orange, "Fuji B"),
            "A:\\LUT\\003.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_fuji_nc, "Kodak C"),
            "A:\\LUT\\004.S5L": bake_s5l.bake_s5l_bytes(bake_s5l.preset_bw_trix, "Solo"),
        }
        qb, g, h, c, canvas, key = boot_lut17(sd_fold)
        try:
            def fold_tick(b0: int = 0, b1: int = 0) -> int:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                struct.pack_into("<I", pkt, 0x14, b1)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                return rv

            def fold_active_title() -> str:
                E_APP1, E_HDR, E_CUR, E_TAG = 0x0E010000, 0x0E011000, 0x0E011100, 0x0E011200
                g.wmem(E_APP1, b"\x00" * 0x280)
                g.wmem(E_HDR, struct.pack("<III", 0, E_APP1, 0))
                g.wmem(E_CUR, struct.pack("<6I", 0, 0, 0, 0, 0, 0x200))
                g.wmem(E_TAG, struct.pack("<HHIII", 0x0131, 2, 0, 0, 0x078B25D9))
                _, rc_ex = vq.run_thumb(g, VA_PB3_EXIF_SW_FN, RET_TRAP, {RET_TRAP}, h,
                                        r0=E_HDR, r1=0x20, r2=E_CUR, r3=E_TAG, lr=RET_TRAP)
                assert rc_ex == 0
                _, _, cnt_ex, _ = struct.unpack("<HHII", g.rmem(E_APP1 + 0x20, 12))
                txt = g.rmem(E_APP1 + 0x200, cnt_ex).decode("ascii", errors="replace").rstrip("\x00")
                parts = txt.split(" | ")
                return parts[1].strip() if len(parts) > 1 else ""

            def fold_dial(b1: int) -> None:
                assert fold_tick(b1=b1) == 1, "Dial not consumed by the LUT picker"
                fold_tick(b0=0)

            # Leave the control panel and enter Live View shooting.
            assert fold_tick(b0=0x00000100) == 0
            fold_tick(b0=0)
            g.wmem(0x08A9288C, struct.pack("<H", 0x1001))
            g.wmem(0x08AA1110, struct.pack("<I", 1))
            g.wmem(0x08AA1120, struct.pack("<I", 0))
            g.wmem(0x08A928B4, struct.pack("<I", 1))
            g.wmem(0x08AA0F96, struct.pack("<B", 1))
            g.wmem(0x08AA0FF8, struct.pack("<I", 0))
            g.wmem(0x08AA0CA7, struct.pack("<B", 1))
            g.wmem(0x08CC1864, b"\x00")
            assert fold_active_title() == "Fuji A", f"Unexpected start LUT {fold_active_title()!r}"

            # Open the picker: cursor anchors on the active LUT (Fuji A); series start expanded.
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x02)  # Fuji A -> Fuji B (same series, applies immediately)
            assert fold_active_title() == "Fuji B", f"Fuji B not selected: {fold_active_title()!r}"
            fold_dial(0x02)  # Fuji B -> "Kodak" series header (cursor only, no LUT change)
            assert fold_active_title() == "Fuji B", "Resting on a series header changed the active LUT!"
            assert fold_tick(b0=K_SET) == 1, "SET on series header was not consumed"
            fold_tick(b0=0)
            assert fold_active_title() == "Fuji B", "Folding a series changed the active LUT!"
            # Kodak is collapsed: next stop is the "Solo" header, then the Solo LUT.
            fold_dial(0x02)
            assert fold_active_title() == "Fuji B", "Folded Kodak series leaked its LUT into navigation!"
            fold_dial(0x02)
            assert fold_active_title() == "Solo", f"Expected Solo after Kodak header, got {fold_active_title()!r}"

            # Close + reopen: fold state is remembered for the session.
            assert fold_tick(b0=0x00000100) == 0, "Half-shutter did not collapse the picker"
            fold_tick(b0=0)
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            assert fold_active_title() == "Solo"
            fold_dial(0x01)  # Solo -> Solo series header
            assert fold_active_title() == "Solo"
            fold_dial(0x01)  # Solo header -> Kodak header (still folded; Kodak C is skipped)
            assert fold_active_title() == "Solo", "Fold state was lost when the picker reopened!"
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)
            assert fold_active_title() == "Solo"
            fold_dial(0x02)  # expand Kodak -> Kodak C applies
            assert fold_active_title() == "Kodak C", f"Expected Kodak C after expand, got {fold_active_title()!r}"
            # SET on a LUT row still closes the picker (existing confirm/close behavior).
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)
            assert fold_active_title() == "Kodak C"

            # --- Menu switches: item 20 "系列默认展开" / item 21 "记住折叠状态" ---
            # Move the active LUT to Fuji A (not the last member of its series), so the next
            # DIAL_R step distinguishes an expanded series from a collapsed one.
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x01)  # Kodak C -> Kodak series header
            fold_dial(0x01)  # Kodak header -> Fuji B (applies)
            fold_dial(0x01)  # Fuji B -> Fuji A (applies)
            assert fold_active_title() == "Fuji A"
            assert fold_tick(b0=0x00000100) == 0
            fold_tick(b0=0)

            def open_menu() -> None:
                vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
                fold_tick(b0=0)

            def leave_menu_to_lv() -> None:
                assert fold_tick(b0=0x00000100) == 0
                fold_tick(b0=0)

            # Switch "系列默认展开" OFF: every series starts collapsed on the next open.
            open_menu()
            for _ in range(12):
                assert fold_tick(b0=K_DOWN) == 1
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)
            leave_menu_to_lv()
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x02)  # Fuji header -> Kodak header (not Fuji B: Fuji is collapsed)
            assert fold_active_title() == "Fuji A", \
                "系列默认展开=关 did not collapse every series on picker open!"
            assert fold_tick(b0=0x00000100) == 0
            fold_tick(b0=0)

            # Turn "系列默认展开" back ON, then switch "记住折叠状态" OFF.
            open_menu()
            for _ in range(12):
                assert fold_tick(b0=K_DOWN) == 1
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)
            assert fold_tick(b0=K_DOWN) == 1
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)
            leave_menu_to_lv()

            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x02)  # Fuji A -> Fuji B (applies; expanded default restored)
            assert fold_active_title() == "Fuji B"
            fold_dial(0x02)  # Fuji B -> Kodak header
            assert fold_tick(b0=K_SET) == 1  # fold Kodak
            fold_tick(b0=0)
            assert fold_active_title() == "Fuji B"
            assert fold_tick(b0=0x00000100) == 0
            fold_tick(b0=0)
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x02)  # anchor Fuji B -> Kodak header
            assert fold_active_title() == "Fuji B"
            fold_dial(0x02)  # Kodak header -> Kodak C applies (Kodak was reset to expanded)
            assert fold_active_title() == "Kodak C", \
                "记住折叠状态=关 did not reset fold state when the picker reopened!"
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)

            # Switch "无系列LUT平铺" (item 22) ON: "Solo" (no space in its title) has no series
            # header and is listed flat, so one DIAL_R from Kodak C now applies Solo directly.
            open_menu()
            for _ in range(14):
                assert fold_tick(b0=K_DOWN) == 1
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)
            leave_menu_to_lv()
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x02)
            assert fold_active_title() == "Solo", \
                "无系列LUT平铺=开 did not flatten the no-series Solo LUT!"
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)

            # Switch "单系列展开" (item 23) ON: expanding a series collapses the previously open one.
            open_menu()
            for _ in range(15):
                assert fold_tick(b0=K_DOWN) == 1
            assert fold_tick(b0=K_SET) == 1
            fold_tick(b0=0)
            leave_menu_to_lv()
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x01)  # Solo -> Kodak C (applies)
            assert fold_active_title() == "Kodak C"
            fold_dial(0x01)  # Kodak C -> Kodak header
            assert fold_active_title() == "Kodak C"
            assert fold_tick(b0=K_SET) == 1  # fold Kodak
            fold_tick(b0=0)
            fold_dial(0x01)  # Fuji B applies
            assert fold_active_title() == "Fuji B"
            fold_dial(0x01)  # Fuji A applies
            assert fold_active_title() == "Fuji A"
            fold_dial(0x01)  # G Fuji header
            assert fold_tick(b0=K_SET) == 1  # fold Fuji
            fold_tick(b0=0)
            assert fold_tick(b0=K_SET) == 1  # expand Fuji
            fold_tick(b0=0)
            fold_dial(0x02)  # Fuji A applies
            assert fold_active_title() == "Fuji A"
            fold_dial(0x02)  # Fuji B applies
            assert fold_active_title() == "Fuji B"
            fold_dial(0x02)  # G Kodak header
            assert fold_active_title() == "Fuji B"
            assert fold_tick(b0=K_SET) == 1  # expand Kodak -> Fuji auto-collapses
            fold_tick(b0=0)
            fold_dial(0x02)  # Kodak C applies
            assert fold_active_title() == "Kodak C"
            fold_dial(0x01)  # G Kodak header
            fold_dial(0x01)  # G Fuji header (Fuji collapsed)
            assert fold_active_title() == "Kodak C"
            fold_dial(0x02)  # G Fuji -> G Kodak (not Fuji A: Fuji was auto-collapsed)
            assert fold_active_title() == "Kodak C", \
                "单系列展开=开 did not auto-collapse the previously expanded series!"
            assert fold_tick(b0=0x00000100) == 0
            fold_tick(b0=0)

            # Preview capture: Fuji expanded, Kodak collapsed, no-series Solo flat and selected.
            assert fold_tick(b0=0x00200000) == 1
            fold_tick(b0=0)
            fold_dial(0x01)  # Kodak C -> G Kodak header
            assert fold_tick(b0=K_SET) == 1  # fold Kodak
            fold_tick(b0=0)
            fold_dial(0x02)  # G Kodak -> Solo (flat LUT) applies
            assert fold_active_title() == "Solo"
            canvas.fb[:, :, :3] = 0.0
            canvas.fb[:, :, 3] = 1.0
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_picker_fold.png")
            assert fold_tick(b0=K_SET) == 1  # SET on a LUT row closes the picker
            fold_tick(b0=0)
            print("[PASS] QEMU Test 18 (LUT picker series headers: CENTER folds/expands, headers do not "
                  "change the applied LUT, fold state remembered across reopen; menu switches "
                  "系列默认展开 / 记住折叠状态 / 无系列LUT平铺 / 单系列展开) -> out/lut17_picker_fold.png")
        finally:
            qb.__exit__(None, None, None)

        # Save side-by-side comparison PNG (Original | 100% TealOrange 17^3+Bayer | 50% Strength)
        im_orig = nv16_to_pil(orig_y, orig_c, W, H, scale=2)
        im_100  = nv16_to_pil(to100_y, to100_c, W, H, scale=2)
        im_50   = nv16_to_pil(to50_y, to50_c, W, H, scale=2)
        cmp = Image.new("RGB", (im_orig.width * 3 + 16, im_orig.height), (16, 16, 16))
        cmp.paste(im_orig, (0, 0))
        cmp.paste(im_100, (im_orig.width + 8, 0))
        cmp.paste(im_50, (im_orig.width * 2 + 16, 0))
        cmp_path = DEVKIT_ROOT / "out" / "lut17_qemu_compare.png"
        cmp.save(cmp_path)
        print(f"[DONE] All 18/18 lut17.s5p Cortex-A7 QEMU tests PASSED in {time.perf_counter() - t0:.2f}s -> {cmp_path} & {st_sheet_path}")


if __name__ == "__main__":
    main()
