#!/usr/bin/env python3
"""Convert any JPG/PNG/WebP image into a DC-S5 Luminol Official Menu Wallpaper (.S5B).

Outputs a 16-byte S5BG v2 header + native 1:1 960x640 top-down RGB565 pixel stream
(1,228,816 B = 1.17 MiB) ready for the 1.42 MiB 07_postboot3 tail cave
(0x07D7C000..0x07EE6FFF) used by menu_bg.s5p.

Usage:
  python3 tools/make_bg.py photo.jpg 01.S5B
  # Copy to SD card: A:\\BG\\01.S5B .. A:\\BG\\08.S5B
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path
from PIL import Image, ImageOps

S5_BG_MAGIC = 0x47423553  # "S5BG"
S5_BG_FMT_RGB565 = 2
BG_W = 960
BG_H = 640


def main() -> None:
    ap = argparse.ArgumentParser(description="Convert image to DC-S5 official menu 960x640 RGB565 wallpaper (.S5B)")
    ap.add_argument("src", type=Path, help="Input image (.jpg/.png/.webp)")
    ap.add_argument("dst", type=Path, help="Output .S5B file (e.g. 01.S5B)")
    args = ap.parse_args()

    stem, ext = args.dst.stem, args.dst.suffix.lstrip(".")
    if not (1 <= len(stem) <= 8 and len(ext) <= 3 and all(c.isalnum() or c in "_-" for c in stem + ext)):
        print(
            f"[WARN] Output filename '{args.dst.name}' violates strict FAT32 8.3 (<=8 stem, <=3 ext)! "
            f"Use e.g. 01.S5B..08.S5B for camera SD card."
        )

    img = ImageOps.exif_transpose(Image.open(args.src)).convert("RGB")
    img = ImageOps.fit(img, (BG_W, BG_H), method=Image.Resampling.LANCZOS)
    rgb = img.tobytes()
    out = bytearray(BG_W * BG_H * 2)
    j = 0
    for i in range(0, len(rgb), 3):
        r, g, b = rgb[i], rgb[i + 1], rgb[i + 2]
        p = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        out[j] = p & 0xFF
        out[j + 1] = (p >> 8) & 0xFF
        j += 2

    hdr = struct.pack("<IHHII", S5_BG_MAGIC, BG_W, BG_H, S5_BG_FMT_RGB565, 0)
    args.dst.parent.mkdir(parents=True, exist_ok=True)
    args.dst.write_bytes(hdr + bytes(out))
    print(f"[OK] Generated {args.dst} ({BG_W}x{BG_H} RGB565, {len(hdr) + len(out):,} B -> 1.42 MiB PB3 cave)")


if __name__ == "__main__":
    main()
