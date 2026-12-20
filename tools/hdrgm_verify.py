#!/usr/bin/env python3
"""
Luminol HDR Gain Map (ISO/TS 21496-1 + Ultra HDR + Panasonic MPF) Inspector & PC Verifier.

Zero third-party dependencies (Python 3 stdlib only).

Usage:
  # Inspect any Gain Map HDR JPEG (checks MPF offsets, SOI..EOI bounds, ISO 21496-1 & XMP):
  python3 tools/hdrgm_verify.py --inspect sample_hdrgm.jpg

  # Inject a synthetic gradient Gain Map into a stock Panasonic DC-S5 .JPG to test both
  # iPhone (iOS 18+ XDR highlight activation) and DC-S5 camera playback/zoom compatibility:
  python3 tools/hdrgm_verify.py --inject P1000001.JPG HDRGM_TEST.JPG --stops 3.0
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

ISO_URN = b"urn:iso:std:iso:ts:21496:-1\x00"
XMP_HDR = b"http://ns.adobe.com/xap/1.0/\x00"


def iter_jpeg_segments(data: bytes, start: int = 0):
    if len(data) < start + 2 or data[start:start + 2] != b"\xff\xd8":
        raise ValueError(f"Not a JPEG SOI at offset 0x{start:X}")
    pos = start + 2
    while pos + 4 <= len(data):
        if data[pos] != 0xFF:
            break
        seg_start = pos
        while pos < len(data) and data[pos] == 0xFF:
            pos += 1
        if pos >= len(data):
            break
        marker = data[pos]
        pos += 1
        if marker == 0xDA:  # SOS
            yield seg_start, marker, b"", pos
            break
        if marker in (0xD9, 0x00):
            break
        if 0xD0 <= marker <= 0xD7:
            continue
        seg_len = struct.unpack_from(">H", data, pos)[0]
        if seg_len < 2 or pos + seg_len > len(data):
            raise ValueError(f"Truncated JPEG segment 0xFF{marker:02X} at 0x{seg_start:X}")
        payload = data[pos + 2:pos + seg_len]
        seg_end = pos + seg_len
        yield seg_start, marker, payload, seg_end
        pos = seg_end


def parse_mpf(payload: bytes, seg_start: int) -> dict:
    if not payload.startswith(b"MPF\x00") or len(payload) < 16:
        raise ValueError("Invalid MPF payload")
    tiff = payload[4:]
    tiff_pos = seg_start + 8
    endian = "<" if tiff[:2] == b"II" else ">" if tiff[:2] == b"MM" else None
    if endian is None or struct.unpack_from(endian + "H", tiff, 2)[0] != 42:
        raise ValueError("Invalid MPF TIFF header")
    ifd_off = struct.unpack_from(endian + "I", tiff, 4)[0]
    cnt = struct.unpack_from(endian + "H", tiff, ifd_off)[0]
    num_imgs = 0
    entry_off = 0
    for i in range(cnt):
        ep = ifd_off + 2 + i * 12
        tag, _, _, val = struct.unpack_from(endian + "HHII", tiff, ep)
        if tag == 0xB001:
            num_imgs = val
        elif tag == 0xB002:
            entry_off = val
    entries = []
    for i in range(num_imgs):
        attr, sz, off, dep = struct.unpack_from(endian + "IIII", tiff, entry_off + i * 16)
        entries.append({"index": i, "attr": attr, "size": sz, "rel_off": off, "dep": dep})
    return {"endian": endian, "tiff_pos": tiff_pos, "num_imgs": num_imgs, "entries": entries}


def parse_iso21496(payload: bytes) -> dict:
    p = payload[len(ISO_URN):]
    if len(p) == 4:
        min_v, wr_v = struct.unpack_from(">HH", p, 0)
        return {"kind": "version-only", "min_version": min_v, "writer_version": wr_v}
    if len(p) < 61:
        raise ValueError(f"ISO 21496-1 payload too short: {len(p)} B")
    min_v, wr_v, flags = struct.unpack_from(">HHB", p, 0)
    b_num, b_den, a_num, a_den = struct.unpack_from(">IIII", p, 5)
    gmin_n, gmin_d, gmax_n, gmax_d, gam_n, gam_d, bo_n, bo_d, ao_n, ao_d = struct.unpack_from(">iIiIIiiIiI", p, 21)
    return {
        "kind": "full",
        "min_version": min_v,
        "writer_version": wr_v,
        "flags": flags,
        "base_headroom": b_num / b_den if b_den else 0.0,
        "alt_headroom": a_num / a_den if a_den else 0.0,
        "gain_min": gmin_n / gmin_d if gmin_d else 0.0,
        "gain_max": gmax_n / gmax_d if gmax_d else 0.0,
        "gamma": gam_n / gam_d if gam_d else 0.0,
        "base_offset": bo_n / bo_d if bo_d else 0.0,
        "alt_offset": ao_n / ao_d if ao_d else 0.0,
    }


def inspect_jpeg(path: Path) -> int:
    data = path.read_bytes()
    print(f"Inspecting: {path} ({len(data)} bytes)")
    mpf = None
    has_primary_iso = False
    has_primary_xmp = False
    for seg_start, marker, payload, _ in iter_jpeg_segments(data, 0):
        if marker == 0xE2 and payload.startswith(b"MPF\x00"):
            mpf = parse_mpf(payload, seg_start)
        elif marker == 0xE2 and payload.startswith(ISO_URN):
            has_primary_iso = True
            print("  [Primary APP2 ISO 21496-1]", parse_iso21496(payload))
        elif marker == 0xE1 and payload.startswith(XMP_HDR):
            has_primary_xmp = True
            xmp_txt = payload[len(XMP_HDR):].decode("utf-8", errors="replace")
            has_gc = "Container:Directory" in xmp_txt and "GainMap" in xmp_txt
            print(f"  [Primary APP1 XMP] len={len(xmp_txt)} B, GContainer+GainMap={has_gc}")

    if not mpf:
        print("  [FAIL] No APP2 MPF segment found")
        return 1

    print(f"  [Primary APP2 MPF] endian='{mpf['endian']}', tiff_pos=0x{mpf['tiff_pos']:X}, images={mpf['num_imgs']}")
    ok = True
    for e in mpf["entries"]:
        abs_off = 0 if e["index"] == 0 else (mpf["tiff_pos"] + e["rel_off"])
        end_off = abs_off + e["size"]
        soi_ok = data[abs_off:abs_off + 2] == b"\xff\xd8"
        eoi_ok = end_off <= len(data) and data[end_off - 2:end_off] == b"\xff\xd9"
        status = "OK" if (soi_ok and eoi_ok) else "FAIL"
        if status != "OK":
            ok = False
        print(f"    MPF[{e['index']}] attr=0x{e['attr']:08X} abs=0x{abs_off:X}..0x{end_off:X} "
              f"size={e['size']} B -> SOI..EOI {status}")
        if e["index"] > 0 and e["attr"] == 0x00000000 and soi_ok:
            for _, m2, p2, _ in iter_jpeg_segments(data, abs_off):
                if m2 == 0xE2 and p2.startswith(ISO_URN):
                    print("      [GainMap APP2 ISO 21496-1]", parse_iso21496(p2))
                elif m2 == 0xE1 and p2.startswith(XMP_HDR):
                    xt = p2[len(XMP_HDR):].decode("utf-8", errors="replace")
                    print(f"      [GainMap APP1 XMP] len={len(xt)} B, hdrgm={'hdrgm:GainMapMax' in xt}")

    if ok and has_primary_iso and has_primary_xmp:
        print("[PASS] Valid ISO 21496-1 + Ultra HDR + MPF Gain Map JPEG!")
        return 0
    print(f"[WARN/FAIL] ok={ok}, primary_iso={has_primary_iso}, primary_xmp={has_primary_xmp}")
    return 1


def build_minimal_gainmap_jpeg(stops: float) -> bytes:
    """Compile and run a tiny helper using plugins/hdrgm_inc/hdrgm_jpeg.h to generate a
    100% bit-identical Gain Map JPEG matching the in-camera C encoder."""
    import subprocess
    import tempfile

    stops_q2 = max(4, min(20, int(round(stops * 4.0))))
    repo_root = Path(__file__).resolve().parent.parent
    c_src = f"""
    #include <stdio.h>
    #include <stdlib.h>
    #include <stdint.h>
    #include "hdrgm_inc/hdrgm_jpeg.h"
    int main(void) {{
        const uint32_t W = 256, H = 176;
        uint8_t *g = (uint8_t *)malloc(W * H);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x)
                g[y * W + x] = (uint8_t)((x * 255u) / (W - 1u));
        HdrGmJpegEncCtx *ctx = (HdrGmJpegEncCtx *)calloc(1, sizeof(HdrGmJpegEncCtx));
        uint8_t *out = (uint8_t *)malloc(65536);
        uint32_t n = hdrgm_encode_gainmap_jpeg(ctx, g, W, H, W, {stops_q2}u, out, 65536);
        fwrite(out, 1, n, stdout);
        return n > 0 ? 0 : 1;
    }}
    """
    with tempfile.TemporaryDirectory() as td:
        c_file = Path(td) / "gen.c"
        exe = Path(td) / "gen"
        c_file.write_text(c_src, encoding="utf-8")
        subprocess.run(["cc", "-O2", "-I", str(repo_root / "plugins"), str(c_file), "-o", str(exe)], check=True)
        return subprocess.check_output([str(exe)])


def inject_gainmap(src_path: Path, dst_path: Path, stops: float) -> int:
    data = src_path.read_bytes()
    gm_jpeg = build_minimal_gainmap_jpeg(stops)

    mpf_seg = None
    insert_pos = 2
    for seg_start, marker, payload, seg_end in iter_jpeg_segments(data, 0):
        if 0xE0 <= marker <= 0xEF:
            insert_pos = seg_end
        if marker == 0xE2 and payload.startswith(ISO_URN):
            print("[SKIP] Source already contains ISO 21496-1 Gain Map.")
            return 0
        if marker == 0xE2 and payload.startswith(b"MPF\x00") and mpf_seg is None:
            mpf_seg = (seg_start, seg_end, parse_mpf(payload, seg_start))

    preview_sz = mpf_seg[2]["entries"][1]["size"] if (mpf_seg and mpf_seg[2]["num_imgs"] >= 2) else 0
    pad_bytes = (len(data) - mpf_seg[2]["entries"][0]["size"]) if (mpf_seg and len(data) > mpf_seg[2]["entries"][0]["size"]) else 0
    pad_attr = f' Item:Padding="{pad_bytes}"' if pad_bytes > 0 else ""
    xmp_body = (
        b'<x:xmpmeta xmlns:x="adobe:ns:meta/">'
        b'<rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">'
        b'<rdf:Description rdf:about=""'
        b' xmlns:hdrgm="http://ns.adobe.com/hdr-gain-map/1.0/"'
        b' xmlns:Container="http://ns.google.com/photos/1.0/container/"'
        b' xmlns:Item="http://ns.google.com/photos/1.0/container/item/"'
        b' hdrgm:Version="1.0">'
        b'<Container:Directory><rdf:Seq>'
        b'<rdf:li rdf:parseType="Resource"><Container:Item'
        b' Item:Semantic="Primary" Item:Mime="image/jpeg"' + pad_attr.encode("ascii") + b'/></rdf:li>'
        b'<rdf:li rdf:parseType="Resource"><Container:Item'
        b' Item:Semantic="GainMap" Item:Mime="image/jpeg" Item:Length="' + str(len(gm_jpeg)).encode("ascii") + b'"/></rdf:li>'
        b'</rdf:Seq></Container:Directory>'
        b'</rdf:Description></rdf:RDF></x:xmpmeta>'
    )
    xmp_seg = b"\xff\xe1" + struct.pack(">H", 2 + len(XMP_HDR) + len(xmp_body)) + XMP_HDR + xmp_body
    iso_seg = b"\xff\xe2" + struct.pack(">H", 2 + len(ISO_URN) + 4) + ISO_URN + struct.pack(">HH", 0, 0)

    def build_mpf_bytes(endian: str, entries: list[tuple[int, int, int]]) -> bytes:
        n = len(entries)
        tiff = (b"II" if endian == "<" else b"MM") + struct.pack(endian + "HI", 42, 8)
        tiff += struct.pack(endian + "H", 3)
        tiff += struct.pack(endian + "HHI", 0xB000, 7, 4) + b"0100"
        tiff += struct.pack(endian + "HHII", 0xB001, 4, 1, n)
        tiff += struct.pack(endian + "HHII", 0xB002, 7, n * 16, 50)
        tiff += struct.pack(endian + "I", 0)
        for attr, sz, off in entries:
            tiff += struct.pack(endian + "IIII", attr, sz, off, 0)
        return b"\xff\xe2" + struct.pack(">H", 2 + 4 + len(tiff)) + b"MPF\x00" + tiff

    if mpf_seg is not None:
        seg_start, seg_end, info = mpf_seg
        endian = info["endian"]
        tiff_pos = info["tiff_pos"]
        n_new = 3 if preview_sz > 0 else 2
        new_mpf_len = 2 + 2 + 4 + 50 + n_new * 16
        delta = (new_mpf_len + len(xmp_seg) + len(iso_seg)) - (seg_end - seg_start)
        new_prim_sz = info["entries"][0]["size"] + delta
        new_entries = [(0x00030000, new_prim_sz, 0)]
        if preview_sz > 0:
            new_entries.append((0x00010002, preview_sz, info["entries"][1]["rel_off"] + delta))
        new_entries.append((0x00000000, len(gm_jpeg), (len(data) + delta) - tiff_pos))
        mpf_bytes = build_mpf_bytes(endian, new_entries)
        out = data[:seg_start] + mpf_bytes + xmp_seg + iso_seg + data[seg_end:] + gm_jpeg
    else:
        new_mpf_len = 2 + 2 + 4 + 50 + 2 * 16
        tiff_pos = insert_pos + 8
        delta = new_mpf_len + len(xmp_seg) + len(iso_seg)
        new_prim_sz = len(data) + delta
        mpf_bytes = build_mpf_bytes("<", [(0x00030000, new_prim_sz, 0), (0x00000000, len(gm_jpeg), new_prim_sz - tiff_pos)])
        out = data[:insert_pos] + mpf_bytes + xmp_seg + iso_seg + data[insert_pos:] + gm_jpeg

    dst_path.write_bytes(out)
    print(f"[OK] Wrote {dst_path} ({len(out)} B, gainmap={len(gm_jpeg)} B, headroom=+{stops:.2f} EV)")
    return inspect_jpeg(dst_path)


def main() -> int:
    ap = argparse.ArgumentParser(description="Luminol HDR Gain Map JPEG verifier & PC injector")
    ap.add_argument("--inspect", type=Path, help="Inspect a Gain Map JPEG")
    ap.add_argument("--inject", nargs=2, metavar=("IN_JPG", "OUT_JPG"), help="Inject synthetic Gain Map into a JPEG")
    ap.add_argument("--stops", type=float, default=3.0, help="Peak HDR headroom in EV (default 3.0)")
    args = ap.parse_args()
    if args.inspect:
        return inspect_jpeg(args.inspect)
    if args.inject:
        return inject_gainmap(Path(args.inject[0]), Path(args.inject[1]), args.stops)
    ap.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(main())
