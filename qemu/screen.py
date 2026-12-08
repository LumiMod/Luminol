#!/usr/bin/env python3
"""Grab the pvc03v screen over QMP and save it as PNG or PPM.

Usage:
    ./qemu/screen.py /tmp/s5.png
    ./qemu/screen.py /tmp/s5.png --qmp /tmp/pvc03v.qmp
"""

from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from qemu_common import QmpUnixClient  # noqa: E402


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out", nargs="?", default="screen.png", help="output file (.png or .ppm)")
    ap.add_argument("--qmp", default="/tmp/pvc03v.qmp", help="QMP socket (default: %(default)s)")
    ap.add_argument("--keep-ppm", action="store_true", help="keep the intermediate PPM next to the PNG")
    args = ap.parse_args()

    if not os.path.exists(args.qmp):
        sys.exit(
            f"QMP socket not found: {args.qmp}\n"
            "Start QEMU with -qmp unix:<path>,server,nowait (run_full.sh honours PVC03V_QMP)."
        )

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    is_temp = False
    if out_path.suffix.lower() == ".ppm":
        ppm_path = out_path
    elif args.keep_ppm:
        ppm_path = Path(f"{out_path}.ppm")
    else:
        fd, tmp_name = tempfile.mkstemp(suffix=".ppm")
        os.close(fd)
        ppm_path = Path(tmp_name)
        is_temp = True

    try:
        with QmpUnixClient(args.qmp, connect_timeout=5.0) as qmp:
            qmp.screendump_ppm(ppm_path)

        if out_path.suffix.lower() == ".ppm":
            print(f"saved {out_path}")
            return

        try:
            from PIL import Image
        except ImportError:
            fallback = out_path.with_suffix(".ppm")
            shutil.move(str(ppm_path), str(fallback))
            is_temp = False
            print(f"Pillow not available; saved {fallback}")
            return

        with Image.open(ppm_path) as img:
            img.save(out_path)
        print(f"saved {out_path}")
    finally:
        if is_temp and ppm_path.exists():
            ppm_path.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
