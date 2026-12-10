#!/usr/bin/env python3
"""Verify hrexp.s5p against V2.90 exposure code under Cortex-A7 HLE.

The test exercises native exposure settings and plugin lifecycle. The sensor
and multi-frame image synthesis are outside the HLE model.
"""
from __future__ import annotations

import argparse
import json
import struct
import subprocess
import tempfile
from pathlib import Path

import verify_qemu as vq
from deploy_sd import build_list_txt, parse_list_txt

ROOT = Path(__file__).resolve().parent.parent
NAME = "hrexp.s5p"
LIST = r"A:\MODS\LIST.TXT"
SP = 0x0A002FE0
TRAP = 0x0A003F00
STAGE = 0x0A010000
HIGHRES = 0x08CC57C2
HANDHELD = 0x08CC57C8
MIRROR_HOOK = 0x06782F6C
TV_RANGE = 0x08AB1B68
AE_INPUT = 0x0A003200
AE_CAPTURE = 0x0A003300
TV_8 = -768
TV_60 = -1536
TV_FAST = 3328
ISO_50, ISO_100, ISO_3200, ISO_51200, ISO_204800, ISO_AUTO = 2, 5, 20, 36, 42, 43

LIMITS = {
    0x064AE3BC: struct.pack("<i", TV_60),
    0x067843D0: struct.pack("<i", TV_60),
    0x06453076: bytes.fromhex("2a 2c"),
    0x06453264: bytes.fromhex("2a 2c"),
    0x06453268: bytes.fromhex("2a 24"),
    0x0645334E: bytes.fromhex("2a 2c"),
    0x06453352: bytes.fromhex("2a 24"),
    0x06457AA4: bytes.fromhex("24 2c"),
    0x06457AAC: bytes.fromhex("24 24"),
    0x0645ED10: bytes.fromhex("24 2c"),
}
SITES = {**{address: 4 for address in LIMITS}, MIRROR_HOOK: 4}

# Native calls are executed in the guest. The listed scene predicates
# simulate a normal still-photo M-mode session with no special scene active.
SCENE_PREDICATES = (
    0x066B18F0, 0x066B1904, 0x066B1908, 0x066B1924, 0x066B232E,
    0x066B2340, 0x066B501E, 0x066B6B98, 0x066B6BAA, 0x066BA642,
    0x066A07F4, 0x066A0C0C, 0x066A2034, 0x066AC2EC, 0x066B27DE,
    0x066B4A50, 0x066B69F0, 0x066B82B4, 0x0645462E, 0x066AB39E,
    0x0646798A, 0x06806946, 0x06806952, 0x0667A442, 0x06465004,
    0x06686326, 0x066BAAE6,
)


