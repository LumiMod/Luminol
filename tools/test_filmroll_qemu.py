#!/usr/bin/env python3
"""Exercise filmroll's ARM callbacks with mock services, without sensor or SD I/O."""

import argparse
from pathlib import Path
import subprocess
import tempfile

import verify_qemu as vq
from build_devkit import DEFAULT_ARM_BIN, resolve_arm_tool

ROOT = Path(__file__).resolve().parents[1]
BASE = 0x0A010000
TRAP = 0x0A003F00
STACK = 0x0A002FF0


def build(tmp):
    gcc = resolve_arm_tool(DEFAULT_ARM_BIN, "arm-none-eabi-gcc")
    objcopy = resolve_arm_tool(DEFAULT_ARM_BIN, "arm-none-eabi-objcopy")
    elf = tmp / "test.elf"
    image = tmp / "test.bin"
    subprocess.run([
        str(gcc), "-mthumb", "-mcpu=cortex-a7", "-mfloat-abi=soft", "-mno-unaligned-access",
        "-Wall", "-Wextra", "-Werror", "-Os", "-ffreestanding", "-nostdlib",
        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
        f"-Wl,-Ttext={BASE:#x},-e,test_filmroll",
        "-I", str(ROOT / "sdk" / "include"), "-I", str(ROOT / "sdk" / "include" / "generated"),
        str(ROOT / "tests" / "test_filmroll.c"), "-o", str(elf),
    ], check=True)
    subprocess.run([str(objcopy), "-O", "binary", str(elf), str(image)], check=True)
    entry = int.from_bytes(elf.read_bytes()[24:28], "little")
    return image, entry


def main():
    args = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__)).parse_args()
    qemu = vq.resolve_qemu_bin(args.qemu)
    with tempfile.TemporaryDirectory(prefix="s5-filmroll-") as tmp:
        tmp = Path(tmp)
        image, entry = build(tmp)
        with vq.QemuBox(qemu, "3G", [(image, BASE)], tmp / "run") as box:
            box.gdb.bp(TRAP)
            _, line = vq.run_thumb(box.gdb, entry, STACK, {TRAP}, {}, lr=TRAP)
            if line:
                raise AssertionError(f"test_filmroll.c failed at line {line}")
    print("[PASS] filmroll: roll lifecycle, JPEG passes, PLAY, KV failure and teardown")


if __name__ == "__main__":
    main()
