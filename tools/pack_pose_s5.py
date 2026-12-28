#!/usr/bin/env python3
"""
Lumix S5 Luminol (pose.s5p) 人像姿势包打包 / 转换 / 校验工具
100% 兼容 ZVE10-Plugin ZPPOS01 (.zppose) 二进制格式，输出严格 FAT32 8.3 的 .ZPP 文件。

用法示例:
  1. 将 ZVP-Share 下载的 .zppose 校验并转为 S5 FAT32 8.3 格式 (.ZPP):
     python tools/pack_pose_s5.py convert portrait.zppose -o PORTRAIT.ZPP

  2. 将本地人像线稿目录 (PNG/JPG/WebP) 打包为 .ZPP:
     python tools/pack_pose_s5.py pack ./my_poses -o MYPOSE01.ZPP

  3. 校验 .ZPP / .zppose 包结构与 CRC32 (可选导出 PNG 预览):
     python tools/pack_pose_s5.py verify PORTRAIT.ZPP --dump-dir ./preview
"""
from __future__ import annotations

import argparse
import pathlib
import re
import struct
import sys
import zlib
from typing import Sequence

from PIL import Image, ImageChops, ImageFilter, ImageOps

try:
    import numpy as np  # type: ignore
except ImportError:
    np = None

ZPP_MAGIC = b"ZPPOS01\x00"
ZPP_VERSION = 1
ZPP_W = 640
ZPP_H = 480
ZPP_PIXELS = ZPP_W * ZPP_H
ZPP_MASK_BYTES = ZPP_PIXELS // 4  # 76,800 B
ZPP_HEADER_SIZE = 32
ZPP_ENTRY_SIZE = 48
ZPP_MAX_ITEMS = 128
ZPP_MAX_BYTES = 512 * 1024  # Luminol pose.s5p DRAM bundle cache limit
ZPP_FLAG_PORTRAIT_SRC = 1 << 0

CAT_FULL, CAT_HALF, CAT_SIT, CAT_CLOSEUP, CAT_COUPLE, CAT_CUSTOM = 0, 1, 2, 3, 4, 5
CAT_NAMES = {0: "全身", 1: "半身", 2: "坐姿", 3: "特写", 4: "双人", 5: "自定义"}

ANG_NONE, ANG_FRONT, ANG_DIAG, ANG_SIDE, ANG_HIGH, ANG_LOW, ANG_BACK = 0, 1, 2, 3, 4, 5, 6
ANG_NAMES = {0: "单视角", 1: "正面", 2: "斜侧", 3: "侧面", 4: "俯视", 5: "仰视", 6: "背面"}
ANG_SUFS = (
    ("three_quarter", ANG_DIAG), ("profile", ANG_SIDE), ("bottom", ANG_LOW),
    ("front", ANG_FRONT), ("above", ANG_HIGH), ("below", ANG_LOW),
    ("diag", ANG_DIAG), ("side", ANG_SIDE), ("high", ANG_HIGH),
    ("back", ANG_BACK), ("rear", ANG_BACK), ("low", ANG_LOW),
    ("top", ANG_HIGH), ("3q", ANG_DIAG),
)
SUPPORTED_EXTS = {".png", ".jpg", ".jpeg", ".webp", ".bmp"}


def validate_83_filename(path: pathlib.Path) -> None:
    stem = path.stem
    ext = path.suffix.lstrip(".")
    if not (1 <= len(stem) <= 8 and re.fullmatch(r"[A-Za-z0-9_-]+", stem)):
        raise ValueError(f"FAT32 8.3 校验失败: 文件名主干 '{stem}' 必须为 1..8 位 ASCII 字母/数字/_/-")
    if ext.upper() != "ZPP":
        raise ValueError(f"FAT32 8.3 校验失败: 扩展名 '.{ext}' 必须为 .ZPP (相机端仅扫描 *.ZPP)")


def utf8_prefix(text: str, max_bytes: int) -> str:
    """Truncate to <= max_bytes on a UTF-8 codepoint boundary (never leaves an orphan lead byte)."""
    if max_bytes <= 0:
        return ""
    raw = text.encode("utf-8", errors="ignore")
    if len(raw) <= max_bytes:
        return text
    return raw[:max_bytes].decode("utf-8", errors="ignore")


def utf8_pad(text: str, size: int) -> bytes:
    raw = utf8_prefix(text, size - 1).encode("utf-8")
    return raw.ljust(size, b"\x00")


def split_angle_suffix(stem: str) -> tuple[str, str]:
    """Split a stem into (base, angle_suffix_with_sep), e.g. ('pose', '_front')."""
    low = stem.lower()
    for suf, _ang in ANG_SUFS:
        for sep in ("_", "-"):
            tail = sep + suf
            if low.endswith(tail) and len(stem) > len(tail):
                return stem[: len(stem) - len(tail)], stem[len(stem) - len(tail) :]
    return stem, ""


_ANGLE_DIR_NAMES = frozenset(suf for suf, _ in ANG_SUFS)


