#!/usr/bin/env python3
"""PC Baker & Inspector for Lumix DC-S5 DevKit High-Precision LUT files (*.S5L, FAT32 8.3).

Container Format "S5L1" (22,660 bytes total, 32-byte aligned internal blocks):
  0x0000 .. 0x003F (   64 B) : S5LHeader
      +0x00 u32 magic   = 0x314C3553 ("S5L1")
      +0x04 u32 version = 1
      +0x08 u32 flags   = bit0(BEEF9_LV) | bit1(YCBCR17_JPG)
      +0x0C u32 crc32   = IEEE 802.3 CRC32 over bytes [0x0040 .. 0x5884)
      +0x10 char[24] title (UTF-8 / ASCII null-terminated display name)
      +0x28 u8[23]   reserved (0; lut17 CACHE files use +0x28..0x3B)
      +0x3F u8       photo_style (0=unknown/any, 1..16 = S5L_STYLE_TAGS below; lut17 生效格调=匹配当前格调)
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
  python tools/bake_s5l.py --input warm.cube --size 33 --style std --out out/lut/WARM.S5L

Photo style tag: read automatically from a LUMIX "#LUMIXPHOTOSTYLE <TAG>" header line
(LUMIX Lab / Real Time LUT convention: STD VIVD NAT LCLASN FLAT LAND PORT MONO LMONO LMONOD
LMONOS CNED2 CNEV2 709L 2100HLG VLOG) or overridden with --style <tag|auto|none>.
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

# S5LHeader +0x3F photo_style byte (last reserved byte; 0 in all pre-existing files = unknown)
S5L_STYLE_OFFSET = 0x3F
# On-disk codes (must match LUT_STYLE_* / LUT_STYLE_TAGS in plugins/lut17.c; append only)
S5L_STYLE_TAGS = (
    "", "VLOG", "STD", "NAT", "VIVD", "LCLASN", "FLAT", "LAND", "PORT",
    "MONO", "LMONO", "LMONOD", "LMONOS", "CNED2", "CNEV2", "709L", "2100HLG",
)
S5L_STYLE_NONE = 0
S5L_STYLE_VLOG = 1
S5L_STYLE_STD = 2
S5L_STYLE_NAT = 3
S5L_STYLE_NAMES = {i: (t.lower() if t else "none") for i, t in enumerate(S5L_STYLE_TAGS)}
_STYLE_TOKENS = {t: i for i, t in enumerate(S5L_STYLE_TAGS) if t}
_STYLE_TOKENS.update({
    "V-LOG": S5L_STYLE_VLOG, "V_LOG": S5L_STYLE_VLOG, "STANDARD": S5L_STYLE_STD,
    "NATURAL": S5L_STYLE_NAT, "VIVID": 4, "SCENERY": 7, "LANDSCAPE": 7, "PORTRAIT": 8,
    "LIKE709": 15, "HLG": 16, "2100HLGF": 16,
})


def style_from_token(token: str) -> int:
    """Map a LUMIX Photo Style token (STD / NAT / VLOG ...) to an S5L_STYLE_* code."""
    return _STYLE_TOKENS.get(token.strip().upper(), S5L_STYLE_NONE)


def read_lumix_photo_style(path: Path) -> int:
    """Return the S5L_STYLE_* code from a "#LUMIXPHOTOSTYLE <TOKEN>" header line, or 0."""
    with path.open("r", encoding="utf-8", errors="ignore") as fh:
        for raw_line in fh:
            line = raw_line.lstrip("\ufeff").strip()
            if not line:
                continue
            if line[0] in "0123456789.-+":
                break  # header ended
            m = re.match(r"#\s*LUMIXPHOTOSTYLE\s+(\S+)", line, re.IGNORECASE)
            if m:
                return style_from_token(m.group(1))
    return S5L_STYLE_NONE


def resolve_style(arg: str, src: Path | None) -> int:
    """--style auto reads the source header; explicit values override it."""
    if arg == "auto":
        return read_lumix_photo_style(src) if src is not None else S5L_STYLE_NONE
    if arg == "none":
        return S5L_STYLE_NONE
    return style_from_token(arg)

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


def truncate_utf8(text: str, max_bytes: int = 23) -> bytes:
    """Truncate a string to at most `max_bytes` UTF-8 bytes without splitting a multi-byte character."""
    out = bytearray()
    for ch in text:
        cb = ch.encode("utf-8")
        if len(out) + len(cb) > max_bytes:
            break
        out.extend(cb)
    return bytes(out)


def load_cube_or_vlt(path: Path) -> tuple[int, list[tuple[float, float, float]], str]:
    """Parse Adobe .CUBE (9/17/33/65, with optional LUT_1D_SIZE / DOMAIN_MIN / DOMAIN_MAX) or Panasonic .VLT (12-bit RGB, default 17^3)."""
    text = path.read_text(encoding="utf-8", errors="ignore")
    title = path.stem[:20]
    lut_n = 17
    lut_1d_skip = 0
    is_vlt = path.suffix.lower() == ".vlt"
    dom_min = [0.0, 0.0, 0.0]
    dom_max = [1.0, 1.0, 1.0]
    raw_triplets: list[tuple[float, float, float]] = []

    for raw_line in text.splitlines():
        line = raw_line.lstrip("\ufeff").strip()
        if not line or line.startswith("#"):
            continue
        upper = line.upper()
        if upper.startswith("TITLE"):
            m = re.search(r'"([^"]+)"', line)
            if m:
                title = m.group(1).strip()
            continue
        if upper.startswith("VLT_"):
            is_vlt = True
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
            raw_triplets.append((float(parts[0]), float(parts[1]), float(parts[2])))

    expected = lut_n * lut_n * lut_n
    if len(raw_triplets) < expected:
        raise ValueError(f"{path}: expected {expected} RGB triplets for {lut_n}^3, got {len(raw_triplets)}")
    raw_triplets = raw_triplets[:expected]

    # Two-pass scale detection: never switch mid-table on an occasional HDR > 1.0 float!
    # Treat as 12-bit integer .VLT (0..4095) only when header/extension says VLT or max value > 16.0
    # and values look integer-quantized.
    if not is_vlt:
        max_v = max(max(t) for t in raw_triplets)
        if max_v > 16.0:
            sample = raw_triplets[::max(1, len(raw_triplets) // 64)]
            if all(abs(c - round(c)) < 1e-3 for t in sample for c in t):
                is_vlt = True

    if is_vlt:
        triplets = [(clamp01(r / 4095.0), clamp01(g / 4095.0), clamp01(b / 4095.0)) for r, g, b in raw_triplets]
    else:
        triplets = [(clamp01(r), clamp01(g), clamp01(b)) for r, g, b in raw_triplets]

    # If non-identity DOMAIN_MIN/DOMAIN_MAX was declared in .CUBE, remap input domain [0,1]^3 -> [dom_min, dom_max]
    if dom_min != [0.0, 0.0, 0.0] or dom_max != [1.0, 1.0, 1.0]:
        spans = [dom_max[i] - dom_min[i] for i in range(3)]
        if all(s > 1e-6 for s in spans):
            base_sampler = make_rgb_sampler(lut_n, triplets)
            remapped: list[tuple[float, float, float]] = []
            denom = float(max(1, lut_n - 1))
            for bi in range(lut_n):
                b_u = (bi / denom - dom_min[2]) / spans[2]
                for gi in range(lut_n):
                    g_u = (gi / denom - dom_min[1]) / spans[1]
                    for ri in range(lut_n):
                        r_u = (ri / denom - dom_min[0]) / spans[0]
                        remapped.append(base_sampler(r_u, g_u, b_u))
            triplets = remapped

    return lut_n, triplets, title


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
    style: int = S5L_STYLE_NONE,
) -> bytes:
    """Bake both 0xBEEF 9^3 (ISP Live View) and Direct-YCbCr 17^3 or 33^3 (SOOC JPEG) into an S5L1 container."""
    if grid_size not in (17, 33):
        raise ValueError(f"Unsupported S5L grid_size={grid_size} (must be 17 or 33)")
    if style not in S5L_STYLE_NAMES:
        raise ValueError(f"Unsupported S5L photo style code {style}")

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
    title_bytes = truncate_utf8(title, 23)
    title_padded = title_bytes + b"\x00" * (24 - len(title_bytes))
    ycbcr_flag = S5L_FLAG_YCBCR17 if grid_size == 17 else S5L_FLAG_YCBCR33
    hdr = struct.pack(
        "<4I24s24s",
        S5L_MAGIC,
        S5L_VERSION,
        S5L_FLAG_BEEF9 | ycbcr_flag,
        crc,
        title_padded,
        b"\x00" * 23 + bytes([style]),
    )
    if len(hdr) != S5L_HEADER_SIZE:
        raise RuntimeError(f"S5L header size mismatch: {len(hdr)} != {S5L_HEADER_SIZE}")
    data = hdr + body
    expected_total = S5L_TOTAL_SIZE if grid_size == 17 else S5L33_TOTAL_SIZE
    if len(data) != expected_total:
        raise RuntimeError(f"S5L total size mismatch: {len(data)} != {expected_total}")
    return data


def verify_83_path(p: Path) -> None:
    stem, ext = p.stem, p.suffix.lstrip(".")
    if len(stem) == 0 or len(stem) > 8 or len(ext) > 3 or not all(c.isalnum() or c in "_-" for c in stem + ext):
        print(
            f"[WARN] Output filename '{p.name}' violates Panasonic FAT32 8.3 (<=8 base, <=3 ext)! "
            f"Use e.g. '001.S5L' for <=32GB FAT32 SDHC cards."
        )


def read_verified_s5l(path: Path) -> tuple[bytes, int]:
    """Read one S5L using the size, grid flag and CRC checks in lut17's loader."""
    with path.open("rb") as stream:
        raw = stream.read(S5L33_TOTAL_SIZE + 1)
    if len(raw) not in (S5L_TOTAL_SIZE, S5L33_TOTAL_SIZE):
        raise ValueError(f"invalid S5L size (expected {S5L_TOTAL_SIZE} or {S5L33_TOTAL_SIZE} bytes)")
    magic, version, flags, crc = struct.unpack_from("<4I", raw)
    if magic != S5L_MAGIC or version != S5L_VERSION:
        raise ValueError(f"invalid S5L header: magic=0x{magic:08X}, version={version}")
    grid = 17 if len(raw) == S5L_TOTAL_SIZE else 33
    grid_flag = S5L_FLAG_YCBCR17 if grid == 17 else S5L_FLAG_YCBCR33
    if not (flags & grid_flag):
        raise ValueError(f"grid flags 0x{flags:X} do not match {grid}^3 file size")
    calc_crc = zlib.crc32(raw[S5L_HEADER_SIZE:]) & 0xFFFFFFFF
    if crc != calc_crc:
        raise ValueError(f"CRC32 mismatch: stored=0x{crc:08X}, calculated=0x{calc_crc:08X}")
    return raw, grid