def verify_policy(run, g: vq.GDB, *, enabled: bool) -> None:
    g.wmem(0x08CC1864, b"\x00")
    g.wmem(0x08CC5488, bytes(12))
    g.wmem(0x08CB0F18, bytes.fromhex("01 00 05 00 00 00 00 00 01 00 2b 00"))
    g.wmem(0x08CC1820, b"\x12")  # M mode.
    for highres in (False, True):
        slow_limit = TV_60 if enabled or not highres else TV_8
        g.wmem(HIGHRES, bytes([highres]))
        g.wmem(TV_RANGE, bytes.fromhex(
            "41 00 41 00 24 00 00 04 00 09 ff 7f 00 04 00 09 "
            "00 0d 00 fa 00 0d 00 0d 00 fa 00 fa ff 7f 00 00 "
            "dc 33 fc 06 dc 33 fc 06"
        ))
        g.wmem(SP, bytes(8))  # Remaining arguments of the native range initializer.
        run(0x06784104)
        assert struct.unpack("<hh", g.rmem(TV_RANGE + 0x10, 4)) == (TV_FAST, slow_limit)
        for requested in (-1700, TV_60, -853, TV_8, 0, TV_FAST, 3584):
            expected = min(TV_FAST, max(slow_limit, requested))
            assert run(0x064685D6, r0=requested & 0xFFFFFFFF) == (expected & 0xFFFFFFFF)

        assert run(0x06782E52, r0=0x12) == int(not highres), "Bulb eligibility changed"
        for expanded in (False, True):
            g.wmem(0x08CC548C, struct.pack("<I", int(expanded) << 20))
            lower = ISO_50 if expanded else ISO_100
            upper = ISO_204800 if expanded else ISO_51200
            if highres and not enabled:
                upper = ISO_3200
            auto_limit = (ISO_51200 if enabled else ISO_3200) if highres else ISO_204800
            for iso in (ISO_50, ISO_100, ISO_3200, 21, ISO_51200, 37, ISO_204800):
                assert run(0x06452EE2, r0=iso) == int(lower <= iso <= upper)
                assert run(0x064530B6, r0=iso) == min(upper, max(lower, iso))
            for iso in (ISO_3200, ISO_51200, ISO_204800, ISO_AUTO):
                g.wmem(0x062AF0E8, bytes([iso]))
                assert run(0x0645EC50, r0=iso) == int(iso <= auto_limit or iso == ISO_AUTO)
                assert run(0x0645793A) == (iso if iso == ISO_AUTO else min(auto_limit, iso))

    # The AE calculation has a separate slow shutter floor. Stop where
    # the native function has selected r7, before it applies the clamp.
    g.wmem(AE_INPUT + 8, struct.pack("<I", AE_CAPTURE))
    for handheld, expected in ((False, TV_60 if enabled else TV_8), (True, 0)):
        g.wmem(AE_CAPTURE + 0x1EF, bytes([handheld, 1]))
        run(0x064AE346, stop=0x064AE408, r0=AE_INPUT)
        assert g.rreg(7) == (expected & 0xFFFFFFFF)

    # Keep the native handheld branch and the shutter outside M mode intact.
    for mode, handheld, requested, preview, expected in (
        (0x12, False, -853, TV_8, -853 if enabled else TV_8),
        (0x12, False, TV_60, TV_8, TV_60 if enabled else TV_8),
        (0x12, False, -1700, TV_8, TV_8),
        (0x12, False, 0x4000, TV_8, TV_8),
        (0x12, False, TV_60, -682, -682),
        (0x12, True, TV_60, TV_8, TV_8),
        (0, False, TV_60, TV_8, TV_8),
    ):
        g.wmem(0x08CC1820, bytes([mode]))
        g.wmem(HANDHELD, bytes([handheld]))
        g.wmem(0x08CC57BE, struct.pack("<h", requested))
        g.wmem(0x08CA8180, struct.pack("<h", preview))
        g.wmem(0x08CC1936, struct.pack("<h", 256))
        run(0x06782ED4, stop=0x06782FB0)
        assert struct.unpack("<h", g.rmem(0x08CC1936, 2)) == (expected,)
        assert struct.unpack("<h", g.rmem(0x08CA8180, 2)) == (preview,)

    g.wmem(0x08CC1820, b"\x12")
    g.wmem(TV_RANGE + 0x28, struct.pack("<I", 3))  # 1/3-stop dial increments.
    g.wmem(0x08CC1936, struct.pack("<h", TV_8))
    if enabled:
        for expected in (-853, -938, -1024, -1109, -1194, -1280, -1365, -1450, TV_60):
            assert run(0x06783904, stop=0x06783938, r0=0x12, r1=0xFFFFFFFF) == (expected & 0xFFFFFFFF)
            g.wmem(0x08CC57BE, struct.pack("<h", expected))
            g.wmem(0x08CA8180, struct.pack("<h", TV_8))
            run(0x06782ED4, stop=0x06782FB0)
            assert struct.unpack("<h", g.rmem(0x08CC1936, 2)) == (expected,)
        assert run(0x06783904, stop=0x06783938, r0=0x12, r1=1) == (-1450 & 0xFFFFFFFF)
    dial_floor = TV_60 if enabled else TV_8
    assert run(0x06783904, stop=0x06783938, r0=0x12, r1=0xFFFFFFFF) == (dial_floor & 0xFFFFFFFF)

    g.wmem(HIGHRES, b"\x00")


