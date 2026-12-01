#!/usr/bin/env python3
"""PC Baker & Inspector for Lumix DC-S5 DevKit High-Precision LUT files (*.S5L, FAT32 8.3).

Container Format "S5L1" (22,660 bytes total, 32-byte aligned internal blocks):
  0x0000 .. 0x003F (   64 B) : S5LHeader
      +0x00 u32 magic   = 0x314C3553 ("S5L1")
      +0x04 u32 version = 1
      +0x08 u32 flags   = bit0(BEEF9_LV) | bit1(YCBCR17_JPG)
      +0x0C u32 crc32   = IEEE 802.3 CRC32 over bytes [0x0040 .. 0x5884)
      +0x10 char[24] title (UTF-8 / ASCII null-terminated display name)
      +0x28 u8[24]   reserved (0)
  0x0040 .. 0x0BBF ( 2944 B) : 0xBEEF 9^3 octant-mapped 6-bit RGB LUT (for Live View ISP 3D-LUT)
      +0x00 u16[2]   = {0xBEEF, 1}
      +0x04 u16[1458]= 729 octant-mapped 32-bit entries (2920 B payload + 24 B zero pad)
  0x0BC0 .. 0x5883 (19652 B) : Direct YCbCr->YCbCr 17^3 8-bit LUT (for high-precision SOOC JPEG)
      4,913 x u32 packed as (Y | (Cb << 8) | (Cr << 16)), indexed [cr_i*289 + cb_i*17 + y_i]
      Grid nodes k in 0..16 sit at min(k*16, 255); neutral chroma (128) lands exactly on node 8!

Usage examples:
  python tools/bake_s5l.py --input my_film.cube --out out/lut/001.S5L --title "Kodak 2383"
  python tools/bake_s5l.py --preset teal_orange --out out/lut/001.S5L
  python tools/bake_s5l.py --gen-samples out/lut
  python tools/bake_s5l.py --info out/lut/001.S5L
"""

from __future__ import annotations

import argparse
import math
import re
import struct
import zlib
from pathlib import Path
from typing import Callable

S5L_MAGIC = 0x314C3553  # "S5L1"
S5L_VERSION = 1
S5L_FLAG_BEEF9 = 0x01
S5L_FLAG_YCBCR17 = 0x02
S5L_FLAG_YCBCR33 = 0x04
S5L_HEADER_SIZE = 64
S5L_BEEF9_SIZE = 2944
S5L_YCBCR17_NODES = 17 * 17 * 17
S5L_YCBCR17_SIZE = S5L_YCBCR17_NODES * 4
S5L_YCBCR33_NODES = 33 * 33 * 33
S5L_YCBCR33_SIZE = S5L_YCBCR33_NODES * 4
S5L_TOTAL_SIZE = S5L_HEADER_SIZE + S5L_BEEF9_SIZE + S5L_YCBCR17_SIZE
S5L33_TOTAL_SIZE = S5L_HEADER_SIZE + S5L_BEEF9_SIZE + S5L_YCBCR33_SIZE