def build_pack_entry_names(
    stems: Sequence[str],
    rel_parents: Sequence[str] | None = None,
) -> list[str]:
    """Build unique <=31-byte UTF-8 entry names in the EXACT order of `stems`.

    - Preserves angle suffixes (`_front`, `_side`, etc.) intact.
    - Computes truncation budget per group from the LONGEST angle suffix in that group so
      every angle of the same pose shares an identical truncated prefix on the camera.
    - Disambiguates unrelated poses from different non-angle subdirectories (e.g.
      `full/01_front.png` vs `sit/01_side.png`) so they never merge into one group.
    - Writes each generated name back to its original input index `i` so `zip(files, names)`
      never scrambles pixels, angles, or categories when same-group files are non-adjacent.
    """
    if rel_parents is not None and len(rel_parents) != len(stems):
        raise ValueError("rel_parents length must match stems length")

    groups: dict[tuple[str, str], dict] = {}
    order: list[tuple[str, str]] = []
    for idx, st in enumerate(stems):
        base, suf = split_angle_suffix(st)
        ns = ""
        if rel_parents is not None:
            raw_parent = rel_parents[idx].strip("/\\")
            if raw_parent and raw_parent != ".":
                # Keep angle-named subfolders (e.g. front/p1_front, side/p1_side) in one group,
                # while separating category/set subfolders (e.g. full/01_front vs sit/01_side).
                parts = [p for p in re.split(r"[/\\]+", raw_parent.lower()) if p and p not in _ANGLE_DIR_NAMES]
                ns = "/".join(parts)
        key = (ns, base.lower())
        if key not in groups:
            groups[key] = {"base": base, "members": []}
            order.append(key)
        groups[key]["members"].append((idx, suf))

    names: list[str] = [""] * len(stems)
    # Pre-reserve all distinct group bases so duplicate-suffix tags (e.g. pose_front twin -> pose_2_front)
    # can never hijack an existing unrelated group's prefix (e.g. pose_2_front + pose_2_side).
    group_base_owner: dict[str, tuple[str, str]] = {
        utf8_prefix(groups[k]["base"], 31).rstrip("_- ").lower(): k for k in order
    }
    used_groups: dict[str, object] = {}  # truncated prefix.lower() -> group key or (group key, dup_k)
    for key in order:
        g = groups[key]
        base: str = g["base"]
        members: list[tuple[int, str]] = g["members"]
        max_suf_bytes = max(len(suf.encode("utf-8")) for _, suf in members)
        # If identical suffixes repeat inside one group (e.g. pose_front.png + pose_front.jpg
        # twins), reserve a uniform tag budget upfront. The numeric tag becomes part of the
        # disambiguated base so two same-angle pictures never merge into one fake multi-angle group.
        suf_totals: dict[str, int] = {}
        for _idx, suf in members:
            suf_totals[suf] = suf_totals.get(suf, 0) + 1
        max_dup = max(suf_totals.values())
        tag_room = len(f"_{max_dup + len(order)}".encode("utf-8")) if max_dup > 1 else 0
        budget = max(1, 31 - max_suf_bytes - tag_room)
        prefix = utf8_prefix(base, min(budget, 31)).rstrip("_- ") or utf8_prefix(base, 3) or "p"
        # Avoid two different groups collapsing onto the same truncated prefix
        collide_with = used_groups.get(prefix.lower())
        attempt = 2
        while collide_with is not None and collide_with != key:
            tag = f"_{attempt}"
            prefix = (utf8_prefix(base, max(1, budget - len(tag))).rstrip("_- ") or "p") + tag
            collide_with = used_groups.get(prefix.lower())
            attempt += 1
        used_groups[prefix.lower()] = key
        suf_seen: dict[str, int] = {}
        for idx, suf in members:
            k = suf_seen.get(suf, 0) + 1
            suf_seen[suf] = k
            dup_owner = (key, k)
            if suf:
                if k == 1:
                    cand = prefix + suf
                else:
                    tag_n = k
                    while True:
                        tag = f"_{tag_n}"
                        p_trunc = utf8_prefix(prefix, max(1, 31 - len(suf.encode("utf-8")) - len(tag))).rstrip("_- ") or "p"
                        dup_base = f"{p_trunc}{tag}"
                        dl = dup_base.lower()
                        existing = used_groups.get(dl)
                        base_owner = group_base_owner.get(dl)
                        if (existing is None or existing == dup_owner) and (base_owner is None or base_owner == key):
                            used_groups[dl] = dup_owner
                            cand = dup_base + suf
                            break
                        tag_n += 1
            else:
                cand = utf8_prefix(prefix, 31)
                if k > 1:
                    tag_n = k
                    while True:
                        tag = f"_{tag_n}"
                        p_trunc = utf8_prefix(cand, max(1, 31 - len(tag))).rstrip("_- ") or "p"
                        dup_cand = f"{p_trunc}{tag}"
                        dl = dup_cand.lower()
                        existing = used_groups.get(dl)
                        base_owner = group_base_owner.get(dl)
                        if (existing is None or existing == dup_owner) and (base_owner is None or base_owner == key):
                            used_groups[dl] = dup_owner
                            cand = dup_cand
                            break
                        tag_n += 1
                else:
                    # Prevent 31-byte truncation of a single-angle file from accidentally ending
                    # with an angle token (e.g. "..._low" / "..._top") that the camera would parse.
                    while split_angle_suffix(cand)[1] != "" and len(cand) > 1:
                        cand = cand[:-1].rstrip("_- ") or "p"
            names[idx] = cand

    # Final cross-group safety net for ultra-rare prefix+tag collisions between groups
    final_names: list[str] = []
    seen: set[str] = set()
    for n in names:
        cand = n
        _b, suf = split_angle_suffix(n)
        suf_bytes = len(suf.encode("utf-8"))
        stem_part = n[: len(n) - len(suf)] if suf else n
        k = 2
        while cand.lower() in seen:
            tag = f"_{k}"
            budget = max(1, 31 - suf_bytes - len(tag))
            prefix_part = utf8_prefix(stem_part, budget).rstrip("_- ") or "p"
            cand = prefix_part + tag + suf
            k += 1
        seen.add(cand.lower())
        final_names.append(cand)
    return final_names


