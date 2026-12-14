#!/usr/bin/env python3
"""Fit the DFD log-depth slope from dfdlog captures without known distances.

Method
------
For a static scene, an object at distance d gets code

    c = 8 + b * log2(d / df)

where df is the lens focus distance (recorded in every frame). Changing the
focus from df1 to df2 shifts every valid cell by the same amount:

    c2 - c1 = -b * log2(df2 / df1)

so b can be solved from a focus pull alone; no tape measure is needed.

The script finds stable focus segments in one or more .BIN logs, compares
segment pairs that share the same focal length and aperture, and reports the
implied slope together with a consistency figure (MAD). A wide spread means
the scene or framing moved, and the pair must be discarded.

Usage:
    python tools/dfdlog_fit.py D0001.BIN [D0002.BIN ...]
    python tools/dfdlog_fit.py *.BIN --min-cells 40 --min-frames 3
"""
from __future__ import annotations

import argparse
import math
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dfdlog_decode import parse  # noqa: E402

INVALID = 0x1F


def flat(grid):
    return [v for row in grid for v in row]


def segments(recs, min_frames: int, tol: float = 0.03):
    """Cluster frames by focus distance inside one (scene, focal, aperture) group.

    A controlled focus pull dwells at two or three positions; AF hunting
    produces many tiny clusters that are filtered out by min_frames. Frames
    from different scenes/zooms/apertures must never share a segment.
    """
    valid = [r for r in recs if 0 < r["focus_mm"] < 100000]
    valid.sort(key=lambda r: (
        r["scene"], round(r["focal_mm"], 1), round(r["f_number"], 2), r["focus_mm"]
    ))

    def group_key(r):
        return (r["scene"], round(r["focal_mm"], 1), round(r["f_number"], 2))

    out = []
    cur = []
    cur_key = None
    for r in valid:
        key = group_key(r)
        if cur and key != cur_key:
            if len(cur) >= min_frames:
                out.append(cur)
            cur = []
        cur_key = key
        if not cur:
            cur = [r]
            continue
        mean = sum(x["focus_mm"] for x in cur) / len(cur)
        if abs(r["focus_mm"] - mean) <= mean * tol:
            cur.append(r)
        else:
            if len(cur) >= min_frames:
                out.append(cur)
            cur = [r]
    if len(cur) >= min_frames:
        out.append(cur)
    return out


def segment_key(seg):
    fds = [r["focus_mm"] for r in seg]
    focals = [r["focal_mm"] for r in seg]
    avs = [r["f_number"] for r in seg]
    return (
        statistics.median(fds),
        statistics.median(focals),
        statistics.median(avs),
    )


MIN_CELLS_PER_PAIR = 10


def compare(a, b, min_cells: int, min_pairs: int):
    """Median code shift for cells valid in both segments.

    Each frame pair contributes one median; the pair medians are then
    aggregated. This prevents a single frame pair with a few cells from
    masquerading as many independent samples.
    """
    pair_medians = []
    total_cells = 0
    for ra in a:
        fa = flat(ra["grid"])
        for rb in b:
            fb = flat(rb["grid"])
            diffs = []
            for i in range(len(fa)):
                if fa[i] == INVALID or fb[i] == INVALID:
                    continue
                if fa[i] > 30 or fb[i] > 30:
                    continue
                diffs.append(fb[i] - fa[i])
            if len(diffs) < MIN_CELLS_PER_PAIR:
                continue
            total_cells += len(diffs)
            pair_medians.append(statistics.median(diffs))
    if (total_cells < min_cells or len(pair_medians) < min_pairs or
            min(len(a), len(b)) < min_pairs):
        return None
    med = statistics.median(pair_medians)
    mad = statistics.median(abs(d - med) for d in pair_medians)
    return med, mad, total_cells, len(pair_medians)


def main() -> int:
    ap = argparse.ArgumentParser(description="Fit DFD log-depth slope from focus pulls")
    ap.add_argument("bins", nargs="+", type=Path)
    ap.add_argument("--min-frames", type=int, default=3)
    ap.add_argument("--min-cells", type=int, default=30)
    ap.add_argument("--min-pairs", type=int, default=3,
                    help="require this many independent frame pairs")
    ap.add_argument("--max-mad", type=float, default=0.5,
                    help="reject pairs whose median absolute deviation exceeds this")
    args = ap.parse_args()

    results = []
    for path in args.bins:
        if not path.is_file():
            print(f"skip (missing): {path}", file=sys.stderr)
            continue
        recs, bad_crc, bad_hdr, trailing = parse(path)
        if not recs:
            print(f"skip (no records): {path}", file=sys.stderr)
            continue
        segs = segments(recs, args.min_frames)
        keys = [segment_key(s) for s in segs]
        print(f"\n{path.name}: {len(recs)} records, {len(segs)} stable segments"
              f" (bad crc {bad_crc}, bad hdr {bad_hdr}, trailing {trailing} B)")
        for i, (seg, (fd, focal, av)) in enumerate(zip(segs, keys)):
            print(f"  seg{i}: fd={fd:.0f} mm  focal={focal:.0f} mm  f/{av:.1f}"
                  f"  frames={len(seg)}")

        for i in range(len(segs)):
            for j in range(i + 1, len(segs)):
                fd1, f1, a1 = keys[i]
                fd2, f2, a2 = keys[j]
                if fd2 == fd1:
                    continue
                if max(fd1, fd2) / min(fd1, fd2) < 1.15:
                    continue  # too little focus change to resolve the slope
                if abs(f1 - f2) > 1.0:
                    continue
                if abs(a1 - a2) > 0.15:
                    continue
                c = compare(segs[i], segs[j], args.min_cells, args.min_pairs)
                if c is None:
                    continue
                med, mad, n, pairs = c
                b = -med / math.log2(fd2 / fd1)
                ok = mad <= args.max_mad
                results.append((path.name, fd1, fd2, f1, med, mad, n, b, ok))
                print(f"  pair {i}-{j}: fd {fd1:.0f}->{fd2:.0f}  dc={med:+.2f}"
                      f"  MAD={mad:.2f}  pairs={pairs} cells={n}  b={b:+.2f}"
                      f"  {'OK' if ok else 'REJECT (scene moved?)'}")

    good = [r for r in results if r[8]]
    print("\n=== summary ===")
    if not good:
        print("No consistent pair found. Collect a static-scene focus pull:"
              "\n  tripod, fixed zoom/aperture, focus near -> hold 5-10 s,"
              "\n  focus far -> hold 5-10 s, do not move the camera.")
        return 1
    bs = sorted(r[7] for r in good)
    print(f"consistent pairs: {len(good)}")
    print(f"slope b: median {statistics.median(bs):.2f}"
          f"  min {min(bs):.2f}  max {max(bs):.2f}")
    print("expected b ~= 4.5 if the 1-code = 0.22-stop model holds")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