# Verified Panasonic DC-S5 V2.9 (MC801) 0x06E39EB4 9^3 octant slot map
# Indexed by (b*81 + g*9 + r), yields octant slot index in 0..728.
BEEF9_SLOT_OFF = (
    0, 125, 1, 126, 2, 127, 3, 128, 96, 405, 505, 406, 506, 407, 507, 408,
    508, 485, 16, 141, 17, 142, 18, 143, 19, 144, 100, 421, 521, 422, 522, 423,
    523, 424, 524, 489, 32, 157, 33, 158, 34, 159, 35, 160, 104, 437, 537, 438,
    538, 439, 539, 440, 540, 493, 48, 173, 49, 174, 50, 175, 51, 176, 108, 453,
    553, 454, 554, 455, 555, 456, 556, 497, 64, 189, 65, 190, 66, 191, 67, 192,
    116, 225, 325, 226, 326, 227, 327, 228, 328, 305, 585, 665, 586, 666, 587, 667,
    588, 668, 649, 241, 341, 242, 342, 243, 343, 244, 344, 309, 601, 681, 602, 682,
    603, 683, 604, 684, 653, 257, 357, 258, 358, 259, 359, 260, 360, 313, 617, 697,
    618, 698, 619, 699, 620, 700, 657, 273, 373, 274, 374, 275, 375, 276, 376, 317,
    633, 713, 634, 714, 635, 715, 636, 716, 661, 289, 389, 290, 390, 291, 391, 292,
    392, 321, 4, 129, 5, 130, 6, 131, 7, 132, 97, 409, 509, 410, 510, 411,
    511, 412, 512, 486, 20, 145, 21, 146, 22, 147, 23, 148, 101, 425, 525, 426,
    526, 427, 527, 428, 528, 490, 36, 161, 37, 162, 38, 163, 39, 164, 105, 441,
    541, 442, 542, 443, 543, 444, 544, 494, 52, 177, 53, 178, 54, 179, 55, 180,
    109, 457, 557, 458, 558, 459, 559, 460, 560, 498, 68, 193, 69, 194, 70, 195,
    71, 196, 117, 229, 329, 230, 330, 231, 331, 232, 332, 306, 589, 669, 590, 670,
    591, 671, 592, 672, 650, 245, 345, 246, 346, 247, 347, 248, 348, 310, 605, 685,
    606, 686, 607, 687, 608, 688, 654, 261, 361, 262, 362, 263, 363, 264, 364, 314,
    621, 701, 622, 702, 623, 703, 624, 704, 658, 277, 377, 278, 378, 279, 379, 280,
    380, 318, 637, 717, 638, 718, 639, 719, 640, 720, 662, 293, 393, 294, 394, 295,
    395, 296, 396, 322, 8, 133, 9, 134, 10, 135, 11, 136, 98, 413, 513, 414,
    514, 415, 515, 416, 516, 487, 24, 149, 25, 150, 26, 151, 27, 152, 102, 429,
    529, 430, 530, 431, 531, 432, 532, 491, 40, 165, 41, 166, 42, 167, 43, 168,
    106, 445, 545, 446, 546, 447, 547, 448, 548, 495, 56, 181, 57, 182, 58, 183,
    59, 184, 110, 461, 561, 462, 562, 463, 563, 464, 564, 499, 72, 197, 73, 198,
    74, 199, 75, 200, 118, 233, 333, 234, 334, 235, 335, 236, 336, 307, 593, 673,
    594, 674, 595, 675, 596, 676, 651, 249, 349, 250, 350, 251, 351, 252, 352, 311,
    609, 689, 610, 690, 611, 691, 612, 692, 655, 265, 365, 266, 366, 267, 367, 268,
    368, 315, 625, 705, 626, 706, 627, 707, 628, 708, 659, 281, 381, 282, 382, 283,
    383, 284, 384, 319, 641, 721, 642, 722, 643, 723, 644, 724, 663, 297, 397, 298,
    398, 299, 399, 300, 400, 323, 12, 137, 13, 138, 14, 139, 15, 140, 99, 417,
    517, 418, 518, 419, 519, 420, 520, 488, 28, 153, 29, 154, 30, 155, 31, 156,
    103, 433, 533, 434, 534, 435, 535, 436, 536, 492, 44, 169, 45, 170, 46, 171,
    47, 172, 107, 449, 549, 450, 550, 451, 551, 452, 552, 496, 60, 185, 61, 186,
    62, 187, 63, 188, 111, 465, 565, 466, 566, 467, 567, 468, 568, 500, 76, 201,
    77, 202, 78, 203, 79, 204, 119, 237, 337, 238, 338, 239, 339, 240, 340, 308,
    597, 677, 598, 678, 599, 679, 600, 680, 652, 253, 353, 254, 354, 255, 355, 256,
    356, 312, 613, 693, 614, 694, 615, 695, 616, 696, 656, 269, 369, 270, 370, 271,
    371, 272, 372, 316, 629, 709, 630, 710, 631, 711, 632, 712, 660, 285, 385, 286,
    386, 287, 387, 288, 388, 320, 645, 725, 646, 726, 647, 727, 648, 728, 664, 301,
    401, 302, 402, 303, 403, 304, 404, 324, 80, 205, 81, 206, 82, 207, 83, 208,
    120, 469, 569, 470, 570, 471, 571, 472, 572, 501, 84, 209, 85, 210, 86, 211,
    87, 212, 121, 473, 573, 474, 574, 475, 575, 476, 576, 502, 88, 213, 89, 214,
    90, 215, 91, 216, 122, 477, 577, 478, 578, 479, 579, 480, 580, 503, 92, 217,
    93, 218, 94, 219, 95, 220, 123, 481, 581, 482, 582, 483, 583, 484, 584, 504,
    112, 221, 113, 222, 114, 223, 115, 224, 124,
)
assert len(BEEF9_SLOT_OFF) == 729 and len(set(BEEF9_SLOT_OFF)) == 729


def clamp01(v: float) -> float:
    return 0.0 if v < 0.0 else (1.0 if v > 1.0 else v)


def clamp_u8(v: float) -> int:
    iv = int(round(v))
    return 0 if iv < 0 else (255 if iv > 255 else iv)


def clamp_s8(v: float) -> int:
    iv = int(round(v))
    return -128 if iv < -128 else (127 if iv > 127 else iv)


