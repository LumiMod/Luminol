#!/usr/bin/env python3
"""Phase 1 PC Baker: Bridge andreavolpato/spektrafilm directly into Lumix DC-S5 .S5L (FAT32 8.3).

Evaluates the exact 81-wavelength spektrafilm physical pipeline (lut_mode=True, exact spectral
enlarger & scanner integration) DIRECTLY on:
  1. 9^3 (729) RGB nodes     -> 0xBEEF octant-mapped 6-bit Live View ISP 3D-LUT (2,944 B)
  2. 17^3 or 33^3 YCbCr nodes -> Direct-YCbCr 8-bit SOOC JPEG 3D-LUT (19,652 B or 143,748 B)

Eliminates intermediate .cube trilinear resampling error by evaluating spektrafilm directly at
every BT.601 Full-Range YCbCr grid point used by lut17.s5p / spktr.s5p!

Usage examples:
  python tools/bake_spektra_s5l.py --film kodak_portra_400 --input-cs vlog --size 33 --out out/spektra_s5l/P400V.S5L
  python tools/bake_spektra_s5l.py --film fujifilm_velvia_100 --scan-film --input-cs vlog --size 17 --out out/spektra_s5l/VELV.S5L
  python tools/bake_spektra_s5l.py --pack-curated out/spektra_s5l --input-cs vlog --size 17
"""

from __future__ import annotations

import argparse
import os
import struct
import sys
import time
import types
import zlib
from pathlib import Path

import numpy as np

# Reuse exact S5L1 container constants & verified DC-S5 0x06E39EB4 9^3 octant table from bake_s5l.py
from bake_s5l import (
    BEEF9_SLOT_OFF,
    S5L_BEEF9_SIZE,
    S5L_FLAG_BEEF9,
    S5L_FLAG_YCBCR17,
    S5L_FLAG_YCBCR33,
    S5L_HEADER_SIZE,
    S5L_MAGIC,
    S5L_TOTAL_SIZE,
    S5L_VERSION,
    S5L33_TOTAL_SIZE,
    inspect_s5l,
    truncate_utf8,
    verify_83_path,
)


def _import_spektrafilm(spektra_src: Path | None):
    """Import spektrafilm runtime cleanly (stubbing unused RAW/GUI I/O libs if absent)."""
    if spektra_src is not None:
        src_dir = spektra_src / "src" if (spektra_src / "src" / "spektrafilm").is_dir() else spektra_src
        if str(src_dir) not in sys.path:
            sys.path.insert(0, str(src_dir))
    elif env_src := os.environ.get("SPEKTRAFILM_SRC"):
        p = Path(env_src)
        src_dir = p / "src" if (p / "src" / "spektrafilm").is_dir() else p
        if str(src_dir) not in sys.path:
            sys.path.insert(0, str(src_dir))

    import colour

    # Core runtime never uses exiv2/lensfunpy/rawpy/OpenImageIO during simulate()
    for opt_mod in ("OpenImageIO", "rawpy", "exiv2", "lensfunpy"):
        if opt_mod not in sys.modules:
            try:
                __import__(opt_mod)
            except ImportError:
                sys.modules[opt_mod] = types.ModuleType(opt_mod)

    from spektrafilm.runtime.api import Simulator, digest_params, init_params
    from spektrafilm.profiles.io import load_profile
    from spektrafilm.utils.gamut_compression import OutputGamutCompressSpec

    return colour, init_params, digest_params, Simulator, load_profile, OutputGamutCompressSpec


INPUT_CS_MAP = {
    "vlog": ("V-Gamut", "V-Log", 0.0),         # Native 0.18 midgray headroom (~8 stops)
    "srgb": ("sRGB", "sRGB", 2.0),             # SDR encoded (Natural/Standard), gentle +2 EV highlight headroom
    "srgb_sdr4": ("sRGB", "sRGB", 4.0),        # spektrafilm_lut_creator ENCODED_SDR_DEFAULT_STOPS (+4 EV)
    "rec709": ("ITU-R BT.709", "BT.1886", 2.0),
    "flat": ("ITU-R BT.709", "sRGB", 2.5),
}

