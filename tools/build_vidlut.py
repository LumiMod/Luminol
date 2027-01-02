#!/usr/bin/env python3
"""Build an optional V2.90 video LUT plugin without updating the default plugin set."""
from __future__ import annotations

import argparse
from pathlib import Path

from build_devkit import DEFAULT_ARM_BIN, DEVKIT_ROOT, build_s5p_plugin
from vidlut.generate import generate


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    choice = parser.add_mutually_exclusive_group(required=True)
    choice.add_argument("--demo", action="store_true", help="Use synthetic curves only")
    choice.add_argument("--cubes", type=Path, help="Read 01.cube..24.cube from this directory")
    parser.add_argument("--arm-bin", type=Path, default=DEFAULT_ARM_BIN)
    args = parser.parse_args()
    src = DEVKIT_ROOT / "plugins" / "vidlut" / "vidlut.c"
    ld = DEVKIT_ROOT / "sdk" / "include" / "generated" / "s5_plugin.ld"
    if not ld.is_file():
        parser.error("Run python tools/sdkgen.py first")
    work = DEVKIT_ROOT / "build" / "vidlut"
    dest = DEVKIT_ROOT / "out" / "vidlut"
    for path in (work, dest):
        if path.resolve() != path or path == (args.cubes.resolve() if args.cubes else None):
            parser.error("Use dedicated project build and output directories")
        path.mkdir(parents=True, exist_ok=True)
        if any(item.is_symlink() for item in path.iterdir()):
            parser.error("Unexpected link in video LUT build or output directory")
    try:
        generate(args.cubes, work)
    except ValueError as exc:
        parser.error(str(exc))
    build_s5p_plugin(args.arm_bin, src, ld, work, dest)


if __name__ == "__main__":
    main()