def load_cube_or_vlt(path: Path) -> tuple[int, list[tuple[float, float, float]], str]:
    """Parse Adobe .CUBE (9/17/33/65, with optional LUT_1D_SIZE) or Panasonic .VLT (17^3 0..4095)."""
    text = path.read_text(encoding="utf-8", errors="ignore")
    title = path.stem[:20]
    lut_n = 17
    lut_1d_skip = 0
    is_vlt = path.suffix.lower() == ".vlt"
    dom_min = [0.0, 0.0, 0.0]
    dom_max = [1.0, 1.0, 1.0]
    triplets: list[tuple[float, float, float]] = []

    for raw_line in text.splitlines():
        line = raw_line.lstrip("\ufeff").strip()
        if not line or line.startswith("#"):
            continue
        upper = line.upper()
        if upper.startswith("TITLE"):
            m = re.search(r'"([^"]+)"', line)
            if m:
                title = m.group(1).strip()[:20]
            continue
        if upper.startswith("VLT_"):
            is_vlt = True
            lut_n = 17
            continue
        if upper.startswith("LUT_1D_SIZE"):
            parts = line.split()
            if len(parts) >= 2:
                lut_1d_skip = int(parts[1])
            continue
        if upper.startswith("LUT_3D_SIZE") or upper.startswith("LUT_3D"):
            parts = line.split()
            if len(parts) >= 2:
                lut_n = int(parts[-1])
            continue
        if upper.startswith("DOMAIN_MIN"):
            parts = line.split()
            if len(parts) >= 4:
                dom_min = [float(parts[1]), float(parts[2]), float(parts[3])]
            continue
        if upper.startswith("DOMAIN_MAX"):
            parts = line.split()
            if len(parts) >= 4:
                dom_max = [float(parts[1]), float(parts[2]), float(parts[3])]
            continue
        if line[0] not in "0123456789.-+":
            continue
        if lut_1d_skip > 0:
            lut_1d_skip -= 1
            continue
        parts = line.split()
        if len(parts) >= 3:
            r, g, b = float(parts[0]), float(parts[1]), float(parts[2])
            if is_vlt or r > 2.0 or g > 2.0 or b > 2.0:
                is_vlt = True
                triplets.append((clamp01(r / 4095.0), clamp01(g / 4095.0), clamp01(b / 4095.0)))
            else:
                triplets.append((clamp01(r), clamp01(g), clamp01(b)))

    expected = lut_n * lut_n * lut_n
    if len(triplets) < expected:
        raise ValueError(f"{path}: expected {expected} RGB triplets for {lut_n}^3, got {len(triplets)}")
    # Note: dom_min / dom_max normalization could be applied at sampling time; standard 0..1 assumed
    _ = (dom_min, dom_max)
    return lut_n, triplets[:expected], title


def make_rgb_sampler(lut_n: int, triplets: list[tuple[float, float, float]]) -> Callable[[float, float, float], tuple[float, float, float]]:
    """High-precision floating-point tetrahedral sampler over an N^3 RGB LUT (0..1 -> 0..1)."""
    scale = float(lut_n - 1)
    n = lut_n
    n2 = n * n

    def sample(r: float, g: float, b: float) -> tuple[float, float, float]:
        rf = clamp01(r) * scale
        gf = clamp01(g) * scale
        bf = clamp01(b) * scale
        ri = min(n - 2, int(rf))
        gi = min(n - 2, int(gf))
        bi = min(n - 2, int(bf))
        dr, dg, db = rf - ri, gf - gi, bf - bi

        base = bi * n2 + gi * n + ri
        c0 = triplets[base]
        c7 = triplets[base + n2 + n + 1]
        if dr >= dg:
            if dg >= db:
                c1, c2 = triplets[base + 1], triplets[base + n + 1]
                w1, w2, w3 = dr, dg, db
            elif dr >= db:
                c1, c2 = triplets[base + 1], triplets[base + n2 + 1]
                w1, w2, w3 = dr, db, dg
            else:
                c1, c2 = triplets[base + n2], triplets[base + n2 + 1]
                w1, w2, w3 = db, dr, dg
        else:
            if db > dg:
                c1, c2 = triplets[base + n2], triplets[base + n2 + n]
                w1, w2, w3 = db, dg, dr
            elif db > dr:
                c1, c2 = triplets[base + n], triplets[base + n2 + n]
                w1, w2, w3 = dg, db, dr
            else:
                c1, c2 = triplets[base + n], triplets[base + n + 1]
                w1, w2, w3 = dg, dr, db

        ro = c0[0] + (c1[0] - c0[0]) * w1 + (c2[0] - c1[0]) * w2 + (c7[0] - c2[0]) * w3
        go = c0[1] + (c1[1] - c0[1]) * w1 + (c2[1] - c1[1]) * w2 + (c7[1] - c2[1]) * w3
        bo = c0[2] + (c1[2] - c0[2]) * w1 + (c2[2] - c1[2]) * w2 + (c7[2] - c2[2]) * w3
        return clamp01(ro), clamp01(go), clamp01(bo)

    return sample


# --- Built-in calibrated photographic presets (for instant testing without external .CUBE files) ---

def _scurve(x: float, strength: float) -> float:
    s = 0.5 - 0.5 * math.cos(math.pi * clamp01(x))
    return clamp01(x + (s - x) * strength)