def infer_cat(rel: pathlib.Path) -> int:
    """Word-token category inference (avoids 'position' matching 'sit' or 'overhead' matching 'head')."""
    s = rel.as_posix().lower()
    tokens = set(re.findall(r"[a-z0-9]+", s))
    # Couple/group shots take priority over standing/full-body location keywords
    if (tokens & {"couple", "pair", "two", "duo", "lovers", "couples"}) or any(k in s for k in ("双人", "情侣")):
        return CAT_COUPLE
    if (tokens & {"full", "fullbody", "stand", "standing"}) or any(k in s for k in ("全身", "站")):
        return CAT_FULL
    if (tokens & {"half", "halfbody", "upper", "waist"}) or "半身" in s:
        return CAT_HALF
    if (tokens & {"sit", "sitting", "seat", "seated", "chair"}) or "坐" in s:
        return CAT_SIT
    if (tokens & {"close", "closeup", "face", "head", "headshot", "bust"}) or "特写" in s:
        return CAT_CLOSEUP
    return CAT_CUSTOM


def infer_angle(stem: str) -> int:
    low = stem.lower()
    for suf, ang in ANG_SUFS:
        for sep in ("_", "-"):
            if low.endswith(sep + suf) and len(stem) > len(suf) + 1:
                return ang
    return ANG_NONE


def pack_2bit(pixels: bytes) -> bytes:
    out = bytearray(ZPP_MASK_BYTES)
    for i in range(ZPP_MASK_BYTES):
        b = i * 4
        out[i] = (
            (pixels[b] & 3)
            | ((pixels[b + 1] & 3) << 2)
            | ((pixels[b + 2] & 3) << 4)
            | ((pixels[b + 3] & 3) << 6)
        )
    return bytes(out)


def unpack_2bit(raw: bytes) -> bytes:
    out = bytearray(ZPP_PIXELS)
    for i, byte in enumerate(raw):
        b = i * 4
        out[b] = byte & 3
        out[b + 1] = (byte >> 2) & 3
        out[b + 2] = (byte >> 4) & 3
        out[b + 3] = (byte >> 6) & 3
    return bytes(out)


def rle_encode_2bit(pixels: bytes) -> bytes:
    raw = pack_2bit(pixels)
    n = len(raw)
    out = bytearray()
    lit = bytearray()
    i = 0

    def flush_lit() -> None:
        pos = 0
        while pos < len(lit):
            chunk = lit[pos : pos + 64]
            out.append(0xC0 | (len(chunk) - 1))
            out.extend(chunk)
            pos += len(chunk)
        lit.clear()

    while i < n:
        b = raw[i]
        if b == 0:
            run = 1
            lim = min(n, i + 16384)
            while i + run < lim and raw[i + run] == 0:
                run += 1
            if run >= 2 or not lit:
                flush_lit()
                rm1 = run - 1
                if run <= 64:
                    out.append(rm1)
                else:
                    out.append(0x40 | (rm1 >> 8))
                    out.append(rm1 & 0xFF)
                i += run
                continue
        run = 1
        lim = min(n, i + 65)
        while i + run < lim and raw[i + run] == b:
            run += 1
        if run >= 3:
            flush_lit()
            out.append(0x80 | (run - 2))
            out.append(b)
            i += run
        else:
            lit.append(b)
            i += 1
            if len(lit) >= 64:
                flush_lit()
    flush_lit()
    return bytes(out)


def rle_decode_2bit(data: bytes) -> bytes:
    out = bytearray()
    pos, total = 0, len(data)
    while pos < total:
        tag = data[pos]
        pos += 1
        op, arg = (tag >> 6) & 3, tag & 0x3F
        if op == 0:
            out.extend(b"\x00" * (arg + 1))
        elif op == 1:
            if pos >= total:
                raise ValueError("RLE long-zero truncated")
            lo = data[pos]
            pos += 1
            out.extend(b"\x00" * (((arg << 8) | lo) + 1))
        elif op == 2:
            if pos >= total:
                raise ValueError("RLE repeat truncated")
            val = data[pos]
            pos += 1
            out.extend(bytes([val]) * (arg + 2))
        else:
            run = arg + 1
            if pos + run > total:
                raise ValueError("RLE literal truncated")
            out.extend(data[pos : pos + run])
            pos += run
        if len(out) > ZPP_MASK_BYTES:
            raise ValueError("RLE output overflow")
    if len(out) != ZPP_MASK_BYTES:
        raise ValueError(f"RLE decoded {len(out)} B != {ZPP_MASK_BYTES} B")
    return unpack_2bit(bytes(out))