# Curated 8-stock FAT32 8.3 starter pack for immediate DC-S5 Phase 1 validation
CURATED_PACK = [
    ("001.S5L", "kodak_portra_400",     "kodak_portra_endura",             False, "SPK Portra 400"),
    ("002.S5L", "kodak_portra_800",     "kodak_portra_endura",             False, "SPK Portra 800"),
    ("003.S5L", "kodak_ektar_100",      "kodak_portra_endura",             False, "SPK Ektar 100"),
    ("004.S5L", "kodak_gold_200",       "kodak_portra_endura",             False, "SPK Gold 200"),
    ("005.S5L", "kodak_vision3_500t",   "kodak_2383",                      False, "SPK V3 500T 2383"),
    ("006.S5L", "kodak_vision3_250d",   "kodak_2383",                      False, "SPK V3 250D 2383"),
    ("007.S5L", "fujifilm_pro_400h",    "fujifilm_crystal_archive_typeii", False, "SPK Fuji 400H"),
    ("008.S5L", "fujifilm_velvia_100",  "kodak_portra_endura",             True,  "SPK Velvia 100"),
]


def _decode_input_rgb(colour, rgb_enc: np.ndarray, input_cs: str, ev_override: float | None) -> tuple[np.ndarray, str]:
    primaries, cctf, default_sdr_stops = INPUT_CS_MAP[input_cs]
    rgb_c = np.clip(rgb_enc.astype(np.float64), 0.0, 1.0)
    lin = np.asarray(colour.cctf_decoding(rgb_c, function=cctf), dtype=np.float64)
    lin = np.maximum(lin, 0.0)
    if ev_override is not None:
        gain = 2.0 ** ev_override
    elif input_cs == "vlog":
        gain = 1.0
    else:
        # Place encoded 1.0 at `default_sdr_stops` above 0.18 midgray (matches spektrafilm_lut_creator logic)
        gain = 0.18 * (2.0 ** default_sdr_stops)
    return lin * gain, primaries


def _build_simulator(
    init_params,
    digest_params,
    Simulator,
    OutputGamutCompressSpec,
    film: str,
    print_profile: str | None,
    primaries: str,
    scan_film: bool,
    ev: float,
    y_shift: float,
    m_shift: float,
    gamma: float,
    preflash: float,
    dir_amount: float | None,
    gc_algo: str,
    use_internal_lut: bool,
):
    params = init_params(film_profile=film, print_profile=print_profile)
    params.debug.lut_mode = True
    params.io.input_color_space = primaries
    params.io.input_cctf_decoding = False
    params.io.output_color_space = "sRGB"
    params.io.output_cctf_encoding = True
    params.io.scan_film = scan_film
    params.io.output_gamut_compress = OutputGamutCompressSpec(algorithm=gc_algo)
    params.camera.exposure_compensation_ev = ev
    params.enlarger.y_filter_shift = y_shift
    params.enlarger.m_filter_shift = m_shift
    params.enlarger.preflash_exposure = preflash
    params.film_render.density_curve_gamma = gamma
    if dir_amount is not None:
        params.film_render.dir_couplers.amount = dir_amount
    params.settings.use_enlarger_lut = use_internal_lut
    params.settings.use_scanner_lut = use_internal_lut
    return Simulator(digest_params(params))