def preset_identity(r: float, g: float, b: float) -> tuple[float, float, float]:
    return r, g, b


def preset_film_scurve(r: float, g: float, b: float) -> tuple[float, float, float]:
    # Gentle lifted black (fade), filmic S-curve, subtle warm highlights + cool shadows
    luma = 0.299 * r + 0.587 * g + 0.114 * b
    ro = 0.03 + 0.96 * _scurve(r, 0.42)
    go = 0.03 + 0.96 * _scurve(g, 0.40)
    bo = 0.04 + 0.94 * _scurve(b, 0.38)
    # Warm highlights / cool shadows split tone
    hi = max(0.0, (luma - 0.55) * 1.4)
    sh = max(0.0, (0.45 - luma) * 1.2)
    ro = clamp01(ro + 0.035 * hi - 0.020 * sh)
    go = clamp01(go + 0.012 * hi)
    bo = clamp01(bo - 0.030 * hi + 0.035 * sh)
    return ro, go, bo


def preset_teal_orange(r: float, g: float, b: float) -> tuple[float, float, float]:
    # Classic Cinema Teal & Orange (very distinctive for quick visual confirmation!)
    luma = 0.299 * r + 0.587 * g + 0.114 * b
    ro = _scurve(r, 0.35)
    go = _scurve(g, 0.32)
    bo = _scurve(b, 0.30)
    # Push shadows toward teal (-R, +G/2, +B), mid-highs toward warm orange (+R, +G/3, -B)
    sh = clamp01(1.0 - luma * 1.8)
    hi = clamp01((luma - 0.35) * 1.5)
    ro = clamp01(ro - 0.08 * sh + 0.10 * hi)
    go = clamp01(go + 0.03 * sh + 0.03 * hi)
    bo = clamp01(bo + 0.11 * sh - 0.11 * hi)
    return ro, go, bo


def preset_fuji_nc(r: float, g: float, b: float) -> tuple[float, float, float]:
    # Classic Negative-inspired: deep rich contrast, muted cool-shifted greens, rich crimson/amber reds
    luma = 0.299 * r + 0.587 * g + 0.114 * b
    ro = 0.02 + 0.97 * _scurve(r, 0.50)
    go = 0.02 + 0.96 * _scurve(g, 0.48)
    bo = 0.03 + 0.94 * _scurve(b, 0.45)
    # Cross-channel film matrix (subtle)
    rm = clamp01(1.06 * ro - 0.04 * go - 0.02 * bo)
    gm = clamp01(-0.02 * ro + 0.98 * go + 0.04 * bo)
    bm = clamp01(-0.03 * ro + 0.05 * go + 0.96 * bo)
    # Slight cyan tint in darks, warm skin glow in upper mids
    sh = clamp01(1.0 - luma * 2.2)
    rm = clamp01(rm - 0.03 * sh)
    bm = clamp01(bm + 0.04 * sh)
    return rm, gm, bm


def preset_bw_trix(r: float, g: float, b: float) -> tuple[float, float, float]:
    # Classic Panchromatic High-Contrast B&W (slight red-filter sky darkening)
    y = clamp01(0.36 * r + 0.56 * g + 0.08 * b)
    y = _scurve(y, 0.60)
    return y, y, y


PRESETS: dict[str, tuple[str, Callable[[float, float, float], tuple[float, float, float]]]] = {
    "identity": ("Identity", preset_identity),
    "film_scurve": ("Film S-Curve", preset_film_scurve),
    "teal_orange": ("Cinema TealOrange", preset_teal_orange),
    "fuji_nc": ("Classic Neg", preset_fuji_nc),
    "bw_trix": ("Tri-X B&W", preset_bw_trix),
}


