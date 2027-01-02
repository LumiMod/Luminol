#!/usr/bin/env python3
"""Run the video LUT math and buffer checks on ARM after tools/build_vidlut.py --demo."""

import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

import verify_qemu as vq
from build_devkit import DEFAULT_ARM_BIN, resolve_arm_tool

ROOT = Path(__file__).resolve().parents[1]
BASE = 0x0A010000
TRAP = 0x0A003F00
STACK = 0x0A002FF0


def build(tmp: Path) -> tuple[Path, int]:
    elf = tmp / "test.elf"
    image = tmp / "test.bin"
    subprocess.run([
        resolve_arm_tool(DEFAULT_ARM_BIN, "arm-none-eabi-gcc"),
        "-mthumb", "-mcpu=cortex-a7", "-mfloat-abi=soft", "-mno-unaligned-access",
        "-Wall", "-Wextra", "-Werror", "-O2", "-ffreestanding", "-nostdlib",
        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
        "-Wstack-usage=1024", f"-Wl,-Ttext={BASE:#x},-e,test_vidlut",
        "-I", str(ROOT / "sdk" / "include"), "-I", str(ROOT / "sdk" / "include" / "generated"),
        str(ROOT / "tests" / "test_vidlut.c"), "-o", str(elf),
    ], check=True)
    subprocess.run([
        resolve_arm_tool(DEFAULT_ARM_BIN, "arm-none-eabi-objcopy"),
        "-O", "binary", str(elf), str(image),
    ], check=True)
    return image, struct.unpack_from("<I", elf.read_bytes(), 24)[0]


def main():
    args = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__)).parse_args()
    qemu = vq.resolve_qemu_bin(args.qemu)
    with tempfile.TemporaryDirectory(prefix="s5-vidlut-") as tmp:
        path = Path(tmp)
        image, entry = build(path)
        with vq.QemuBox(qemu, "3G", [(image, BASE)], path / "run") as box:
            g = box.gdb
            g.bp(TRAP)
            vq.enable_normal_mmu(g, trap=TRAP)
            _, line = vq.run_thumb(g, entry, STACK, {TRAP}, {}, lr=TRAP)
            if line:
                raise AssertionError(f"test_vidlut.c failed at line {line}")
    print("[PASS] vidlut: grid, interpolation, input guards, reader pinning and two independent banks")


if __name__ == "__main__":
    main()