def bake_spektra_s5l(
    spektra_src: Path | None,
    film: str,
    print_profile: str | None = None,
    input_cs: str = "vlog",
    scan_film: bool = False,
    ev: float = 0.0,
    sdr_stops: float | None = None,
    y_shift: float = 0.0,
    m_shift: float = 0.0,
    gamma: float = 1.0,
    preflash: float = 0.0,
    dir_amount: float | None = None,
    gc_algo: str = "cam16ucs",
    grid_size: int = 17,
    title: str | None = None,
    use_internal_lut: bool = False,
) -> tuple[bytes, dict]:
    """Vectorized exact spektrafilm bake -> S5L1 bytes."""
    if grid_size not in (17, 33):
        raise ValueError(f"grid_size must be 17 or 33, got {grid_size}")

    t0 = time.perf_counter()
    colour, init_params, digest_params, Simulator, load_profile, OutputGamutCompressSpec = _import_spektrafilm(spektra_src)
    if print_profile is None:
        fprof = load_profile(film)
        print_profile = fprof.info.target_print or "kodak_portra_endura"

    primaries = INPUT_CS_MAP[input_cs][0]
    sim = _build_simulator(
        init_params, digest_params, Simulator, OutputGamutCompressSpec,
        film=film, print_profile=print_profile, primaries=primaries,
        scan_film=scan_film, ev=ev, y_shift=y_shift, m_shift=m_shift,
        gamma=gamma, preflash=preflash, dir_amount=dir_amount,
        gc_algo=gc_algo, use_internal_lut=use_internal_lut,
    )

    # 1. Evaluate 9^3 (729) RGB grid for LiveView 0xBEEF hardware LUT
    axis9 = np.linspace(0.0, 1.0, 9, dtype=np.float64)
    bb, gg, rr = np.meshgrid(axis9, axis9, axis9, indexing="ij")
    rgb9_enc = np.stack([rr, gg, bb], axis=-1).reshape(9, 81, 3)
    rgb9_lin, _ = _decode_input_rgb(colour, rgb9_enc, input_cs, sdr_stops)
    rgb9_out = np.clip(sim.process(rgb9_lin), 0.0, 1.0).reshape(729, 3)

    beef_words = [0] * (S5L_BEEF9_SIZE // 2)
    beef_words[0] = 0xBEEF
    beef_words[1] = 1
    rgb9_6 = np.clip(np.rint(rgb9_out * 63.0), 0, 63).astype(np.int32)
    for idx in range(729):
        r6, g6, b6 = int(rgb9_6[idx, 0]), int(rgb9_6[idx, 1]), int(rgb9_6[idx, 2])
        slot = BEEF9_SLOT_OFF[idx]
        beef_words[2 + slot * 2] = (r6 & 0x3F) | ((b6 & 0x3F) << 6) | ((g6 & 0x0F) << 12)
        beef_words[2 + slot * 2 + 1] = (g6 >> 4) & 0x03
    beef_block = struct.pack(f"<{len(beef_words)}H", *beef_words)
    assert len(beef_block) == S5L_BEEF9_SIZE

    # 2. Evaluate Direct-YCbCr N^3 grid (17^3=4,913 or 33^3=35,937) directly in spektrafilm!
    step = 16 if grid_size == 17 else 8
    nodes = np.minimum(np.arange(grid_size, dtype=np.float64) * step, 255.0)
    # Order matches lut17.c: index = cr_i * N^2 + cb_i * N + y_i
    cr_g, cb_g, y_g = np.meshgrid(nodes - 128.0, nodes - 128.0, nodes, indexing="ij")
    r_in = np.clip((y_g + 1.402 * cr_g) / 255.0, 0.0, 1.0)
    g_in = np.clip((y_g - 0.344136 * cb_g - 0.714136 * cr_g) / 255.0, 0.0, 1.0)
    b_in = np.clip((y_g + 1.772 * cb_g) / 255.0, 0.0, 1.0)
    rgb_ycbcr_enc = np.stack([r_in, g_in, b_in], axis=-1).reshape(grid_size, grid_size * grid_size, 3)
    rgb_ycbcr_lin, _ = _decode_input_rgb(colour, rgb_ycbcr_enc, input_cs, sdr_stops)
    rgb_ycbcr_out = np.clip(sim.process(rgb_ycbcr_lin), 0.0, 1.0).reshape(grid_size ** 3, 3)

    r255 = rgb_ycbcr_out[:, 0] * 255.0
    g255 = rgb_ycbcr_out[:, 1] * 255.0
    b255 = rgb_ycbcr_out[:, 2] * 255.0
    yo = np.clip(np.rint(0.299 * r255 + 0.587 * g255 + 0.114 * b255), 0, 255).astype(np.uint32)
    cbo = (np.clip(np.rint(-0.168736 * r255 - 0.331264 * g255 + 0.5 * b255), -128, 127).astype(np.int32) + 128).astype(np.uint32)
    cro = (np.clip(np.rint(0.5 * r255 - 0.418688 * g255 - 0.081312 * b255), -128, 127).astype(np.int32) + 128).astype(np.uint32)
    packed = yo | (cbo << 8) | (cro << 16)
    ycbcr_block = packed.astype("<u4").tobytes()

    body = beef_block + ycbcr_block
    crc = zlib.crc32(body) & 0xFFFFFFFF
    disp_title = title or f"SPK {film}"
    title_b = truncate_utf8(disp_title, 23)
    disp_title = title_b.decode("utf-8")
    title_padded = title_b + b"\x00" * (24 - len(title_b))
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
    blob = hdr + body
    expected = S5L_TOTAL_SIZE if grid_size == 17 else S5L33_TOTAL_SIZE
    if len(blob) != expected:
        raise RuntimeError(f"S5L output size mismatch: {len(blob)} != {expected}")
    dt_ms = (time.perf_counter() - t0) * 1000.0
    return blob, {
        "film": film,
        "print": print_profile,
        "input_cs": input_cs,
        "scan_film": scan_film,
        "grid_size": grid_size,
        "bytes": len(blob),
        "dt_ms": round(dt_ms, 1),
        "title": disp_title,
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="Bake spektrafilm stocks directly into Lumix DC-S5 .S5L (FAT32 8.3)")
    ap.add_argument("--spektra-src", type=Path, default=None, help="Path to spektrafilm repo root (or set SPEKTRAFILM_SRC)")
    ap.add_argument("--film", type=str, default="kodak_portra_400", help="Film profile name")
    ap.add_argument("--print", dest="print_profile", type=str, default=None, help="Print profile name (default: stock's target)")
    ap.add_argument("--scan-film", action="store_true", help="Direct film/slide scan (bypass print stage)")
    ap.add_argument("--input-cs", choices=sorted(INPUT_CS_MAP.keys()), default="vlog", help="Camera input color space (default: vlog)")
    ap.add_argument("--ev", type=float, default=0.0, help="Film exposure compensation EV")
    ap.add_argument("--sdr-stops", type=float, default=None, help="Override linear exposure stops gain")
    ap.add_argument("--y-shift", type=float, default=0.0, help="Enlarger yellow filter CC shift")
    ap.add_argument("--m-shift", type=float, default=0.0, help="Enlarger magenta filter CC shift")
    ap.add_argument("--gamma", type=float, default=1.0, help="Film density curve gamma (push/pull)")
    ap.add_argument("--preflash", type=float, default=0.0, help="Print preflash exposure")
    ap.add_argument("--dir-amount", type=float, default=None, help="Override DIR couplers amount")
    ap.add_argument("--gc", choices=("cam16ucs", "oklch", "aces_rgc", "off"), default="cam16ucs", help="Output gamut compression")
    ap.add_argument("--size", type=int, choices=(17, 33), default=17, help="Direct-YCbCr grid size (17 or 33)")
    ap.add_argument("--title", type=str, default=None, help="Display title (<=23 chars)")
    ap.add_argument("--out", type=Path, default=None, help="Output .S5L path (FAT32 8.3)")
    ap.add_argument("--pack-curated", type=Path, default=None, help="Bake 8-stock curated starter pack + S5L.TXT into dir")
    args = ap.parse_args()

    # Keep single-thread Numba to avoid Windows UCRT malloc contention in spektrafilm 0.3.4
    os.environ.setdefault("NUMBA_NUM_THREADS", "1")

    if args.pack_curated is not None:
        args.pack_curated.mkdir(parents=True, exist_ok=True)
        lines = [f"# SpektraFilm Curated {args.size}^3 ({args.input_cs}) Pack for DC-S5 (FAT32 8.3)\n"]
        for fname, film, pprof, scan_f, title in CURATED_PACK:
            blob, info = bake_spektra_s5l(
                args.spektra_src, film=film, print_profile=pprof, input_cs=args.input_cs,
                scan_film=scan_f, ev=args.ev, sdr_stops=args.sdr_stops, gc_algo=args.gc,
                grid_size=args.size, title=title,
            )
            out_p = args.pack_curated / fname
            out_p.write_bytes(blob)
            lines.append(f"{fname}\n")
            print(f"[BAKED] {fname:8s}  {title:18s}  {args.size}^3 ({args.input_cs})  {info['bytes']:6d} B  {info['dt_ms']:6.1f} ms")
        (args.pack_curated / "S5L.TXT").write_text("".join(lines), encoding="ascii")
        print(f"[DONE] Wrote {len(CURATED_PACK)} .S5L files + S5L.TXT -> {args.pack_curated}")
        return

    if args.out is None:
        ap.error("Specify --out <path> or --pack-curated <dir>")

    verify_83_path(args.out)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    blob, info = bake_spektra_s5l(
        args.spektra_src, film=args.film, print_profile=args.print_profile,
        input_cs=args.input_cs, scan_film=args.scan_film, ev=args.ev,
        sdr_stops=args.sdr_stops, y_shift=args.y_shift, m_shift=args.m_shift,
        gamma=args.gamma, preflash=args.preflash, dir_amount=args.dir_amount,
        gc_algo=args.gc, grid_size=args.size, title=args.title,
    )
    args.out.write_bytes(blob)
    print(f"[BAKED] {args.out} ({info['bytes']} B, {args.size}^3, {info['dt_ms']} ms)")
    inspect_s5l(args.out)


if __name__ == "__main__":
    main()