def bake_s5l_bytes(
    rgb_fn: Callable[[float, float, float], tuple[float, float, float]],
    title: str,
    grid_size: int = 17,
) -> bytes:
    """Bake both 0xBEEF 9^3 (ISP Live View) and Direct-YCbCr 17^3 or 33^3 (SOOC JPEG) into an S5L1 container."""
    if grid_size not in (17, 33):
        raise ValueError(f"Unsupported S5L grid_size={grid_size} (must be 17 or 33)")

    # 1. Bake 0xBEEF 9^3 octant block (2,944 B)
    beef_words = [0] * (S5L_BEEF9_SIZE // 2)
    beef_words[0] = 0xBEEF
    beef_words[1] = 1
    for b in range(9):
        bf = b / 8.0
        for g in range(9):
            gf = g / 8.0
            for r in range(9):
                rf = r / 8.0
                ro, go, bo = rgb_fn(rf, gf, bf)
                r6 = max(0, min(63, int(round(clamp01(ro) * 63.0))))
                g6 = max(0, min(63, int(round(clamp01(go) * 63.0))))
                b6 = max(0, min(63, int(round(clamp01(bo) * 63.0))))
                slot = BEEF9_SLOT_OFF[b * 81 + g * 9 + r]
                w0 = (r6 & 0x3F) | ((b6 & 0x3F) << 6) | ((g6 & 0x0F) << 12)
                w1 = (g6 >> 4) & 0x03
                beef_words[2 + slot * 2] = w0
                beef_words[2 + slot * 2 + 1] = w1
    beef_block = struct.pack(f"<{len(beef_words)}H", *beef_words)
    assert len(beef_block) == S5L_BEEF9_SIZE

    # 2. Bake Direct-YCbCr N^3 table (17^3 = 19,652 B or 33^3 = 143,748 B) in full float64 precision!
    # BT.601 Full-Range (matches Panasonic JPEG NV16 pipeline).
    # Grid nodes sit at min(k * step, 255) where step = 16 (17^3) or 8 (33^3); neutral 128 lands on exact node!
    step = 16 if grid_size == 17 else 8
    ycbcr_entries: list[int] = []
    for cr_i in range(grid_size):
        cr = min(cr_i * step, 255) - 128.0
        for cb_i in range(grid_size):
            cb = min(cb_i * step, 255) - 128.0
            for y_i in range(grid_size):
                y = float(min(y_i * step, 255))
                r = (y + 1.402 * cr) / 255.0
                g = (y - 0.344136 * cb - 0.714136 * cr) / 255.0
                b = (y + 1.772 * cb) / 255.0
                ro, go, bo = rgb_fn(clamp01(r), clamp01(g), clamp01(b))
                r255, g255, b255 = clamp01(ro) * 255.0, clamp01(go) * 255.0, clamp01(bo) * 255.0
                yo = clamp_u8(0.299 * r255 + 0.587 * g255 + 0.114 * b255)
                cbo = clamp_s8(-0.168736 * r255 - 0.331264 * g255 + 0.5 * b255) + 128
                cro = clamp_s8(0.5 * r255 - 0.418688 * g255 - 0.081312 * b255) + 128
                ycbcr_entries.append((yo & 0xFF) | ((cbo & 0xFF) << 8) | ((cro & 0xFF) << 16))
    expected_nodes = grid_size ** 3
    assert len(ycbcr_entries) == expected_nodes
    ycbcr_block = struct.pack(f"<{expected_nodes}I", *ycbcr_entries)

    body = beef_block + ycbcr_block
    crc = zlib.crc32(body) & 0xFFFFFFFF
    title_bytes = title.encode("utf-8")[:23]
    title_padded = title_bytes + b"\x00" * (24 - len(title_bytes))
    ycbcr_flag = S5L_FLAG_YCBCR17 if grid_size == 17 else S5L_FLAG_YCBCR33
    hdr = struct.pack(
        "<4I24s24s",
        S5L_MAGIC,
        S5L_VERSION,
        S5L_FLAG_BEEF9 | ycbcr_flag,
        crc,
        title_padded,
        b"\x00" * 24,
    )
    assert len(hdr) == S5L_HEADER_SIZE
    data = hdr + body
    expected_total = S5L_TOTAL_SIZE if grid_size == 17 else S5L33_TOTAL_SIZE
    assert len(data) == expected_total
    return data


def verify_83_path(p: Path) -> None:
    stem, ext = p.stem, p.suffix.lstrip(".")
    if len(stem) == 0 or len(stem) > 8 or len(ext) > 3 or not all(c.isalnum() or c in "_-" for c in stem + ext):
        print(
            f"[WARN] Output filename '{p.name}' violates Panasonic FAT32 8.3 (<=8 base, <=3 ext)! "
            f"Use e.g. '001.S5L' for <=32GB FAT32 SDHC cards."
        )


# ============================================================================
# 一键登记模式（--register）：Folder 源文件 -> 编号 S5L，自动去重、维护
# BASE.TXT（基准照片格调）与「s5L名称对照.TXT」对照文档（同时充当登记表）。
# ============================================================================
REG_DOC_NAME = "s5L名称对照.TXT"
BASE_TXT_NAME = "BASE.TXT"
MANIFEST_NAME = "S5L.TXT"
STYLE_NAMES = {1: "标准", 2: "VLOG", 3: "新经典"}


def s5l_title(path: Path) -> str | None:
    """读取 S5L 头里的标题（magic 不匹配返回 None）。"""
    try:
        with path.open("rb") as f:
            hdr = f.read(40)
    except OSError:
        return None
    if len(hdr) < 40:
        return None
    magic, _ver, _flags, _crc, title_b = struct.unpack_from("<4I24s", hdr, 0)
    if magic != S5L_MAGIC:
        return None
    return title_b.split(b"\x00", 1)[0].decode("utf-8", errors="replace")


def list_sources(folder: Path) -> list[Path]:
    return sorted(
        p for p in folder.iterdir()
        if p.is_file() and p.suffix.lower() in (".cube", ".vlt")
    )


def parse_registry(doc: Path) -> dict[str, str]:
    """解析对照表：源文件名(小写) -> S5L 文件名。"""
    reg: dict[str, str] = {}
    if not doc.exists():
        return reg
    for line in doc.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) < 2:
            continue
        s5l, src = parts[0].strip(), parts[1].strip()
        if s5l and src:
            # 以“文件名主干”为键：繁花白天.cube 与 繁花白天.vlt 视为同一个 LUT
            reg[Path(src).stem.strip().lower()] = s5l
    return reg