def verify_lifecycle(qemu, loads, temp, sd, addresses, binary):
    with vq.QemuBox(qemu, "3G", loads, temp / "guest") as box:
        g = box.gdb
        g.wmem(TRAP, b"\x00\xbf\x00\xbf")
        g.bp(TRAP)
        vq.enable_normal_mmu(g, trap=TRAP)
        h, counts, _ = vq.make_hle(sd)
        h.update(dict.fromkeys(SCENE_PREDICATES, lambda cpu: cpu.wreg(0, 0)))
        for pc in (*h, 0x06642F60, 0x0685942E, 0x06782FB0, 0x06783938, 0x064AE408):
            g.bp(pc)

        def run(pc, stop=TRAP, **regs):
            stopped, value = vq.run_thumb(g, pc, SP, {stop}, h, lr=TRAP, **regs)
            assert stopped == stop
            return value

        def snapshot():
            return {pc: g.rmem(pc, size) for pc, size in SITES.items()}

        def assert_patched():
            now = snapshot()
            for pc, replacement in LIMITS.items():
                assert now[pc] == replacement + stock[pc][len(replacement):], f"limit at {pc:#x}"
            assert now[MIRROR_HOOK] != stock[MIRROR_HOOK]

        def hot_load(result, init_rc):
            g.wmem(SP, struct.pack("<II", 0, STAGE + 0x1000))
            g.wmem(STAGE + 0x1000, bytes(4))
            actual = run(addresses["s5_plugin_hot_load"], r0=STAGE, r1=STAGE + 32, r2=len(binary))
            why = struct.unpack("<i", g.rmem(STAGE + 0x1000, 4))[0]
            assert (actual, why) == (result, init_rc), (actual, why)

        stock = snapshot()
        run(0x06642F5C, stop=0x06642F60)
        ledger = vq.read_ledger(g, addresses["g_plugin_ledger"])
        assert ledger["loaded_count"] == 1 and ledger["failed_count"] == 0, ledger
        assert ledger["records"][0]["name"] == NAME
        assert_patched()
        verify_policy(run, g, enabled=True)
        print("[PASS] hrexp: cold load, ISO and shutter bounds, AE floor, Bulb gate, LCD mirror and dial")

        g.wmem(STAGE, NAME.encode("ascii") + b"\0")
        g.wmem(STAGE + 32, binary)
        adjacent = 0x06453078
        owned = 0x06453076
        g.wmem(adjacent, b"\x00\xbf")  # Simulate another writer to the adjacent halfword.
        assert run(addresses["s5_plugin_unload"], r0=STAGE) == 0
        assert snapshot() == {**stock, owned: stock[owned][:2] + b"\x00\xbf"}
        hot_load(6, -3)  # S5_PLG_ERR_INIT: fingerprint mismatch.
        assert snapshot() == {**stock, owned: stock[owned][:2] + b"\x00\xbf"}
        g.wmem(adjacent, stock[owned][2:])
        print("[PASS] hrexp: unload restores owned bytes and leaves adjacent bytes intact")

        for busy_flag in (HIGHRES, 0x08AA7A74, 0x08AA7A8C, 0x08AA7EF8, 0x0B3939D8):
            g.wmem(busy_flag, b"\x01")
            hot_load(6, -2)
            assert snapshot() == stock
            g.wmem(busy_flag, b"\x00")
        hot_load(0, 0)
        assert_patched()
        print("[PASS] hrexp: reject all five busy conditions and reload cleanly once idle")

        run(0x0644F9BE)
        assert counts["power_off_dram_sleep"] == 1
        assert snapshot() == stock
        verify_policy(run, g, enabled=False)
        sd[LIST] = b"# hrexp.s5p\n"
        run(0x06642F5C, stop=0x06642F60)
        assert vq.read_ledger(g, addresses["g_plugin_ledger"])["loaded_count"] == 0
        assert snapshot() == stock
        print("[PASS] hrexp: power-off restores stock bounds and a warm boot respects an opt-out")


def main() -> None:
    parser = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__))
    args = parser.parse_args()
    qemu = vq.resolve_qemu_bin(args.qemu)
    binary = (args.mods_dir / NAME).read_bytes()
    plugin_files = [path.name for path in args.mods_dir.glob("*.s5p")]
    assert NAME not in parse_list_txt((args.mods_dir / "LIST.TXT").read_text(encoding="utf-8"))
    assert NAME not in parse_list_txt(build_list_txt(plugin_files, enable_sfx=False, enable_neon=False))
    manifest = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    addresses = {name: int(address, 16) for name, address in manifest["exported_symbols"].items()}
    sd = {
        r"A:\S5_DK.BIN": args.mod_bin.read_bytes(),
        LIST: b"hrexp.s5p\n",
        r"A:\MODS\hrexp.s5p": binary,
    }

    with tempfile.TemporaryDirectory(prefix="s5-hrexp-qemu-") as directory:
        temp = Path(directory)
        unpacked = temp / "unpacked"
        subprocess.run([
            "node", str(ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpacked), "--indices", "3,5,7",
        ], check=True)
        loads = [
            (unpacked / "03_program.bin", 0x06280000),
            (unpacked / "05_postboot1.bin", 0x07267000),
            (unpacked / "07_postboot3.bin", 0x07707000),
        ]
        verify_lifecycle(qemu, loads, temp, sd, addresses, binary)


if __name__ == "__main__":
    main()