def inspect_s5l(path: Path) -> None:
    raw, grid_n = read_verified_s5l(path)
    magic, ver, flags, crc, title_b, rsv = struct.unpack_from("<4I24s24s", raw)
    mid_i = grid_n // 2
    beef_m, beef_v = struct.unpack_from("<HH", raw, S5L_HEADER_SIZE)
    y0, y_mid, y_max = (
        struct.unpack_from(
            "<I", raw, S5L_HEADER_SIZE + S5L_BEEF9_SIZE + (mid_i * grid_n * grid_n + mid_i * grid_n + k) * 4
        )[0]
        for k in (0, mid_i, grid_n - 1)
    )
    title = title_b.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
    print(f"File     : {path} ({len(raw)} B, {grid_n}^3 Direct-YCbCr)")
    print(f"Header   : magic=0x{magic:08X} (OK) ver={ver} flags=0x{flags:X}")
    print(f"Title    : {title!r}")
    print(f"Style    : {S5L_STYLE_NAMES.get(rsv[23], f'invalid({rsv[23]})')}")
    print(f"CRC32    : 0x{crc:08X} (PASS)")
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
    ap.add_argument("--style", choices=("auto", "none") + tuple(t.lower() for t in S5L_STYLE_TAGS if t),
                    default="auto", type=str.lower,
                    help="Target camera Photo Style for lut17 生效格调=匹配当前格调 "
                         "(default auto: read '#LUMIXPHOTOSTYLE' from the .CUBE header)")
    args = ap.parse_args()

    if args.info:
        try:
            inspect_s5l(args.info)
        except (OSError, ValueError) as exc:
            raise SystemExit(f"{args.info}: {exc}") from None
        return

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
            style = resolve_style(args.style, src)
            fname = f"{idx:03d}.S5L"
            out_p = args.out_dir / fname
            out_p.write_bytes(bake_s5l_bytes(rgb_fn, parsed_title, grid_size=args.size, style=style))
            manifest_lines.append(f"{fname}\n")
            print(f"[BATCH {idx:03d}/{len(src_files):03d}] {src.name} ({lut_n}^3 -> {args.size}^3) -> {fname} "
                  f"({parsed_title!r}, style={S5L_STYLE_NAMES[style]})")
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
        style = resolve_style(args.style, args.input)
        print(f"[LOAD] {args.input} ({lut_n}^3, title={title!r}, style={S5L_STYLE_NAMES[style]})")
    elif args.preset:
        preset_title, rgb_fn = PRESETS[args.preset]
        title = args.title or preset_title
        style = resolve_style(args.style, None)
    else:
        ap.error("Specify either --input <.cube/.vlt> or --preset <name>")

    verify_83_path(args.out)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    blob = bake_s5l_bytes(rgb_fn, title, grid_size=args.size, style=style)
    args.out.write_bytes(blob)
    print(f"[BAKED] {args.out} ({len(blob)} B, {args.size}^3, title={title!r}, style={S5L_STYLE_NAMES[style]})")


if __name__ == "__main__":
    main()