def bootstrap_registry(folder: Path, out_dir: Path) -> dict[str, str]:
    """对照表缺失时，用已有 S5L 的标题反查 Folder 里的源文件。"""
    stems = {p.stem.strip().lower() for p in list_sources(folder)}
    reg: dict[str, str] = {}
    # 倒序遍历：编号小的先登记、编号大的重复文件不覆盖（保留原始编号）
    for p in sorted(out_dir.glob("*.S5L"), reverse=True):
        title = s5l_title(p)
        if not title:
            continue
        key = title.strip().lower()
        if key in stems:
            reg[key] = p.name
    return reg


def read_base_styles(base_path: Path) -> dict[str, int]:
    styles: dict[str, int] = {}
    if not base_path.exists():
        return styles
    for line in base_path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        if "=" not in line:
            continue
        key, val = line.split("=", 1)
        name = key.split(":", 1)[-1].strip().upper()
        try:
            styles[name] = int(val.strip())
        except ValueError:
            continue
    return styles


def write_registry_doc(doc: Path, folder: Path, out_dir: Path, reg: dict[str, str]) -> None:
    """写出对照文档（按 S5L 编号排序），并附基准格调列。"""
    styles = read_base_styles(out_dir / BASE_TXT_NAME)
    lines = [
        "# Luminol LUT 对照表（S5L <-> Folder 源文件），由一键转换脚本自动维护\n",
        "# 请勿手工删改；新增 LUT 请放进 Folder 后重新运行脚本\n",
        "# S5L编号\t源文件\t基准格调\n",
    ]
    sources = list_sources(folder)
    for stem_l, s5l in sorted(reg.items(), key=lambda kv: kv[1]):
        # 还原源文件原始名称（同一主干的 .cube 优先于 .vlt）
        cands = sorted(p for p in sources if p.stem.strip().lower() == stem_l)
        real = (cands[0].name if cands else stem_l)
        st = styles.get(s5l.upper(), 0)
        lines.append(f"{s5l}\t{real}\t{STYLE_NAMES.get(st, '未设置')}\n")
    doc.write_text("".join(lines), encoding="utf-8")


def _exists_ci(out_dir: Path, name: str) -> bool:
    """大小写不敏感地判断 S5L 文件是否存在（BASE.TXT 里可能是大写）。"""
    return out_dir.joinpath(name).exists() or out_dir.joinpath(name.upper()).exists()


def prune_base(base_path: Path, out_dir: Path) -> int:
    """清理 BASE.TXT 中指向已删除 S5L 的 A: 行，返回删除条数。"""
    if not base_path.exists():
        return 0
    kept: list[str] = []
    removed = 0
    for line in base_path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        s = line.strip()
        if s.upper().startswith("A:") and "=" in s:
            name = s[2:].split("=", 1)[0].strip()
            if name and not _exists_ci(out_dir, name):
                removed += 1
                continue
        kept.append(line)
    if removed:
        base_path.write_text(("\n".join(kept) + "\n") if kept else "", encoding="utf-8")
    return removed


def write_manifest(out_dir: Path) -> None:
    """重建 S5L.TXT：以磁盘上实际存在的编号 S5L 为准（含未登记的孤儿文件）。"""
    names = sorted(p.name for p in out_dir.glob("*.S5L") if p.stem.isdigit())
    out_dir.joinpath(MANIFEST_NAME).write_text(
        "# Lumix DC-S5 LUT Manifest (FAT32 8.3)\n" + "".join(f"{n}\n" for n in names),
        encoding="ascii", errors="replace",
    )


def next_s5l_index(out_dir: Path) -> int:
    mx = 0
    for p in out_dir.glob("*.S5L"):
        if p.stem.isdigit():
            mx = max(mx, int(p.stem))
    return mx + 1


