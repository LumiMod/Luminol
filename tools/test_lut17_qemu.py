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
from pathlib import Path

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
        def boot_lut17(custom_sd: dict[str, bytes] | None = None,
                       extra_loads: tuple[tuple[Path, int], ...] = ()):
            qb = vq.QemuBox(qemu_bin, "3G", [*loads, *extra_loads], td_path / f"run_{time.time_ns()}")
            qb.__enter__()
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)
            vg = vq.OpenVGCanvas(960, 640)
            h, c, canvas = vq.make_hle(sd if custom_sd is None else custom_sd, vg)
            # HLE stub for 0x068243C0 (cdu_jpeg_enc_start): simply returns 0x12C (CDU OK)
            def cdu_enc_stub(gg: vq.GDB) -> None:
                gg.wreg(0, 0x12C)
                gg.wreg(15, gg.rreg(14) & ~1)
            h[VA_CDU_ENC] = cdu_enc_stub
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)
            # Seed verified DC-S5 live camera clock RAM struct (2026-01-19 21:34:00)
            g.wmem(ADDR_LIVE_CLOCK, struct.pack("<HBBBBB", 2026, 1, 19, 21, 34, 0))
            # Trigger Stage-1 boot via soft key
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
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
                f"[PASS] QEMU Test 2 (Site B 0x06890D38 17^3 TealOrange 100% + 2x2 Bayer, 1600x720 in {dt_shot:.2f}s): "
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

        # --- Scenario 4: Corrupt CRC32 Reject + B:\ Fallback B&W (NV12 4:2:0!) + Manual LUT17.LOG + Atomic Shutdown ---
        qb, g, h, c, _, key = boot_lut17()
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

            # Verify eglSwapBuffers/format_status does ZERO SD I/O (no auto-flush during GPU render!)
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert "A:\\LUT17.LOG" not in sd, "LUT17.LOG must NOT be written inside eglSwapBuffers!"
            # Navigate DOWN x9 (from row 1 -> row 10: 导出诊断日志) and press SET -> writes A:\LUT17.LOG cleanly!
            for _ in range(9): key(b0=K_DOWN)
            key(b0=K_SET)
            assert "A:\\LUT17.LOG" in sd, f"Manual export LUT17.LOG failed! files={list(sd.keys())}"
            log_txt = sd["A:\\LUT17.LOG"].decode("utf-8", errors="replace")
            assert "baked=1" in log_txt and "DAG=1/0" in log_txt and f"{W}x{H}" in log_txt, f"Unexpected LUT17.LOG:\n{log_txt}"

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
            print(f"[PASS] QEMU Test 4 (CRC32 Reject + B:\\ NV12 B&W max_chroma={max_bw_chroma} + Manual LUT17.LOG + Atomic Restore A/B/DAG2/LV3/EXIF): 100% PASS!")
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

            sd["A:\\LUT\\008.VLT"] = make_vlt33_ordered_bytes(bake_s5l.preset_fuji_nc)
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

        # --- Scenario 13: Fn2 quick LUT through the actual heartbeat and physical dial path ---
        quick_sd = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bin.read_bytes(),
            "A:\\LUT\\S5L.TXT": b"001.S5L\n002.S5L\n003.S5L\n004.S5L\n",
            "A:\\LUT\\001.S5L": s5l_id,
            "A:\\LUT\\002.S5L": s5l_to,
            "A:\\LUT\\003.S5L": s5l_nc,
            "A:\\LUT\\004.S5L": bytes(s5l_bad),
        }
        # Use a pristine buffer per shot so the same-address CDU retry cache
        # can't mistake a rewound input for a previously processed frame.
        preview_y, preview_c = 0x10400000, 0x10600000
        commit_y, commit_c = 0x10800000, 0x10A00000
        released_y, released_c = 0x10C00000, 0x10E00000
        qb, g, h, _, canvas, key = boot_lut17(quick_sd, (
            (y_in_path, preview_y), (c_in_path, preview_c),
            (y_in_path, released_y), (c_in_path, released_c),
        ))
        try:
            fn2_addr = 0x08AA82C2
            shutter_addr = 0x08AA819C
            suppress_addr = 0x08AA45B5
            heartbeat = 0x06475E62
            systim_addr = 0x08AB6394
            systim_ms = 1000
            stock_slot = 0x0E001200
            slot_addr = 0x08A9D47C + 4
            flash_fn2 = 0x066B1244
            stock_flash_fn2 = g.rmem(flash_fn2, 4)
            assert stock_flash_fn2 == bytes.fromhex("2de9fc41")

            g.wmem(0x08AA0CA7, b"\x01")
            g.wmem(stock_slot, struct.pack("<HH", 0xBEEF, 1))
            g.wmem(slot_addr, struct.pack("<I", stock_slot))
            g.bp(heartbeat + 4)

            def pulse(count: int = 1):
                nonlocal systim_ms
                for _ in range(count):
                    systim_ms += 10
                    g.wmem(systim_addr, struct.pack("<I", systim_ms))
                    vq.run_thumb(g, heartbeat, 0x0A002FF0, {heartbeat + 4}, h)

            def fn2_press():
                g.wmem(fn2_addr, b"\x01\x00")
                pulse()
                g.wmem(fn2_addr, b"\x00\x00")
                pulse()

            def physical(*, b0: int = 0, b1: int = 0) -> int:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                struct.pack_into("<I", pkt, 0x14, b1)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, result = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                return result

            def active_slot() -> int:
                return struct.unpack("<I", g.rmem(slot_addr, 4))[0]

            preview_bytes = bake_s5l.S5L_BEEF9_SIZE

            def expected_preview(s5l: bytes) -> bytes:
                start = bake_s5l.S5L_HEADER_SIZE
                return s5l[start:start + preview_bytes]

            q_menu, back, play, shutter_half = 0x2000, 0x80, 0x20, 0x100

            def back_press():
                assert physical(b0=back, b1=0x1000) == 1
                pulse()

            wheel_right, wheel_left = 0x08000000, 0x04000000
            key(b0=0)
            key(b0=q_menu)
            fn2_press()
            assert active_slot() == stock_slot, "Quick LUT must default to off"

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(b0=0)
            for _ in range(11):
                key(b0=K_DOWN)
            key(b0=K_SET)
            key(b0=q_menu)
            ui_addr = int(exp["g_ui_state"], 16)
            assert vq.read_ui_state(g, ui_addr)["visible"] == 0
            saved_config = {name: data for name, data in quick_sd.items() if "S5_UD_" in name}
            baseline_jpeg = run_shot(qb, g, h, site=VA_CDU_B)

            # A different Fn2 owner (e.g. the flash preview) takes precedence.
            g.wmem(flash_fn2, b"\x00\x00\x00\x00")
            fn2_press()
            assert active_slot() == stock_slot, "Quick LUT opened alongside the flash Fn2 hook"
            g.wmem(flash_fn2, stock_flash_fn2)

            fn2_press()
            assert active_slot() != stock_slot, "Fn2 failed to force LCD preview"
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_id)

            draw_fdl = h[0x072A09F0]
            text_draws = []

            def trace_fdl(g):
                text_draws.append((canvas.fdl_paths[g.rreg(1)], tuple(canvas.matrices[0x1400]), g.rreg(2)))
                draw_fdl(g)

            h[0x072A09F0] = trace_fdl

            def hud_frame():
                # Each native swap can present a different back buffer.
                canvas.fb[:, :, :] = (0.08, 0.08, 0.08, 1.0)
                text_draws.clear()
                vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                return canvas.fb.copy(), tuple(text_draws)

            def commit_count():
                return vq.read_ui_state(g, ui_addr)["total_commits"]

            pulse(6)
            before_vg = canvas.snapshot_vg_state()
            before_text = canvas.fdl_draws
            before_frame, (before_title, before_caption) = hud_frame()
            assert before_caption[0][1] == "半按/SET确认  返回取消  Q关闭LUT"
            canvas.save_png(DEVKIT_ROOT / "out" / "lut17_quick_hud_qemu.png")
            assert canvas.snapshot_vg_state() == before_vg, "Quick HUD leaked OpenVG state"
            assert canvas.fdl_draws > before_text, "Quick HUD did not render its label"

            assert physical(b1=0x02) == 0, "Top dial must retain its native role"
            before_commits = commit_count()
            assert physical(b0=wheel_right) == 1
            assert physical(b0=wheel_right) == 1
            pulse()
            assert commit_count() == before_commits, "Wheel requested a frame before publishing a LUT"
            pending_frame, _ = hud_frame()
            assert (pending_frame == before_frame).all(), "HUD changed while the LUT was still pending"
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_id), "Rapid dial moved the ISP before settling"
            pulse(4)
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_nc), "Dial did not preview the newest selection"
            assert commit_count() == before_commits + 1, "Coalesced LUT should request exactly one HUD frame"
            after_frame, (after_title, after_caption) = hud_frame()
            # Host fonts can extend past the FDL origin. Compare the caption draw itself.
            assert after_caption == before_caption, "LUT switch changed the fixed control hints"
            assert after_title[0][1] != before_title[0][1], "Published LUT title did not change"
            assert (after_frame != before_frame).any(), "Published LUT title did not change the HUD frame"

            assert physical(b0=wheel_left) == 1
            assert physical(b0=wheel_right) == 1
            pulse(6)
            assert commit_count() == before_commits + 1, "Unchanged LUT requested a HUD frame"
            during_preview = run_shot(qb, g, h, site=VA_CDU_B, y_addr=preview_y, c_addr=preview_c)
            assert during_preview == baseline_jpeg, "LUT preview changed unconfirmed JPEG"

            back_press()
            assert active_slot() == stock_slot, "Back did not restore native preview state"
            assert physical(b0=back) == 0, "Back outside the HUD did not reach the native controls"
            assert {name: data for name, data in quick_sd.items() if "S5_UD_" in name} == saved_config

            fn2_press()
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_id)
            assert physical(b0=wheel_left) == 1   # 1 wraps to corrupt slot 4
            pulse(5)
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_id), "CRC failure published a candidate"
            _, (_, failed_caption) = hud_frame()
            assert failed_caption == before_caption, "Load failure replaced the fixed control hints"
            assert physical(b0=K_SET) == 1
            pulse()
            assert {name: data for name, data in quick_sd.items() if "S5_UD_" in name} == saved_config

            assert physical(b0=wheel_left) == 1   # corrupt slot 4 -> slot 3
            pulse(5)
            assert physical(b1=0x4000) == 1  # Alternate physical Back bit
            pulse()
            assert active_slot() == stock_slot, "Alternate Back did not cancel"
            assert physical(b0=wheel_right) == 0, "Wheel remained captured after Back"

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            key(b0=0)
            for _ in range(3):
                key(b0=K_DOWN)
            key(b0=K_SET)  # Enable normal live preview, as on the camera
            key(b0=q_menu)
            saved_config = {name: data for name, data in quick_sd.items() if "S5_UD_" in name}

            fn2_press()
            assert physical(b0=wheel_right) == 1   # slot 1 -> slot 2
            g.wmem(suppress_addr, b"\x01")
            g.wmem(shutter_addr, b"\x01\x00")
            pulse()
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_id), "Legacy shutter state confirmed a LUT without a shutter key event"
            g.wmem(shutter_addr, b"\x00\x00")
            assert physical(b0=shutter_half) == 0, "Half-press did not pass through to native autofocus"
            pulse()
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_to), "Half-press did not commit the live LUT"
            assert physical(b0=wheel_right) == 0, "Half-press did not close the temporary HUD"
            assert {name: data for name, data in quick_sd.items() if "S5_UD_" in name} != saved_config

            # Simulate an AF release with no photo taken and no Live View apply hook.
            g.wmem(slot_addr, struct.pack("<I", stock_slot))
            g.wmem(0x08CC576A, b"\x00\x00\x00")
            pulse(5)
            assert active_slot() == stock_slot, "Release sync ignored native View Assist suppression"
            g.wmem(suppress_addr, b"\x00")
            pulse(5)
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_to), "Shutter release lost the confirmed live LUT"
            after_release = run_shot(qb, g, h, site=VA_CDU_B, y_addr=released_y, c_addr=released_c)
            assert after_release == (to100_y, to100_c), "Shooting after releasing the shutter lost the confirmed JPEG LUT"

            # If the native recording view is temporarily blocked at the press,
            # keep the user's request until the recording view is ready.
            fn2_press()
            assert physical(b0=wheel_left) == 1
            pulse(5)
            g.wmem(0x08AA0CA7, b"\x02")
            g.wmem(suppress_addr, b"\x01")
            assert physical(b0=shutter_half) == 0
            pulse()
            g.wmem(0x08AA0CA7, b"\x01")
            g.wmem(suppress_addr, b"\x00")
            pulse(5)
            assert physical(b0=wheel_right) == 0, "Deferred half-press did not close the HUD"
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_id), "Release dropped a deferred confirmation"
            fn2_press()
            assert physical(b0=wheel_right) == 1
            assert physical(b0=K_SET) == 1
            pulse()
        finally:
            qb.__exit__(None, None, None)

        next_shot = ((y_in_path, commit_y), (c_in_path, commit_c))
        qb, g, h, _, _, key = boot_lut17(quick_sd, next_shot)
        try:
            photo_style_addr = 0x08CC1864
            standard_style = b"\x00"
            g.wmem(photo_style_addr, standard_style)
            assert run_shot(qb, g, h, site=VA_CDU_B) == (to100_y, to100_c), "Quick selection did not persist across boot"
            g.wmem(0x08AA0CA7, b"\x01")
            g.wmem(stock_slot, struct.pack("<HH", 0xBEEF, 1))
            g.wmem(slot_addr, struct.pack("<I", stock_slot))
            g.bp(heartbeat + 4)
            key(b0=0)
            key(b0=q_menu)
            fn2_press()   # The enable setting also persisted
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_to)
            assert physical(b0=wheel_left) == 1
            pulse(5)
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_id)
            assert physical(b0=play) == 0, "Playback button did not pass through the HUD"
            back_press()
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_to), "Back lost the previous live LUT"

            fn2_press()
            assert physical(b0=wheel_left) == 1
            pulse(5)
            calls_on_q = []
            original_apply = h[VA_LV_LUT_APPLY]

            def trace_q_apply(gg: vq.GDB):
                calls_on_q.append(tuple(gg.rreg(i) for i in range(3)))
                original_apply(gg)

            h[VA_LV_LUT_APPLY] = trace_q_apply
            assert physical(b0=q_menu) == 1
            assert physical(b0=K_SET) == 1  # Queued Q takes precedence over SET
            pulse()
            assert calls_on_q == [(0, 0, 0)], "Q did not disable native view assist in one step"
            assert g.rmem(photo_style_addr, 1) == standard_style, "Q changed the stock photo style"
            assert active_slot() == stock_slot, "Q left a LUT in the native slot"
            assert physical(b0=q_menu) == 0, "Q outside the HUD did not reach the native controls"
            after_q = run_shot(qb, g, h, site=VA_CDU_B, y_addr=commit_y, c_addr=commit_c)
            assert after_q == (orig_y, orig_c), "Q left the JPEG LUT enabled"
            fn2_press()
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_to), "Fn2 forgot the committed LUT after Q"
            back_press()
            assert active_slot() == stock_slot, "Back did not restore passthrough after previewing the remembered LUT"
        finally:
            qb.__exit__(None, None, None)

        # Move the remembered file from slot 2 to slot 3 during power-off.
        quick_sd["A:\\LUT\\S5L.TXT"] = b"001.S5L\n003.S5L\n002.S5L\n004.S5L\n"
        qb, g, h, _, _, key = boot_lut17(quick_sd, next_shot)
        try:
            assert run_shot(qb, g, h, site=VA_CDU_B) == (orig_y, orig_c), "Q did not persist bypass across boot"
            g.wmem(0x08AA0CA7, b"\x01")
            g.wmem(stock_slot, struct.pack("<HH", 0xBEEF, 1))
            g.wmem(slot_addr, struct.pack("<I", stock_slot))
            g.bp(heartbeat + 4)
            key(b0=0)
            key(b0=back, b1=0x1000)
            assert vq.read_ui_state(g, ui_addr)["visible"] == 0, "Back stopped dismissing the Luminol menu"
            assert active_slot() == stock_slot, "Boot restored a disabled live LUT"
            fn2_press()
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_to), "Restart or catalog reorder changed the remembered LUT"
            assert physical(b0=K_SET) == 1
            pulse()
            assert g.rmem(active_slot(), preview_bytes) == expected_preview(s5l_to)
            reenabled = run_shot(qb, g, h, site=VA_CDU_B, y_addr=commit_y, c_addr=commit_c)
            assert reenabled == (to100_y, to100_c), "Fn2 failed to re-enable JPEG LUT after Q"

            fn2_press()
            assert physical(b0=wheel_left) == 1
            pulse(5)
            vq.run_thumb(g, core_shutdown_addr, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert active_slot() == stock_slot, "Unload left the preview installed"
            assert g.rmem(heartbeat, 4) == prog_raw[heartbeat - 0x06280000:heartbeat - 0x06280000 + 4]
            print("[PASS] QEMU Test 13 (Fn2, half-press and release, stable HUD, SET, Back, Q, recall, unload): 100% PASS!")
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
        print(f"[DONE] All 13/13 lut17.s5p Cortex-A7 QEMU tests PASSED in {time.perf_counter() - t0:.2f}s -> {cmp_path} & {st_sheet_path}")


if __name__ == "__main__":
    main()
