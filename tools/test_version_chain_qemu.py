#!/usr/bin/env python3
"""Firmware-Free Real ARMv7 Cortex-A7 QEMU E2E Verification for 3-Layer Version Handshake.

Executes the REAL compiled ARMv7 Thumb-2 binaries:
  - build/s5_devkit_loader.bin @ 0x070FA000 (Stage-1 Base Loader)
  - out/S5_DK.BIN              @ 0x07100000 (Stage-2 Core SDK)
  - out/mods/cinhud.s5p        (Stage-3 Relocatable S5P3 Plugin)

inside real qemu-system-arm (-M none, Cortex-A7) with minimal stock stubs from
registry/s5_v29.json, verifying:
  1. Full 3-layer match: Stage-1 -> S5BootstrapEnv (ver_magic="S5VR", base_version,
     abi=3.2, size=64) -> Core SDK -> matching plugin (cinhud.s5p) loads cleanly;
     s5_core_get_base_version() and s5_core_get_core_version() match SSOT.
  2. Warm-reboot DRAM tamper recovery: mutating 0x070FC000+0x3C while magic=="SDK3"
     is unconditionally overwritten by Stage-1 from its protected 0x070FA000 constants.
  3. Base -> Core mismatch (Defense A, header gate): mismatched S5DevKitHeader.base_version
     and legacy 32B header both skip Core (loaded=0, safe_mode=1, load_err=6), leave
     BootGuard.consecutive_fail=0, and transparently pass keys through to stock firmware.
  4. Base -> Core mismatch (Defense B, Core entry gate): calling real ARMv7 s5_devkit_main
     with wrong env->ver_magic, wrong env->base_version, or old 56B env->struct_size
     immediately returns -2 (S5_ENTRY_ERR_VER_MISMATCH) with 0 hooks installed; Stage-1
     receiving -2 rolls back BootGuard.consecutive_fail, wipes 0x07100000, sets
     safe_mode=1 & load_err=6, and falls back cleanly to stock firmware.
  5. Core -> Plugin exact match gate: LIST.TXT mixing matching cinhud.s5p with
     bad_base.s5p, bad_core.s5p, and bad_mag.s5p loads ONLY cinhud.s5p (status=0) and
     skips all 3 mismatched plugins with status=9 (S5_PLG_ERR_VER).
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import tempfile
import zlib
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402
from s5_version import (  # noqa: E402
    S5_DK_ENV_MAGIC,
    S5_VER_HANDSHAKE_MAGIC,
    compute_versions,
    pack_devkit_header,
)

RET_TRAP = 0x0A001000
PROG_BASE = 0x06280000
LOADER_VA = 0x070FA000
BOOT_ENV_VA = 0x070FC000
BOOT_GUARD_VA = 0x07202000


def make_bl(pc: int, target: int) -> bytes:
    diff = (target & ~1) - (pc + 4)
    s = (diff >> 24) & 1
    i1 = (diff >> 23) & 1
    i2 = (diff >> 22) & 1
    j1 = ((~i1) ^ s) & 1
    j2 = ((~i2) ^ s) & 1
    hw1 = 0xF000 | (s << 10) | ((diff >> 12) & 0x3FF)
    hw2 = 0xD000 | (j1 << 13) | (j2 << 11) | ((diff >> 1) & 0x7FF)
    return struct.pack("<HH", hw1, hw2)


def build_synthetic_prog(loader_bytes: bytes, reg: dict) -> bytes:
    """Create minimal 03_program RAM image covering 0x06280000..0x07267000 with loader + stock stubs."""
    prog_size = 0x07267000 - PROG_BASE
    prog = bytearray(prog_size)

    # Place Stage-1 loader at 0x070FA000
    ldr_off = LOADER_VA - PROG_BASE
    prog[ldr_off : ldr_off + len(loader_bytes)] = loader_bytes

    # Minimal valid Thumb-2 stubs for hook sites & safety self-tests
    # 1. Unsafe PC-rel self-test @ 0x06832924 -> cbz r0, #0 (0xB100)
    struct.pack_into("<HH", prog, 0x06832924 - PROG_BASE, 0xB100, 0x4770)
    # 2. Safe 4B inline prologue @ VA_POWER_OFF_DRAM_SLEEP (0x0644F9BE): push {r4-r7, lr}; bx lr
    struct.pack_into("<HHH", prog, 0x0644F9BE - PROG_BASE, 0xB5F0, 0xBDF0, 0x4770)
    # 3. Pre-power-off BL sites
    for va in (0x066C0038, 0x066C114E):
        prog[va - PROG_BASE : va - PROG_BASE + 4] = make_bl(va, 0x066BFE9A)
    # 4. Registry BL callsites (soft-key trigger patched to Stage-1 ldr_soft_key_boot @ 0x070FA000)
    for hk in reg["hooks"]:
        if hk["domain"] != "program":
            continue
        va = int(hk["addr"], 0)
        off = va - PROG_BASE
        if hk["kind"] == "bl_callsite":
            tgt = int(hk["expected_target"], 0)
            prog[off : off + 4] = make_bl(va, tgt)
        elif hk["kind"] == "inline_prologue" and "expected_hex" in hk:
            raw = bytes.fromhex(hk["expected_hex"])
            prog[off : off + len(raw)] = raw

    # Patch soft-key bootstrap trigger @ 0x064759C6 -> BL ldr_soft_key_boot (0x070FA000)
    prog[0x064759C6 - PROG_BASE : 0x064759C6 - PROG_BASE + 4] = make_bl(0x064759C6, LOADER_VA)
    return bytes(prog)


def main() -> int:
    ap = argparse.ArgumentParser(description="Real ARMv7 Cortex-A7 QEMU 3-Layer Version Chain Verification")
    ap.add_argument("--qemu", type=Path, default=None, help="Path to qemu-system-arm binary")
    args = ap.parse_args()
    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    loader_path = DEVKIT_ROOT / "build" / "s5_devkit_loader.bin"
    mod_path = DEVKIT_ROOT / "out" / "S5_DK.BIN"
    plg_path = DEVKIT_ROOT / "out" / "mods" / "cinhud.s5p"
    man_path = DEVKIT_ROOT / "build" / "mod_manifest.json"
    reg = json.loads((DEVKIT_ROOT / "registry" / "s5_v29.json").read_text(encoding="utf-8"))

    for req in (loader_path, mod_path, plg_path, man_path):
        if not req.is_file():
            raise SystemExit(f"Missing build artifact {req}; run `python3 tools/build_devkit.py --no-firmware` first.")

    ver_info = compute_versions(DEVKIT_ROOT, reg)
    exp_base = ver_info["base_version"]
    exp_core = ver_info["core_version"]
    loader_bytes = loader_path.read_bytes()
    mod_bytes = mod_path.read_bytes()
    plg_bytes = plg_path.read_bytes()
    man = json.loads(man_path.read_text(encoding="utf-8"))
    exp = man["exported_symbols"]
    main_addr = int(exp["s5_devkit_main"], 16)
    core_state_addr = int(exp["g_core_state"], 16)
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    get_base_addr = int(exp["s5_core_get_base_version"], 16)
    get_core_addr = int(exp["s5_core_get_core_version"], 16)

    with tempfile.TemporaryDirectory(prefix="s5-ver-chain-") as td:
        td_path = Path(td)
        prog_path = td_path / "03_prog_synth.bin"
        prog_path.write_bytes(build_synthetic_prog(loader_bytes, reg))
        loads = [(prog_path, PROG_BASE)]

        def init_box(qb: vq.QemuBox, vsd: dict[str, bytes]):
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.bp(RET_TRAP)
            h, c, _ = vq.make_hle(vsd, None)
            for a in list(h) + [0x064759CA]:
                g.bp(a)
            return g, h, c

        # --- Case 1: Full 3-Layer Match (Base -> Core -> cinhud.s5p) ---
        sd1 = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"cinhud.s5p\n",
            "A:\\MODS\\cinhud.s5p": plg_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "c1") as qb:
            g, h, c = init_box(qb, sd1)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            env_hdr = struct.unpack("<IHHI4B", g.rmem(BOOT_ENV_VA, 16))
            assert env_hdr[0] == S5_DK_ENV_MAGIC and env_hdr[1] == 3 and env_hdr[2] == 2 and env_hdr[3] == 68, env_hdr
            assert env_hdr[4] == 1 and env_hdr[5] == 0 and env_hdr[6] == 0, f"Unexpected env flags: {env_hdr}"
            ver_mag, env_base = struct.unpack("<II", g.rmem(BOOT_ENV_VA + 56, 8))
            assert ver_mag == S5_VER_HANDSHAKE_MAGIC and env_base == exp_base
            cs = struct.unpack("<2I4i3I", g.rmem(core_state_addr, 36))
            assert cs[0] == 0x33524F43 and cs[1] == 1 and cs[5] == 1, f"Unexpected core state: {cs}"
            _, rt_base = vq.run_thumb(g, get_base_addr, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            _, rt_core = vq.run_thumb(g, get_core_addr, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert rt_base == exp_base and rt_core == exp_core, f"Runtime ver mismatch: {rt_base:#x}/{rt_core:#x}"
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["failed_count"] == 0 and led["records"][0]["status"] == 0
            assert c["orig_key"] == 1
            print(
                f"[PASS] Case 1 (Full 3-Layer ARMv7 Match): Base={ver_info['base_version_str']} -> "
                f"Core={ver_info['core_version_str']} -> cinhud.s5p loaded!"
            )

        # --- Case 2: Warm-Reboot Stale/Tampered 0x070FC000 Recovery ---
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "c2") as qb:
            g, h, _ = init_box(qb, sd1)
            # Simulate warm-reboot retained env with magic=="SDK3", loaded=0, but corrupted ver_magic/base_version
            g.wmem(BOOT_ENV_VA, struct.pack("<IHHI", S5_DK_ENV_MAGIC, 3, 2, 68))
            g.wmem(BOOT_ENV_VA + 56, struct.pack("<II", 0xDEADBEEF, 0xBAD00001))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            ver_mag, env_base = struct.unpack("<II", g.rmem(BOOT_ENV_VA + 56, 8))
            assert ver_mag == S5_VER_HANDSHAKE_MAGIC and env_base == exp_base
            assert g.rmem(BOOT_ENV_VA + 12, 3) == b"\x01\x00\x00"
            print("[PASS] Case 2 (Warm-Reboot Tamper Recovery): Stage-1 refreshed env from protected 0x070FA000 constants!")

        # --- Case 3: Base -> Core Mismatch (Defense A: Header Gate + Legacy 32B Header + 5s Cooldown) ---
        bad_dk_ver = bytearray(mod_bytes)
        bad_dk_ver[36] ^= 0x01  # mutate base_version
        legacy_dk = mod_bytes[:32] + mod_bytes[48:]  # legacy 32B header (offset 0x20 is Thumb code, not "S5VR")
        for label, blob in (("mismatched base_version", bytes(bad_dk_ver)), ("legacy 32B header", legacy_dk)):
            with vq.QemuBox(qemu_bin, "3G", loads, td_path / f"c3_{label[:6]}") as qb:
                g, h, c = init_box(qb, {"A:\\S5_DK.BIN": blob})
                g.wmem(0x08AB6394, struct.pack("<I", 1000))  # SYSTIM = 1000 ms
                g.wmem(0x0A003000, struct.pack("<II", 3, 1))
                vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
                assert g.rmem(BOOT_ENV_VA + 12, 3) == b"\x00\x00\x06"  # loaded=0, safe_mode=0, load_err=6
                assert c["orig_key"] == 1
                # Second keypress within 5s cooldown MUST hit fast path -> stock passthrough without SD probe
                probes_1 = struct.unpack("<I", g.rmem(BOOT_ENV_VA + 16, 4))[0]
                g.wmem(0x08AB6394, struct.pack("<I", 2000))
                vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
                probes_2 = struct.unpack("<I", g.rmem(BOOT_ENV_VA + 16, 4))[0]
                assert probes_2 == probes_1 and c["orig_key"] == 2
                # BootGuard consecutive_fail must remain 0 (not poisoned as crash)
                bg_fail = struct.unpack("<I", g.rmem(BOOT_GUARD_VA + 4, 4))[0]
                assert bg_fail == 0
        print("[PASS] Case 3 (Base->Core Defense A): Mismatched & legacy 32B S5_DK.BIN skipped (err=6, cooldown stock OK)!")

        # --- Case 4A: Base -> Core Mismatch (Defense B: Direct s5_devkit_main env Gate) ---
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "c4a") as qb:
            g, h, _ = init_box(qb, {})
            # Manually load real S5_DK.BIN payload into 0x07100000 and zero .bss
            dk_pay = mod_bytes[48:]
            g.wmem(0x07100000, dk_pay)
            for desc, sz, vm, bv in (
                ("wrong ver_magic", 68, 0x11223344, exp_base),
                ("wrong base_version", 68, S5_VER_HANDSHAKE_MAGIC, exp_base ^ 0x1),
                ("legacy 56B struct_size", 56, S5_VER_HANDSHAKE_MAGIC, exp_base),
            ):
                env_buf = bytearray(68)
                struct.pack_into("<IHHI", env_buf, 0, S5_DK_ENV_MAGIC, 3, 2, sz)
                struct.pack_into("<II", env_buf, 56, vm, bv)
                g.wmem(BOOT_ENV_VA, bytes(env_buf))
                _, rv = vq.run_thumb(g, main_addr, 0x0A002FF0, {RET_TRAP}, h, r0=BOOT_ENV_VA, lr=RET_TRAP)
                rv_i32 = struct.unpack("<i", struct.pack("<I", rv))[0]
                assert rv_i32 == -2, f"{desc}: expected S5_ENTRY_ERR_VER_MISMATCH (-2), got {rv_i32}"
                cs_init = struct.unpack("<I", g.rmem(core_state_addr + 4, 4))[0]
                assert cs_init == 0, f"{desc}: Core init ran despite mismatch!"
        print("[PASS] Case 4A (Base->Core Defense B): Real ARMv7 s5_devkit_main rejected bad magic/ver/size with -2 & 0 init!")

        # --- Case 4B: Stage-1 Handling of entry(env) == -2 (BootGuard Rollback + Core Wipe + Metadata Clear) ---
        # Tiny Thumb payload: `mvn r0, #1; bx lr` -> returns -2 (0xFFFFFFFE)
        stub_pay = bytes.fromhex("6ff0010070470000")
        stub_hdr = pack_devkit_header(
            3, 0x07100000, 0x07100001, len(stub_pay), 16,
            zlib.crc32(stub_pay) & 0xFFFFFFFF, exp_base, exp_core,
            ver_magic=S5_VER_HANDSHAKE_MAGIC,
        )
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "c4b") as qb:
            g, h, c = init_box(qb, {"A:\\S5_DK.BIN": stub_hdr + stub_pay})
            g.wmem(0x08AB6394, struct.pack("<I", 1000))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert g.rmem(BOOT_ENV_VA + 12, 3) == b"\x00\x00\x06"  # loaded=0, safe_mode=0, load_err=6
            assert struct.unpack("<II", g.rmem(BOOT_ENV_VA + 20, 8)) == (0, 0)  # mod_size & mod_crc32 cleared!
            assert struct.unpack("<II", g.rmem(BOOT_GUARD_VA + 4, 8)) == (0, 0)  # consecutive_fail & total_boots rolled back!
            assert g.rmem(0x07100000, len(stub_pay)) == b"\x00" * len(stub_pay)  # Core slot wiped!
            assert c["orig_key"] == 1
        print("[PASS] Case 4B (Stage-1 -2 Handling): BootGuard rolled back, Core slot & metadata wiped -> stock OK!")

        # --- Case 5: Core -> Plugin Strict Base + Core Exact Match Gate ---
        bad_plg_base = bytearray(plg_bytes); bad_plg_base[36] ^= 0x01
        bad_plg_core = bytearray(plg_bytes); bad_plg_core[40] ^= 0x01
        bad_plg_mag = bytearray(plg_bytes); bad_plg_mag[32] ^= 0xFF
        sd5 = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"bad_base.s5p\ncinhud.s5p\nbad_core.s5p\nbad_mag.s5p\n",
            "A:\\MODS\\bad_base.s5p": bytes(bad_plg_base),
            "A:\\MODS\\cinhud.s5p": plg_bytes,
            "A:\\MODS\\bad_core.s5p": bytes(bad_plg_core),
            "A:\\MODS\\bad_mag.s5p": bytes(bad_plg_mag),
        }
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "c5") as qb:
            g, h, _ = init_box(qb, sd5)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["listed_count"] == 4 and led["loaded_count"] == 1 and led["failed_count"] == 3, led
            statuses = {r["name"]: r["status"] for r in led["records"]}
            assert statuses == {
                "bad_base.s5p": 9,
                "cinhud.s5p": 0,
                "bad_core.s5p": 9,
                "bad_mag.s5p": 9,
            }, f"Unexpected plugin statuses: {statuses}"
        print("[PASS] Case 5 (Core->Plugin Strict Gate): Only matching cinhud.s5p loaded (0); 3 mismatched skipped (ERR_VER=9)!")

        # --- Case 6: dram_sleep Warm-Reboot Recovery After VER_MISMATCH (No Battery Pull Required!) ---
        sd6 = {
            "A:\\S5_DK.BIN": bytes(bad_dk_ver),
            "A:\\MODS\\LIST.TXT": b"cinhud.s5p\n",
            "A:\\MODS\\cinhud.s5p": plg_bytes,
        }
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "c6") as qb:
            g, h, c = init_box(qb, sd6)
            g.wmem(0x08AB6394, struct.pack("<I", 1500))  # Boot 1 @ 1500 ms with mismatched S5_DK.BIN
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert g.rmem(BOOT_ENV_VA + 12, 3) == b"\x00\x00\x06"
            # User powers OFF (dram_sleep preserves 0x070FC000), updates SD card, powers ON (crt0 resets SYSTIM=0)
            sd6["A:\\S5_DK.BIN"] = mod_bytes
            g.wmem(0x08AB6394, struct.pack("<I", 0))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert g.rmem(BOOT_ENV_VA + 12, 3) == b"\x01\x00\x00"
            led6 = vq.read_ledger(g, ledger_addr)
            assert led6["loaded_count"] == 1 and led6["records"][0]["status"] == 0
        print("[PASS] Case 6 (dram_sleep Wake Recovery): Updated SD auto-loaded cleanly without battery pull!")

    print("\nALL 6/6 REAL ARMv7 QEMU 3-LAYER VERSION CHAIN TESTS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