def register_stage(folder: Path, out_dir: Path, stage: str) -> int:
    doc = out_dir / REG_DOC_NAME
    reg = parse_registry(doc)
    boot = False
    if not reg:
        reg = bootstrap_registry(folder, out_dir)
        boot = True
    # 清理已不存在的 S5L 记录
    reg = {k: v for k, v in reg.items() if (out_dir / v).exists()}
    sources = list_sources(folder)
    pending_by_stem: dict[str, Path] = {}
    for p in sources:
        key = p.stem.strip().lower()
        if key not in reg and key not in pending_by_stem:
            pending_by_stem[key] = p
    pending = list(pending_by_stem.values())

    if stage == "scan":
        print(f"[扫描] Folder 源文件 {len(sources)} 个，已登记 {len(reg)} 个，待转换 {len(pending)} 个")
        # 同名不同格式（.cube/.vlt）：按文件名主干去重，只取第一个转换
        groups: dict[str, list[str]] = {}
        for p in sources:
            groups.setdefault(p.stem.strip().lower(), []).append(p.name)
        dups = {k: v for k, v in groups.items() if len(v) > 1}
        print(f"[扫描] 同名不同格式文件 {len(dups)} 组（每组只转换一次，取列表第一个）")
        for names in sorted(dups.values()):
            print("  " + " / ".join(names))
        if boot:
            print("[扫描] 未找到对照表，已根据现有 S5L 标题自动重建登记表")
        for p in pending[:20]:
            print(f"  待转换: {p.name}")
        if len(pending) > 20:
            print(f"  ... 其余 {len(pending) - 20} 个")
        return 0

    if stage == "convert":
        if not pending:
            print("[转换] 没有新增 LUT，无需转换")
        idx = next_s5l_index(out_dir)
        ok = fail = 0
        for src in pending:
            try:
                lut_n, triplets, parsed_title = load_cube_or_vlt(src)
                rgb_fn = make_rgb_sampler(lut_n, triplets)
                title = (src.stem or parsed_title).encode("utf-8")[:23].decode("utf-8", "ignore")
                fname = f"{idx:03d}.S5L"
                (out_dir / fname).write_bytes(bake_s5l_bytes(rgb_fn, title, grid_size=33))
                reg[src.stem.strip().lower()] = fname
                print(f"[转换] {src.name} ({lut_n}^3) -> {fname} ({title})")
                idx += 1
                ok += 1
            except Exception as exc:  # 单个文件失败不影响其余转换
                print(f"[失败] {src.name}: {exc}")
                fail += 1
        write_registry_doc(doc, folder, out_dir, reg)
        write_manifest(out_dir)
        pruned = prune_base(out_dir / BASE_TXT_NAME, out_dir)
        print(f"[转换] 成功 {ok} 个，失败 {fail} 个；共登记 {len(reg)} 个；清理失效 BASE 行 {pruned} 条")
        return 1 if fail else 0

    if stage == "doc":
        write_registry_doc(doc, folder, out_dir, reg)
        write_manifest(out_dir)
        pruned = prune_base(out_dir / BASE_TXT_NAME, out_dir)
        bad = 0
        for s5l in sorted(set(reg.values())):
            p = out_dir / s5l
            if s5l_title(p) is None:
                print(f"[校验失败] {s5l} 头部损坏或不是 S5L1 文件")
                bad += 1
        print(f"[文档] 已生成 {doc.name}（{len(reg)} 条）；清理失效 BASE 行 {pruned} 条；校验异常 {bad} 个")
        return 1 if bad else 0

    print(f"[错误] 未知阶段: {stage}")
    return 2


def inspect_s5l(path: Path) -> None:
    raw = path.read_bytes()
    if len(raw) not in (S5L_TOTAL_SIZE, S5L33_TOTAL_SIZE):
        raise SystemExit(f"Invalid S5L size: {len(raw)} (expected {S5L_TOTAL_SIZE} or {S5L33_TOTAL_SIZE})")
    magic, ver, flags, crc, title_b, _ = struct.unpack_from("<4I24s24s", raw, 0)
    grid_n = 33 if (flags & S5L_FLAG_YCBCR33) else 17
    mid_i = grid_n // 2
    calc_crc = zlib.crc32(raw[S5L_HEADER_SIZE:]) & 0xFFFFFFFF
    beef_m, beef_v = struct.unpack_from("<HH", raw, S5L_HEADER_SIZE)
    y0, y_mid, y_max = (
        struct.unpack_from(
            "<I", raw, S5L_HEADER_SIZE + S5L_BEEF9_SIZE + (mid_i * grid_n * grid_n + mid_i * grid_n + k) * 4
        )[0]
        for k in (0, mid_i, grid_n - 1)
    )
    title = title_b.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
    print(f"File     : {path} ({len(raw)} B, {grid_n}^3 Direct-YCbCr)")
    print(f"Header   : magic=0x{magic:08X} ({'OK' if magic == S5L_MAGIC else 'BAD'}) ver={ver} flags=0x{flags:X}")
    print(f"Title    : {title!r}")
    print(f"CRC32    : 0x{crc:08X} (calc=0x{calc_crc:08X} -> {'PASS' if crc == calc_crc else 'FAIL'})")
    print(f"BEEF9    : hdr=0x{beef_m:04X}/{beef_v} ({'OK' if beef_m == 0xBEEF and beef_v == 1 else 'BAD'})")
    print(f"Neutral  : black=(Y={y0&0xFF},Cb={(y0>>8)&0xFF},Cr={y0>>16}) "
          f"mid=(Y={y_mid&0xFF},Cb={(y_mid>>8)&0xFF},Cr={y_mid>>16}) "
          f"white=(Y={y_max&0xFF},Cb={(y_max>>8)&0xFF},Cr={y_max>>16})")