def _masked_median_lum(lum_im: Image.Image, mask: Image.Image) -> int | None:
    """Exact median luminance over pixels selected by an L-mode mask (pure PIL, C-speed)."""
    hist = lum_im.histogram(mask=mask)
    total = sum(hist)
    if total == 0:
        return None
    half = total // 2
    acc = 0
    for v, cnt in enumerate(hist):
        acc += cnt
        if acc > half:
            return v
    return 255


def _bg_contrast_fg(gray: Image.Image, bg_hint: int | None = None) -> tuple[Image.Image | None, int]:
    """Extract line contrast relative to background gray `bg`.

    If `bg_hint` is supplied (from verified solid-card interior median), use it directly so
    decorative dark frames at the 8x8 corners never invert a white card. Otherwise estimate
    from corners and cross-check against whole-image median so phone screenshot letterbox bars
    at the edges cannot invert the interior card.
    """
    h = gray.histogram()
    total_px = max(1, gray.width * gray.height)
    if bg_hint is not None:
        bg = int(bg_hint)
    else:
        corners = []
        for x in (0, max(0, gray.width - 8)):
            for y in (0, max(0, gray.height - 8)):
                corners.extend(gray.crop((x, y, min(gray.width, x + 8), min(gray.height, y + 8))).tobytes())
        corners.sort()
        bg = corners[len(corners) // 2] if corners else 255
        # Guard against dark letterbox bars or decorative borders sitting on all 4 corners:
        # if >50% of the canvas sits far away from corner `bg`, the true card bg is the image median.
        near_corner = sum(h[max(0, bg - 25) : min(256, bg + 26)])
        if near_corner < total_px * 0.45:
            acc = 0
            half = total_px // 2
            for v, cnt in enumerate(h):
                acc += cnt
                if acc > half:
                    bg = v
                    break
    dark_cnt = sum(h[: max(0, bg - 20)])
    light_cnt = sum(h[bg + 21 :])
    if dark_cnt == 0 and light_cnt == 0:
        return None, bg
    use_dark = (dark_cnt > light_cnt) if dark_cnt != light_cnt else (bg >= 128)
    if use_dark:
        fg = gray.point(lambda p, b=bg: 0 if b - p <= 20 else min(255, int((b - p) * 255 / max(64, b - 16))))
    else:
        fg = gray.point(lambda p, b=bg: 0 if p - b <= 20 else min(255, int((p - b) * 255 / max(64, 240 - b))))
    return fg, bg


def _hist_percentile(hist: list[int], lo: int, pct: float) -> int:
    """Exact percentile in [0.0, 1.0] over histogram bins [lo..255]."""
    total = sum(hist[lo:])
    if total == 0:
        return lo
    target = min(total - 1, max(0, int(total * pct)))
    acc = 0
    for v in range(lo, 256):
        acc += hist[v]
        if acc > target:
            return v
    return 255


def _extract_foreground_l(img: Image.Image) -> Image.Image:
    """Unified pure-PIL foreground intensity extraction (identical with or without numpy).

    - Transparent-bg line art (sparse opaque or soft semi-transparent strokes, no large uniform
      solid card interior): alpha * tone(lum) with percentile-based soft-alpha scaling (immune
      to stray opaque pixels) and flat-alpha haze guard (never turns uniform fog into solid fill).
    - Cards with solid backgrounds (white/dark/gray cards with transparent rounded corners or
      transparent margins): composite transparent pixels onto the card's own interior median
      background luminance so transparent corners and corner borders never invert.
    """
    has_alpha = img.mode in ("RGBA", "LA", "PA") or (img.mode == "P" and "transparency" in img.info)
    if not has_alpha:
        gray = img.convert("L")
        cand, _bg = _bg_contrast_fg(gray)
        return cand if cand is not None else Image.new("L", gray.size, 0)

    rgba = img.convert("RGBA")
    alpha = rgba.getchannel("A")
    lum_im = rgba.convert("L")
    ahist = alpha.histogram()
    total_px = max(1, rgba.width * rgba.height)
    opaque_cnt = sum(ahist[128:])
    vis_cnt = sum(ahist[40:])
    if vis_cnt == 0:
        return Image.new("L", rgba.size, 0)

    p05_a = _hist_percentile(ahist, 0, 0.05)
    med_a = _hist_percentile(ahist, 0, 0.50)
    p95_vis_a = _hist_percentile(ahist, 40, 0.95)
    bg_trans_cnt = sum(ahist[:20])

    # Flat uniform alpha across the whole canvas with zero transparent pixels (e.g. uniform
    # alpha=45/80/180 fog sheet): alpha carries zero shape information -> extract RGB contrast
    # only, returning empty if the image is a blank uniform sheet (never fills the screen!).
    if bg_trans_cnt == 0 and (p95_vis_a - p05_a) < 20:
        cand, _bg = _bg_contrast_fg(lum_im)
        return cand if cand is not None else Image.new("L", rgba.size, 0)

    # Detect substantial solid non-transparent regions (>=20% of canvas via 23x23 neighborhood
    # density). Distinguishes uniform semi-transparent fog/veil sheets (regardless of 0%, 1%,
    # 15%, or 25% transparent margins!) from sparse thin line-art strokes (where solid_vis_px ~ 0).
    vis20_mask = alpha.point(lambda a: 255 if a >= 20 else 0)
    solid_vis = vis20_mask.filter(ImageFilter.BoxBlur(11)).point(lambda v: 255 if v >= 242 else 0)
    solid_vis_px = solid_vis.histogram()[255]
    fog_alpha_floor = 0
    stroke_peak_a = p95_vis_a
    if solid_vis_px >= total_px * 0.20:
        sa_hist = alpha.histogram(mask=solid_vis)
        p05_sa = _hist_percentile(sa_hist, 0, 0.05)
        p95_sa = _hist_percentile(sa_hist, 0, 0.95)
        above_thr = min(255, p95_sa + 30)
        above_px = sum(ahist[above_thr:])
        if p95_sa < 200 and ((p95_sa - p05_sa) < 20 or above_px < total_px * 0.002):
            # Large uniform/semi-uniform translucent sheet detected (fog, smooth alpha gradient or
            # noise veil; 0..60% transparent margin). On smooth gradients/veils p95_sa sits near the
            # top of the sheet's own alpha ramp, so NO pixel population exists at p95_sa+30 -> never
            # stretch that ramp into solid blocks. Only subtract the alpha floor when a genuinely
            # separate high-alpha stroke layer (>=0.2% of canvas at alpha>=p95_sa+30) sits on top;
            # otherwise extract RGB contrast only (uniform fog/gradient -> empty 0).
            if above_px >= total_px * 0.002:
                fog_alpha_floor = p95_sa
                stroke_peak_a = _hist_percentile(ahist, above_thr, 0.90)
            else:
                card_bg = _masked_median_lum(lum_im, solid_vis)
                if card_bg is None:
                    return Image.new("L", rgba.size, 0)
                comp_bg = Image.new("RGBA", rgba.size, (card_bg, card_bg, card_bg, 255))
                gray = Image.alpha_composite(comp_bg, rgba).convert("L")
                cand, _bg = _bg_contrast_fg(gray, bg_hint=card_bg)
                if cand is not None:
                    # Compensate for alpha-composite attenuation (p95_sa/255) on translucent cards
                    sa = max(40, p95_sa)
                    cand = cand.point(lambda v, s=sa: min(255, (v * 255) // s))
                    if sum(cand.histogram()[58:]) >= total_px * 0.002:
                        return cand
                return Image.new("L", rgba.size, 0)

    # Use percentile-derived visibility threshold so 1 stray alpha>=128 noise pixel never
    # hijacks median luminance or breaks soft-alpha line art (e.g. alpha=80..120 strokes).
    vis_thr = (fog_alpha_floor + 30) if fog_alpha_floor >= 20 else max(40, p95_vis_a // 2)
    vis_mask = alpha.point(lambda a, t=vis_thr: 255 if a >= t else 0)
    core_mask = alpha.point(lambda a: 255 if a >= 128 else 0)

    def alpha_fg() -> Image.Image:
        med = _masked_median_lum(lum_im, vis_mask)
        if med is None:
            return Image.new("L", rgba.size, 0)
        if med < 140:
            tone = lum_im.point(lambda v: max(89, 255 - v))
        else:
            tone = lum_im.point(lambda v: max(89, v))
        eff_alpha = alpha
        floor_a = fog_alpha_floor if fog_alpha_floor >= 20 else (
            p05_a if (p05_a >= 20 and solid_vis_px < total_px * 0.20) else 0
        )
        if floor_a >= 20 and (stroke_peak_a - floor_a) >= 20:
            # Subtract uniform translucent haze floor when opaque/stronger strokes sit atop a fog veil
            span = max(1, stroke_peak_a - floor_a)
            eff_alpha = alpha.point(lambda a, fl=floor_a, sp=span: 0 if a <= fl else min(255, ((a - fl) * 255) // sp))
        elif p95_vis_a < 180 and solid_vis_px < total_px * 0.20 and (bg_trans_cnt >= total_px * 0.20 or (p95_vis_a - med_a) >= 30):
            # Sparse soft semi-transparent line-art only (solid sheets were already handled above;
            # immune to stray alpha>=128 pixels via p95_vis_a).
            scale_den = max(40, p95_vis_a)
            eff_alpha = alpha.point(lambda a, sd=scale_den: min(255, (a * 255) // sd))
        return ImageChops.multiply(eff_alpha, tone)

    # Pixels whose 23x23 neighborhood is >=95% opaque belong to a solid card surface,
    # never to thin line-art strokes (even 20px-wide strokes fall below this density).
    fg = None
    if opaque_cnt > 0:
        local_den = core_mask.filter(ImageFilter.BoxBlur(11))
        solid_core = local_den.point(lambda v: 255 if v >= 242 else 0)
        solid_px = solid_core.histogram()[255]
        # Require a genuinely substantial uniform card body (>=20% of canvas) so transparent-bg
        # illustrations with small filled hair/clothes regions never get misclassified as a card.
        if solid_px >= total_px * 0.20:
            card_bg = _masked_median_lum(lum_im, solid_core)
            if card_bg is not None:
                shist = lum_im.histogram(mask=solid_core)
                uniform_px = sum(shist[max(0, card_bg - 30) : min(256, card_bg + 31)])
                if uniform_px >= solid_px * 0.60:
                    comp_bg = Image.new("RGBA", rgba.size, (card_bg, card_bg, card_bg, 255))
                    gray = Image.alpha_composite(comp_bg, rgba).convert("L")
                    cand, _bg = _bg_contrast_fg(gray, bg_hint=card_bg)
                    if cand is not None:
                        strong_px = sum(cand.histogram()[58:])
                        # Fallback guard: if card extraction found almost nothing (e.g. very thick
                        # strokes misclassified as solid surface), fall back to alpha*luminance.
                        if strong_px >= total_px * 0.002:
                            fg = cand
    if fg is None:
        fg = alpha_fg()
    return fg


def image_to_mask_2bit(img: Image.Image, portrait: str = "auto") -> tuple[bytes, int]:
    img = ImageOps.exif_transpose(img)
    use_portrait = (portrait == "on") or (portrait == "auto" and img.height > img.width)
    flags = ZPP_FLAG_PORTRAIT_SRC if use_portrait else 0
    if use_portrait:
        img = img.rotate(-90, expand=True)

    fg = _extract_foreground_l(img)

    # Preserve thin lines on large downscales
    ratio = min(ZPP_W / max(1, fg.width), ZPP_H / max(1, fg.height))
    if ratio < 0.65:
        fg = fg.filter(ImageFilter.MaxFilter(3))

    nw = max(1, int(round(fg.width * ratio)))
    nh = max(1, int(round(fg.height * ratio)))
    resized = fg.resize((nw, nh), Image.Resampling.LANCZOS)
    canvas = Image.new("L", (ZPP_W, ZPP_H), 0)
    canvas.paste(resized, ((ZPP_W - nw) // 2, (ZPP_H - nh) // 2))

    # Quantize to 2-bit dual layer (val=2 main contour, val=3 fine structure, val=1 1px outline)
    if np is not None:
        arr = np.asarray(canvas, dtype=np.uint8)
        pix = np.zeros((ZPP_H, ZPP_W), dtype=np.uint8)
        pix[arr >= 58] = 3
        pix[arr >= 140] = 2
        core = pix == 2
        nbr = np.zeros_like(core)
        nbr[1:, :] |= core[:-1, :]
        nbr[:-1, :] |= core[1:, :]
        nbr[:, 1:] |= core[:, :-1]
        nbr[:, :-1] |= core[:, 1:]
        pix[(pix == 0) & nbr] = 1
        return pix.tobytes(), flags

    raw = canvas.tobytes()
    pix = bytearray(ZPP_PIXELS)
    for idx, v in enumerate(raw):
        if v >= 140:
            pix[idx] = 2
        elif v >= 58:
            pix[idx] = 3
    for y in range(1, ZPP_H - 1):
        row = y * ZPP_W
        for x in range(1, ZPP_W - 1):
            p = row + x
            if pix[p] == 0 and (pix[p - 1] == 2 or pix[p + 1] == 2 or pix[p - ZPP_W] == 2 or pix[p + ZPP_W] == 2):
                pix[p] = 1
    return bytes(pix), flags


def parse_bundle(blob: bytes) -> list[dict]:
    if len(blob) < ZPP_HEADER_SIZE or blob[:8] != ZPP_MAGIC:
        raise ValueError("Invalid ZPPOS01 magic")
    if len(blob) > ZPP_MAX_BYTES:
        raise ValueError(
            f"Bundle size {len(blob):,} B exceeds pose.s5p 512 KiB cache cap ({ZPP_MAX_BYTES:,} B); "
            "split into smaller packs (camera ignores oversized files)"
        )
    ver, count, w, h, _, flags, _, hcrc = struct.unpack_from("<IHHHHI I I", blob, 8)
    if ver != ZPP_VERSION or w != ZPP_W or h != ZPP_H:
        raise ValueError(f"Unsupported ZPPOS01 header: ver={ver}, {w}x{h}")
    if (zlib.crc32(blob[:28]) & 0xFFFFFFFF) != hcrc:
        raise ValueError("Header CRC32 mismatch")
    if count == 0 or count > ZPP_MAX_ITEMS:
        raise ValueError(f"Entry count {count} out of camera-supported range 1..{ZPP_MAX_ITEMS}")
    table_end = ZPP_HEADER_SIZE + count * ZPP_ENTRY_SIZE
    if table_end > len(blob):
        raise ValueError(f"Truncated entry table: need {table_end} B, file is {len(blob)} B")
    items = []
    for i in range(count):
        off = ZPP_HEADER_SIZE + i * ZPP_ENTRY_SIZE
        raw_name, cat, eflags, ang, _, doff, dlen, dcrc = struct.unpack_from("<32sBBBBIII", blob, off)
        name = raw_name.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        if doff < table_end or doff > len(blob) or dlen == 0 or dlen > (len(blob) - doff):
            raise ValueError(f"Entry #{i} ({name}) data range out of bounds: off={doff}, len={dlen}, size={len(blob)}")
        payload = blob[doff : doff + dlen]
        if dcrc and (zlib.crc32(payload) & 0xFFFFFFFF) != dcrc:
            raise ValueError(f"Entry #{i} ({name}) CRC32 mismatch")
        pix = rle_decode_2bit(payload)
        items.append({
            "index": i, "name": name, "category": cat, "flags": eflags,
            "angle": ang, "rle_len": dlen, "crc32": dcrc, "pixels": pix,
        })
    return items


def write_bundle(entries: list[tuple[str, int, int, int, bytes]], out_path: pathlib.Path) -> None:
    count = len(entries)
    if count == 0 or count > ZPP_MAX_ITEMS:
        raise ValueError(f"Entry count {count} out of range 1..{ZPP_MAX_ITEMS}")
    table_end = ZPP_HEADER_SIZE + count * ZPP_ENTRY_SIZE
    hdr_wo_crc = struct.pack("<8sIHHHHII", ZPP_MAGIC, ZPP_VERSION, count, ZPP_W, ZPP_H, 0, 0, 0)
    hdr = hdr_wo_crc + struct.pack("<I", zlib.crc32(hdr_wo_crc) & 0xFFFFFFFF)

    etab = bytearray()
    blobs = bytearray()
    cur_off = table_end
    for name, cat, flags, ang, rle in entries:
        dcrc = zlib.crc32(rle) & 0xFFFFFFFF
        etab.extend(struct.pack("<32sBBBBIII", utf8_pad(name, 32), cat, flags, ang, 0, cur_off, len(rle), dcrc))
        blobs.extend(rle)
        cur_off += len(rle)

    full = hdr + bytes(etab) + bytes(blobs)
    if len(full) > ZPP_MAX_BYTES:
        raise ValueError(
            f"Bundle size {len(full):,} B exceeds pose.s5p 512 KiB cache cap ({ZPP_MAX_BYTES:,} B); "
            f"split into fewer/simpler entries (camera ignores files larger than 512 KiB)"
        )
    # Final round-trip verification before touching the output path
    parse_bundle(full)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(full)
    print(f"[OK] Wrote {out_path} ({count} poses, {len(full):,} B)")


NAMES_TEMPLATE_TEXT = """# pose.s5p 包显示名自定义表 — NAMES.TXT
# 放置位置：SD 卡 A:\\POSES\\NAMES.TXT 或 B:\\POSES\\NAMES.TXT
#   严格按盘符隔离：A 盘的 NAMES.TXT 只改 A:\\POSES\\ 下的包，不影响 B 盘同名包。
# 格式：每行一条「8.3文件名 = 显示名」，例如：
#     CUTE = 清甜少女
#     MZ301.ZPP = 主卷精选
# 规则说明：
#   1. 左侧键名：包文件主名（FAT32 8.3 英文大写最稳，大小写均可，.ZPP 后缀可写可不写）。
#   2. 右侧显示名：最多 23 字节的 UTF-8 文本（约 7 个汉字；超长在完整汉字边界自动截断）。
#   3. 编码必须保存为「UTF-8」！Windows 记事本「另存为」编码下拉框请选 UTF-8，不要选 ANSI(GBK)。
#      非 UTF-8 / 乱码 / 控制字符 / 非法代理项字节会被自动拒绝，安全回退默认中文名。
#   4. 以 # 开头的行为注释；值后面用「空格 + #」也可写行尾注释（会被自动去掉）。
#      例：MZ301 = 主卷精选 # 这是我的备注
#   5. 修改保存后，重启插件或重新开关一次插件触发重扫即可生效（重启相机必生效）。
#   6. 文件总大小建议控制在 4 KB 以内（超出 4095 B 的部分按完整行截断，残缺尾行自动忽略）。
#
# 内置默认中文名（未在下方取消注释时自动使用，无需重复配置）：
#   CUTE -> 清甜少女    QUEEN -> 飒爽御姐    HFMENG -> 汉服萌系    HFYA -> 汉服温婉
#   INSN1 -> 室内全身   INSN2 -> 室内半身    SPRING -> 室外春景    SUMMER -> 室外夏景
#   WINTER -> 室外冬雪  BODY1 -> 素体线稿A   BODY2 -> 素体线稿B    MZ301..MZ399 -> 美姿3-01..美姿3-99
#   其它文件名默认显示英文文件名本身；如需自定义，去掉下面行首的「# 」改成你想要的名字即可：
#
# CUTE = 清甜少女
# QUEEN = 飒爽御姐
# HFMENG = 汉服萌系
# HFYA = 汉服温婉
# INSN1 = 室内全身
# INSN2 = 室内半身
# SPRING = 室外春景
# SUMMER = 室外夏景
# WINTER = 室外冬雪
# BODY1 = 素体线稿A
# BODY2 = 素体线稿B
# MZ301 = 美姿3-01
"""


def write_names_template(out_dir: pathlib.Path, overwrite: bool = False) -> pathlib.Path:
    """Write NAMES.TXT alias template into a POSES directory without clobbering user edits."""
    out_dir.mkdir(parents=True, exist_ok=True)
    dst = out_dir / "NAMES.TXT"
    if dst.exists() and not overwrite:
        return dst
    dst.write_bytes(NAMES_TEMPLATE_TEXT.encode("utf-8").replace(b"\n", b"\r\n"))
    return dst


def cmd_pack(args: argparse.Namespace) -> int:
    out_p = pathlib.Path(args.output)
    validate_83_filename(out_p)
    in_dir = pathlib.Path(args.input_dir)
    if not in_dir.is_dir():
        raise ValueError(f"Input directory does not exist: {in_dir}")
    files = sorted(p for p in in_dir.rglob("*") if p.is_file() and p.suffix.lower() in SUPPORTED_EXTS)
    if not files:
        raise ValueError(f"No images found in {in_dir}")
    if len(files) > ZPP_MAX_ITEMS:
        raise ValueError(f"Found {len(files)} images, exceeding camera limit of {ZPP_MAX_ITEMS} per pack; split into multiple packs")
    rels = [fp.relative_to(in_dir) for fp in files]
    stems = [fp.stem for fp in files]
    rel_parents = [rel.parent.as_posix() for rel in rels]
    entry_names = build_pack_entry_names(stems, rel_parents)
    entries = []
    for fp, rel, ename in zip(files, rels, entry_names):
        with Image.open(fp) as im:
            pix, flg = image_to_mask_2bit(im, portrait=args.portrait)
        rle = rle_encode_2bit(pix)
        entries.append((ename, infer_cat(rel), flg, infer_angle(fp.stem), rle))
    write_bundle(entries, out_p)
    tpl = write_names_template(out_p.parent)
    print(f"[OK] NAMES.TXT alias template at {tpl} (existing file kept if present)")
    return 0


def cmd_convert(args: argparse.Namespace) -> int:
    src_p = pathlib.Path(args.input)
    out_p = pathlib.Path(args.output)
    validate_83_filename(out_p)
    blob = src_p.read_bytes()
    items = parse_bundle(blob)  # validates size cap, count 1..128, table/data bounds, CRC32 and RLE
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_bytes(blob)
    print(f"[OK] Verified {len(items)} poses and exported FAT32 8.3 pack -> {out_p} ({len(blob):,} B)")
    tpl = write_names_template(out_p.parent)
    print(f"[OK] NAMES.TXT alias template at {tpl} (existing file kept if present)")
    return 0


def safe_preview_stem(name: str) -> str:
    """Sanitize a bundle entry name into a Windows-safe filename fragment (no ':', '/', ADS, trailing dots)."""
    s = re.sub(r"[^A-Za-z0-9_.-]+", "_", name).strip("._ ")
    s = s[:48].rstrip("._ ")
    return s or "pose"


def cmd_verify(args: argparse.Namespace) -> int:
    p = pathlib.Path(args.bundle)
    items = parse_bundle(p.read_bytes())
    dump = pathlib.Path(args.dump_dir) if args.dump_dir else None
    if dump:
        # Write previews BEFORE printing [PASS] so export failures never follow a PASS banner
        dump.mkdir(parents=True, exist_ok=True)
        for it in items:
            pal = [(0, 0, 0, 0), (16, 16, 16, 110), (255, 179, 22, 200), (255, 179, 22, 130)]
            im = Image.new("RGBA", (ZPP_W, ZPP_H))
            im.putdata([pal[v] for v in it["pixels"]])
            if it["flags"] & ZPP_FLAG_PORTRAIT_SRC:
                im = im.rotate(90, expand=True)
            im.save(dump / f"{it['index']:02d}_{safe_preview_stem(it['name'])}.png")
    print(f"[PASS] {p.name}: {len(items)} poses verified (ZPPOS01 CRC32 + RLE OK, camera-compatible limits)")
    for it in items:
        cname = CAT_NAMES.get(it["category"], "?")
        aname = ANG_NAMES.get(it["angle"], "?")
        print(f"  #{it['index']:02d} {it['name']:<24} cat={cname} ang={aname} rle={it['rle_len']}B")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Lumix S5 pose.s5p ZPPOS01 (.ZPP) 打包与转换工具")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_pack = sub.add_parser("pack", help="将 PNG/JPG 线稿目录打包为 FAT32 8.3 .ZPP")
    p_pack.add_argument("input_dir")
    p_pack.add_argument("-o", "--output", required=True)
    p_pack.add_argument("--portrait", default="auto", choices=("auto", "on", "off"))
    p_pack.set_defaults(func=cmd_pack)

    p_conv = sub.add_parser("convert", help="校验并将 ZVE10 .zppose 转为 S5 .ZPP")
    p_conv.add_argument("input")
    p_conv.add_argument("-o", "--output", required=True)
    p_conv.set_defaults(func=cmd_convert)

    p_ver = sub.add_parser("verify", help="校验 .ZPP/.zppose 并可选导出预览图")
    p_ver.add_argument("bundle")
    p_ver.add_argument("--dump-dir", default="")
    p_ver.set_defaults(func=cmd_verify)

    p_names = sub.add_parser("names-template", help="在 POSES 目录生成中文包名映射 NAMES.TXT 模板")
    p_names.add_argument("output_dir")
    p_names.add_argument("--force", action="store_true", help="覆盖已存在的 NAMES.TXT")
    p_names.set_defaults(
        func=lambda a: (print(f"[OK] {write_names_template(pathlib.Path(a.output_dir), a.force)}") or 0)
    )

    ns = ap.parse_args(argv)
    try:
        return ns.func(ns)
    except (ValueError, OSError, struct.error) as exc:
        print(f"[ERR] {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
