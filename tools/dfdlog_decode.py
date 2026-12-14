#!/usr/bin/env python3
"""Decode A:\\DFD\\Dnnnn.BIN logs written by the dfdlog.s5p plugin.

Record layout (384 bytes, little-endian):

   0  u32 magic "DFDR"
   4  u16 version
   6  u16 record bytes
   8  u32 sequence
  12  u32 camera tick (ms)
  16  u32 focus distance (mm)
  20  i16 aperture, APEX Q8  (N = 2**(av/512))
  22  u16 focal length (0.1 mm)
  24  u8  live-view mode
  25  u8  video-mode flag
  26  u8  movie-recording flag
  27  u8  annotation distance (10 cm units, 0 = none)
  28  u16 scene id
  30  u16 valid cells
  32  u8[345] 23x15 depth codes (0x1F = no output)
 377  u32 CRC32 over bytes 0..376

Usage:
    python tools/dfdlog_decode.py D0001.BIN                 # summary + CSV
    python tools/dfdlog_decode.py D0001.BIN --csv out.csv
    python tools/dfdlog_decode.py D0001.BIN --grid          # also 23x15 grid CSV
    python tools/dfdlog_decode.py D0001.BIN --strict        # reject bad CRC
"""
from __future__ import annotations

import argparse
import csv
import struct
import sys
from pathlib import Path

REC_BYTES = 384
REC_MAGIC = 0x52444644
CRC_OFF = 377
MAP_OFF = 32
MAP_W, MAP_H = 23, 15
INVALID = 0x1F


def crc32_ieee(data: bytes) -> int:
    c = 0xFFFFFFFF
    for b in data:
        c ^= b
        for _ in range(8):
            c = (0xEDB88320 ^ (c >> 1)) if (c & 1) else (c >> 1)
    return c ^ 0xFFFFFFFF


def parse(path: Path) -> tuple[list[dict], int, int, int]:
    raw = path.read_bytes()
    recs: list[dict] = []
    bad_crc = 0
    bad_hdr = 0
    trailing = len(raw) % REC_BYTES
    for off in range(0, len(raw) - REC_BYTES + 1, REC_BYTES):
        rec = raw[off:off + REC_BYTES]
        magic, ver, rbytes = struct.unpack_from("<IHH", rec, 0)
        if magic != REC_MAGIC or ver != 1 or rbytes != REC_BYTES:
            bad_hdr += 1
            continue
        crc = struct.unpack_from("<I", rec, CRC_OFF)[0]
        if crc != crc32_ieee(rec[:CRC_OFF]):
            bad_crc += 1
            continue
        seq, tick, focus_mm = struct.unpack_from("<III", rec, 8)
        av_q8, focal_01 = struct.unpack_from("<hH", rec, 20)
        mode, video, mrec, label10 = rec[24], rec[25], rec[26], rec[27]
        scene, valid = struct.unpack_from("<HH", rec, 28)
        grid = [[rec[MAP_OFF + r * MAP_W + c] for c in range(MAP_W)] for r in range(MAP_H)]
        cells = [v for row in grid for v in row if v != INVALID and v <= 30]
        recs.append({
            "seq": seq, "tick_ms": tick, "focus_mm": focus_mm,
            "av_q8": av_q8, "f_number": 2.0 ** (av_q8 / 512.0),
            "focal_mm": focal_01 / 10.0,
            "mode": mode, "video": video, "movie_rec": mrec,
            "label_cm": label10 * 10, "scene": scene, "valid": valid,
            "mean_code": (sum(cells) / len(cells)) if cells else 0.0,
            "min_code": min(cells) if cells else 0,
            "max_code": max(cells) if cells else 0,
            "grid": grid,
        })
    return recs, bad_crc, bad_hdr, trailing


def main() -> int:
    ap = argparse.ArgumentParser(description="Decode dfdlog.s5p SD logs")
    ap.add_argument("bin", type=Path, help="A:\\DFD\\Dnnnn.BIN copied from the card")
    ap.add_argument("--csv", type=Path, default=None, help="CSV output (default: alongside input)")
    ap.add_argument("--grid", action="store_true", help="Also write a 23x15 grid CSV")
    ap.add_argument("--strict", action="store_true", help="Fail on any bad record")
    args = ap.parse_args()

    if not args.bin.is_file():
        print(f"not found: {args.bin}", file=sys.stderr)
        return 2

    recs, bad_crc, bad_hdr, trailing = parse(args.bin)
    if not recs:
        print("no valid records", file=sys.stderr)
        return 3
    if args.strict and (bad_crc or bad_hdr or trailing):
        print(f"strict: bad_crc={bad_crc} bad_hdr={bad_hdr} trailing={trailing}",
              file=sys.stderr)
        return 4

    csv_path = args.csv or args.bin.with_suffix(".csv")
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["seq", "t_s", "focus_mm", "f_number", "focal_mm",
                    "mode", "video", "movie_rec", "label_cm", "scene",
                    "valid", "mean_code", "min_code", "max_code"])
        t0 = recs[0]["tick_ms"]
        for r in recs:
            w.writerow([r["seq"], f"{(r['tick_ms'] - t0) / 1000.0:.3f}",
                        r["focus_mm"], f"{r['f_number']:.2f}", f"{r['focal_mm']:.1f}",
                        r["mode"], r["video"], r["movie_rec"], r["label_cm"], r["scene"],
                        r["valid"], f"{r['mean_code']:.2f}", r["min_code"], r["max_code"]])

    if args.grid:
        grid_path = csv_path.with_name(csv_path.stem + "_grid.csv")
        with grid_path.open("w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["seq"] + [f"c{c}" for c in range(MAP_W)])
            for r in recs:
                for row_idx, row in enumerate(r["grid"]):
                    w.writerow([f"{r['seq']}:r{row_idx}"] + [("" if v == INVALID else v) for v in row])
        print(f"grid -> {grid_path}")

    t0 = recs[0]["tick_ms"]
    span = (recs[-1]["tick_ms"] - t0) / 1000.0
    # 0 means "lens reports nothing"; 0x7FFFFFFF is the firmware's invalid
    # sentinel. Neither is a measurable distance, so keep them out of the
    # range summary (the raw value still stays in the CSV).
    focus = [r["focus_mm"] for r in recs if 0 < r["focus_mm"] < 100000]
    print(f"records      : {len(recs)}  (bad crc {bad_crc}, bad header {bad_hdr}, "
          f"trailing {trailing} B)")
    print(f"span         : {span:.1f} s")
    if focus:
        print(f"focus range  : {min(focus)} .. {max(focus)} mm")
    print(f"apertures    : {', '.join(sorted({f'{r['f_number']:.1f}' for r in recs}))}")
    print(f"focal lengths: {', '.join(sorted({f'{r['focal_mm']:.0f}' for r in recs}))} mm")
    print(f"valid cells  : min {min(r['valid'] for r in recs)}, max {max(r['valid'] for r in recs)}")
    print(f"csv -> {csv_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