def main() -> None:
    ap = argparse.ArgumentParser(description="Bake .CUBE/.VLT or presets into FAT32 8.3 high-precision 17^3/33^3 .S5L files")
    ap.add_argument("--input", type=Path, help="Input .CUBE or .VLT file")
    ap.add_argument("--preset", choices=sorted(PRESETS.keys()), help="Built-in preset name")
    ap.add_argument("--size", type=int, choices=(17, 33), default=17, help="Direct-YCbCr LUT grid size: 17 (default, 22KB) or 33 (147KB)")
    ap.add_argument("--out", type=Path, help="Output .S5L file path (recommend 8.3 e.g. 001.S5L)")
    ap.add_argument("--title", type=str, default=None, help="Display title (<=23 UTF-8 bytes)")
    ap.add_argument("--gen-samples", type=Path, help="Generate 001.S5L..004.S5L sample test pack in directory")
    ap.add_argument("--batch", type=Path, help="Batch-convert all .cube/.vlt files in a folder -> 001..256.S5L + S5L.TXT")
    ap.add_argument("--out-dir", type=Path, help="Output directory for --batch (e.g. D:\\LUT)")
    ap.add_argument("--info", type=Path, help="Inspect & verify an existing .S5L file")
    ap.add_argument("--register", type=Path, help="登记模式：Folder 源目录（配合 --stage 分阶段执行）")
    ap.add_argument("--stage", choices=("scan", "convert", "doc"), default="scan",
                    help="登记阶段：scan=扫描去重, convert=转换并更新 BASE.TXT, doc=生成对照文档并校验")
    args = ap.parse_args()

    if args.info:
        inspect_s5l(args.info)
        return

    if args.register:
        if not args.out_dir:
            ap.error("--register requires --out-dir <dir>")
        raise SystemExit(register_stage(args.register, args.out_dir, args.stage))

    if args.batch:
        if not args.out_dir:
            ap.error("--batch requires --out-dir <dir>")
        src_files = sorted(
            p for p in args.batch.iterdir()
            if p.is_file() and p.suffix.lower() in (".cube", ".vlt")
        )[:256]
        args.out_dir.mkdir(parents=True, exist_ok=True)
        manifest_lines = [f"# Lumix DC-S5 High-Precision {args.size}^3 LUT Manifest (FAT32 8.3)\n"]
        for idx, src in enumerate(src_files, start=1):
            lut_n, triplets, parsed_title = load_cube_or_vlt(src)
            rgb_fn = make_rgb_sampler(lut_n, triplets)
            fname = f"{idx:03d}.S5L"
            out_p = args.out_dir / fname
            out_p.write_bytes(bake_s5l_bytes(rgb_fn, parsed_title, grid_size=args.size))
            manifest_lines.append(f"{fname}\n")
            print(f"[BATCH {idx:03d}/{len(src_files):03d}] {src.name} ({lut_n}^3 -> {args.size}^3) -> {fname} ({parsed_title!r})")
        (args.out_dir / "S5L.TXT").write_text("".join(manifest_lines), encoding="ascii")
        print(f"[DONE] Baked {len(src_files)} {args.size}^3 LUTs + S5L.TXT -> {args.out_dir}")
        return

    if args.gen_samples:
        args.gen_samples.mkdir(parents=True, exist_ok=True)
        pack = [
            ("001.S5L", "film_scurve"),
            ("002.S5L", "teal_orange"),
            ("003.S5L", "fuji_nc"),
            ("004.S5L", "bw_trix"),
        ]
        for fname, pname in pack:
            title, fn = PRESETS[pname]
            out_p = args.gen_samples / fname
            blob = bake_s5l_bytes(fn, title, grid_size=args.size)
            out_p.write_bytes(blob)
            print(f"[BAKED] {out_p}  grid={args.size}^3  title={title!r}  size={len(blob)} B")
        return

    if not args.out:
        ap.error("Specify --out <path>, --gen-samples <dir>, or --info <file>")

    if args.input:
        lut_n, triplets, parsed_title = load_cube_or_vlt(args.input)
        rgb_fn = make_rgb_sampler(lut_n, triplets)
        title = args.title or parsed_title
        print(f"[LOAD] {args.input} ({lut_n}^3, title={title!r})")
    elif args.preset:
        preset_title, rgb_fn = PRESETS[args.preset]
        title = args.title or preset_title
    else:
        ap.error("Specify either --input <.cube/.vlt> or --preset <name>")

    verify_83_path(args.out)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    blob = bake_s5l_bytes(rgb_fn, title, grid_size=args.size)
    args.out.write_bytes(blob)
    print(f"[BAKED] {args.out} ({len(blob)} B, {args.size}^3, title={title!r})")


if __name__ == "__main__":
    main()
