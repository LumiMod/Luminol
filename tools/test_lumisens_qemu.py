#!/usr/bin/env python3
"""Drive LumiSense against synthetic DC-S5 RAM and mocked SDK services in QEMU."""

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
        "-fno-optimize-sibling-calls", "-fstack-usage", "-Wstack-usage=1024",
        f"-Wl,-Ttext={BASE:#x},-e,test_lumisens",
        "-I", str(ROOT / "sdk" / "include"), "-I", str(ROOT / "sdk" / "include" / "generated"),
        str(ROOT / "tests" / "test_lumisens_arm.c"), "-o", str(elf),
    ], check=True)
    subprocess.run([
        resolve_arm_tool(DEFAULT_ARM_BIN, "arm-none-eabi-objcopy"),
        "-O", "binary", str(elf), str(image),
    ], check=True)
    return image, struct.unpack_from("<I", elf.read_bytes(), 24)[0]


def exercise(write, run):
    # Supply a stable grip-up pose on the rear LCD. Start with an invalid layout.
    write(0x08B18D94, struct.pack("<hhh", 0, -1024, 0))
    write(0x0B14BFC0, bytes(4))
    write(0x0671D250, bytes(4))
    run(0)
    write(0x0671D250, struct.pack("<I", 0x80314429))
    write(0x0671D25C, struct.pack("<II", 0x8BB981B1, 0x8C3981F1))
    write(0x0671D4BC, struct.pack("<I", 0x08B18D88))
    run(1)
    write(0x0B14BFC0, struct.pack("<I", 1))
    run(2)


def main():
    args = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__)).parse_args()
    qemu = vq.resolve_qemu_bin(args.qemu)
    with tempfile.TemporaryDirectory(prefix="s5-lumisens-") as tmp:
        path = Path(tmp)
        image, entry = build(path)
        with vq.QemuBox(qemu, "3G", [(image, BASE)], path / "run") as box:
            g = box.gdb
            g.bp(TRAP)
            vq.enable_normal_mmu(g, trap=TRAP)

            def run(phase):
                _, line = vq.run_thumb(g, entry, STACK, {TRAP}, {}, r0=phase, lr=TRAP)
                if line:
                    raise AssertionError(f"test_lumisens_arm.c phase {phase} failed at line {line}")

            exercise(g.wmem, run)
    print("[PASS] LumiSense ARM registration, layout guard, live HUD, EVF and both teardown paths")


if __name__ == "__main__":
    main()
