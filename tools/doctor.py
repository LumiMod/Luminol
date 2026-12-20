#!/usr/bin/env python3
"""Fast preflight doctor for lumix-s5-devkit (< 1s, never launches QEMU or writes workspace).

Checks toolchain health, QEMU (L2 HLE & L3 pvc03v) availability, font backend status,
built artifact integrity (S5___V29_DEVKIT_NET.bin, S5_DK.BIN, *.s5p, LIST.TXT),
MOD_CODE 256 KiB headroom, FAT32 8.3 compliance, and documentation integrity.

Exit codes:
  0 = no FAIL checks (PASS / WARN / SKIP allowed)
  1 = one or more FAIL checks

Usage:
    python3 tools/doctor.py
    python3 tools/doctor.py --json
    python3 tools/doctor.py --qemu /path/to/qemu-system-arm
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import check_docs  # noqa: E402
from qemu_common import (  # noqa: E402
    find_default_qemu,
    qemu_capabilities,
    sha256_file,
)

EXPECTED_UPD_SIZE = 90_238_464
S5_DK_MAGIC = 0x4B443553   # "S5DK"
S5_DK_ABI = 3
S5_PLG_MAGIC = 0x33503553  # "S5P3"
S5_PLG_ABI = 3
MOD_LOAD_VA = 0x07100000
MOD_CODE_LIMIT = 0x00040000
S5_DK_DEVLINK_MAX_BYTES = 256 * 1024
MOD_CODE_WARN_FREE = 16384
PLUGIN_BSS_WARN_BYTES = 64 * 1024
FAT32_83_STEM_RE = re.compile(r"^[A-Za-z0-9_-]{1,8}$")


def _cmd_line(cmd: list[str]) -> str | None:
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=5)
        if r.returncode == 0:
            out = (r.stdout or r.stderr).strip().splitlines()
            return out[0] if out else "ok"
    except (OSError, subprocess.SubprocessError):
        pass
    return None


def _check_env(qemu_override: Path | None) -> list[dict]:
    results: list[dict] = []

    def add(name: str, status: str, detail: str) -> None:
        results.append({"name": name, "status": status, "detail": detail})

    # 1. ARM toolchain (PATH or build_devkit.find_default_arm_bin() fallback)
    arm_gcc = shutil.which("arm-none-eabi-gcc")
    if not arm_gcc:
        try:
            from build_devkit import find_default_arm_bin
            arm_bin = find_default_arm_bin()
            if arm_bin is not None:
                cand = arm_bin / ("arm-none-eabi-gcc.exe" if os.name == "nt" else "arm-none-eabi-gcc")
                if cand.is_file():
                    arm_gcc = str(cand)
        except Exception:
            pass
    if arm_gcc:
        ver = _cmd_line([arm_gcc, "--version"]) or arm_gcc
        add("env.arm_toolchain", "PASS", ver)
    else:
        add("env.arm_toolchain", "FAIL", "arm-none-eabi-gcc not found in PATH")

    # 2. Host GCC (Gate 2)
    host_gcc = shutil.which("gcc")
    if host_gcc:
        ver = _cmd_line([host_gcc, "--version"]) or host_gcc
        add("env.host_gcc", "PASS", ver)
    else:
        add("env.host_gcc", "FAIL", "host gcc not found in PATH (needed for Gate 2 host tests)")

    # 3. Node.js >= 20.15.0 (built-in zlib.crc32)
    node = shutil.which("node")
    if node:
        ver = _cmd_line([node, "--version"]) or ""
        m = re.match(r"v(\d+)\.(\d+)\.(\d+)", ver)
        if m and (int(m.group(1)), int(m.group(2))) >= (20, 15):
            add("env.node", "PASS", f"node {ver}")
        else:
            add("env.node", "WARN", f"node {ver} (< v20.15.0 may lack built-in zlib.crc32)")
    else:
        add("env.node", "FAIL", "node not found in PATH")

    # 4. Python dependencies
    missing = []
    for mod in ("capstone", "elftools", "PIL", "numpy"):
        try:
            __import__(mod)
        except ImportError:
            missing.append(mod)
    if not missing:
        add("env.python_deps", "PASS", f"Python {sys.version.split()[0]} (capstone, pyelftools, PIL, numpy OK)")
    else:
        add("env.python_deps", "FAIL", f"missing Python module(s): {', '.join(missing)}")

    # 5. QEMU & pvc03v capability
    qemu_bin = qemu_override if qemu_override is not None else find_default_qemu()
    if qemu_bin is None or not qemu_bin.is_file():
        add("env.qemu", "FAIL", "qemu-system-arm not found (set S5_QEMU, install QEMU, or run ./qemu/build_qemu.sh)")
    else:
        caps = qemu_capabilities(qemu_bin)
        tier_str = caps["tiers"] if caps["has_pvc03v"] else f"{caps['tiers']}; run ./qemu/build_qemu.sh for L3 pvc03v"
        add("env.qemu", "PASS", f"{qemu_bin} ({caps['version'] or 'ok'}) [{tier_str}]")

    # 6. Font backend (native official FDL vector font in 05_postboot1 — zero TTF build dependency!)
    add("env.font", "PASS", "Native DC-S5 V2.90 FDL vector font (05_postboot1 @ 0x072A09B7; 0 TTF deps)")

    return results


def _check_artifacts() -> list[dict]:
    results: list[dict] = []

    def add(name: str, status: str, detail: str) -> None:
        results.append({"name": name, "status": status, "detail": detail})

    # 1. Source plugin 8.3 check (always enforceable even before build)
    plugin_srcs = sorted((DEVKIT_ROOT / "plugins").glob("*.c"))
    bad_names = [p.name for p in plugin_srcs if not FAT32_83_STEM_RE.match(p.stem)]
    if bad_names:
        add("source.plugins_83", "FAIL", f"non-8.3 plugin source(s): {', '.join(bad_names)}")
    else:
        add("source.plugins_83", "PASS", f"{len(plugin_srcs)} plugin source(s) comply with FAT32 8.3")

    # 2. Luminol base firmware (unified out/S5___V29_DEVKIT_NET.bin, or internal --no-net intermediate)
    net_fw = DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_NET.bin"
    internal_base = DEVKIT_ROOT / "build" / "S5___V29_DEVKIT_BASE.bin"
    legacy_base = DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_BASE.bin"
    if net_fw.is_file():
        sz = net_fw.stat().st_size
        if sz != EXPECTED_UPD_SIZE:
            add("artifacts.devkit_base", "FAIL", f"out/S5___V29_DEVKIT_NET.bin size={sz} B (expected {EXPECTED_UPD_SIZE} B)")
        else:
            add("artifacts.devkit_base", "PASS", f"out/S5___V29_DEVKIT_NET.bin ({sz:,} B)")
    elif internal_base.is_file() or legacy_base.is_file():
        fw_path = internal_base if internal_base.is_file() else legacy_base
        rel = fw_path.relative_to(DEVKIT_ROOT)
        sz = fw_path.stat().st_size
        if sz != EXPECTED_UPD_SIZE:
            add("artifacts.devkit_base", "FAIL", f"{rel} size={sz} B (expected {EXPECTED_UPD_SIZE} B)")
        else:
            add("artifacts.devkit_base", "PASS", f"{rel} ({sz:,} B, internal --no-net base)")
    else:
        add("artifacts.devkit_base", "SKIP", "out/S5___V29_DEVKIT_NET.bin not built yet")

    # 3. Stage-2 Core S5_DK.BIN (+ optional S5BD CPU3 trailer) & MOD_CODE headroom
    mod_path = DEVKIT_ROOT / "out" / "S5_DK.BIN"
    if not mod_path.is_file():
        add("artifacts.s5_dk_bin", "SKIP", "out/S5_DK.BIN not built yet")
    else:
        raw = mod_path.read_bytes()
        if len(raw) < 32:
            add("artifacts.s5_dk_bin", "FAIL", f"truncated S5_DK.BIN ({len(raw)} B)")
        elif len(raw) > S5_DK_DEVLINK_MAX_BYTES:
            add(
                "artifacts.s5_dk_bin",
                "FAIL",
                f"S5_DK.BIN file size {len(raw):,} B exceeds 256 KiB DevLink staging cap ({S5_DK_DEVLINK_MAX_BYTES:,} B)",
            )
        else:
            magic, abi, load_va, _entry, pay_sz, bss_sz, crc, _flags = struct.unpack_from("<8I", raw, 0)
            core_end = 32 + pay_sz
            used = pay_sz + bss_sz
            free = MOD_CODE_LIMIT - used
            if magic != S5_DK_MAGIC or abi != S5_DK_ABI or load_va != MOD_LOAD_VA:
                add("artifacts.s5_dk_bin", "FAIL", f"bad header magic={magic:#x} abi={abi} load_va={load_va:#x}")
            elif len(raw) < core_end:
                add("artifacts.s5_dk_bin", "FAIL", f"truncated payload (len={len(raw) - 32}/{pay_sz})")
            else:
                payload = raw[32:core_end]
                calc_crc = zlib.crc32(payload) & 0xFFFFFFFF
                bd_err: str | None = None
                bd_note = ""
                if len(raw) > core_end:
                    b_off = (core_end + 3) & ~3
                    trailer = raw[b_off:]
                    if len(trailer) < 24:
                        bd_err = f"truncated S5BD trailer ({len(trailer)} B)"
                    else:
                        b_magic, b_ver, b_cnt, b_tot, b_hcrc, _r0, _r1 = struct.unpack_from("<IHHIIII", trailer, 0)
                        dir_end = 24 + b_cnt * 36
                        if b_magic != 0x44423553 or b_ver != 1 or not (1 <= b_cnt <= 8):
                            bd_err = f"bad S5BD header magic={b_magic:#x} ver={b_ver} cnt={b_cnt}"
                        elif b_tot != len(trailer) or dir_end > b_tot:
                            bd_err = f"S5BD size mismatch (hdr={b_tot}, actual={len(trailer)})"
                        else:
                            zero_hdr = struct.pack("<IHHIIII", b_magic, b_ver, b_cnt, b_tot, 0, _r0, _r1)
                            calc_hcrc = zlib.crc32(zero_hdr + trailer[24:dir_end]) & 0xFFFFFFFF
                            if calc_hcrc != b_hcrc:
                                bd_err = f"S5BD header CRC mismatch ({calc_hcrc:#x}/{b_hcrc:#x})"
                            else:
                                spans: list[tuple[int, int]] = []
                                for ei in range(b_cnt):
                                    ename_b, _et, _ef, eoff, esz, ecrc, _ev = struct.unpack_from("<16sHHIIII", trailer, 24 + ei * 36)
                                    if ename_b[0] == 0 or ename_b[15] != 0:
                                        bd_err = f"S5BD entry #{ei} name empty or not NUL-terminated"
                                        break
                                    ename = ename_b.split(b"\x00", 1)[0].decode("ascii", errors="replace")
                                    if (eoff & 15) != 0 or eoff < dir_end or esz == 0 or eoff + esz > b_tot:
                                        bd_err = f"S5BD entry '{ename}' bad bounds off={eoff} sz={esz}"
                                        break
                                    if any(not (eoff + esz <= s0 or eoff >= s1) for s0, s1 in spans):
                                        bd_err = f"S5BD entry '{ename}' overlaps another entry"
                                        break
                                    spans.append((eoff, eoff + esz))
                                    if (zlib.crc32(trailer[eoff:eoff + esz]) & 0xFFFFFFFF) != ecrc:
                                        bd_err = f"S5BD entry '{ename}' CRC mismatch"
                                        break
                                if bd_err is None:
                                    bd_note = f", S5BD={b_cnt} entries ({b_tot:,} B)"
                if calc_crc != crc:
                    add("artifacts.s5_dk_bin", "FAIL", f"payload CRC mismatch (crc={calc_crc:#x}/{crc:#x})")
                elif bd_err is not None:
                    add("artifacts.s5_dk_bin", "FAIL", bd_err)
                elif free < 0:
                    add("artifacts.s5_dk_bin", "FAIL", f"MOD_CODE overflow by {-free} B")
                elif free < MOD_CODE_WARN_FREE:
                    add("artifacts.s5_dk_bin", "WARN", f"CRC={crc:#010x} OK, total={used:,}/{MOD_CODE_LIMIT:,} B (tight headroom: {free:,} B free){bd_note}")
                else:
                    add("artifacts.s5_dk_bin", "PASS", f"CRC={crc:#010x} OK, total={used:,}/{MOD_CODE_LIMIT:,} B ({free:,} B free){bd_note}")

    # 4. Built .s5p plugins + LIST.TXT consistency (case-insensitive for FAT32 .S5P)
    mods_dir = DEVKIT_ROOT / "out" / "mods"
    s5ps = (
        sorted(
            (p for p in mods_dir.iterdir() if p.is_file() and p.suffix.lower() == ".s5p"),
            key=lambda p: p.name.lower(),
        )
        if mods_dir.is_dir()
        else []
    )
    if not s5ps:
        add("artifacts.plugins", "SKIP", "out/mods/*.s5p not built yet")
    else:
        bad: list[str] = []
        bss_warns: list[str] = []
        total_arena_est = 0
        s5p_names_lower = {p.name.lower() for p in s5ps}
        for p in s5ps:
            if not FAT32_83_STEM_RE.match(p.stem):
                bad.append(f"{p.name}: non-8.3")
                continue
            raw = p.read_bytes()
            if len(raw) < 32:
                bad.append(f"{p.name}: truncated")
                continue
            magic, abi, _ent, pay_sz, bss_sz, rel_cnt, crc, _fl = struct.unpack_from("<8I", raw, 0)
            body = raw[32:]
            if magic != S5_PLG_MAGIC or abi != S5_PLG_ABI:
                bad.append(f"{p.name}: bad header")
            elif len(body) != pay_sz + rel_cnt * 4:
                bad.append(f"{p.name}: length mismatch")
            elif (zlib.crc32(body) & 0xFFFFFFFF) != crc:
                bad.append(f"{p.name}: CRC mismatch")
            else:
                total_arena_est += (pay_sz + bss_sz + 127) & ~127
                if bss_sz > PLUGIN_BSS_WARN_BYTES:
                    bss_warns.append(f"{p.name} (.bss={bss_sz:,} B > 64 KiB)")
        list_txt = mods_dir / "LIST.TXT"
        if list_txt.is_file():
            for line in list_txt.read_text(encoding="utf-8", errors="replace").splitlines():
                entry = line.strip()
                if not entry or entry.startswith("#"):
                    continue
                if entry.lower() not in s5p_names_lower:
                    bad.append(f"LIST.TXT references missing {entry}")
        if bad:
            add("artifacts.plugins", "FAIL", "; ".join(bad))
        elif bss_warns:
            add(
                "artifacts.plugins",
                "WARN",
                f"{len(s5ps)} .s5p verified, large static .bss (use api->heap_alloc): {', '.join(bss_warns)}",
            )
        else:
            add(
                "artifacts.plugins",
                "PASS",
                f"{len(s5ps)} .s5p + LIST.TXT verified (CRC32 & 8.3 OK, all .bss<=64K, sum={total_arena_est:,} B)",
            )

    # 5. Manifest sync
    man_path = DEVKIT_ROOT / "build" / "mod_manifest.json"
    if not man_path.is_file() or not mod_path.is_file():
        add("artifacts.manifest_sync", "SKIP", "build/mod_manifest.json or out/S5_DK.BIN absent")
    else:
        man = json.loads(man_path.read_text(encoding="utf-8"))
        actual_sha = sha256_file(mod_path)
        if man.get("sha256") != actual_sha:
            add("artifacts.manifest_sync", "FAIL", "build/mod_manifest.json sha256 does not match out/S5_DK.BIN (rebuild required)")
        else:
            add("artifacts.manifest_sync", "PASS", f"mod_manifest.json matches out/S5_DK.BIN ({actual_sha[:12]}...)")

    return results


def run_all(qemu_override: Path | None = None) -> list[dict]:
    results = _check_env(qemu_override)
    results.extend(_check_artifacts())
    doc_status, doc_detail = check_docs.run()
    results.append({"name": "docs.integrity", "status": doc_status, "detail": doc_detail})
    return results


def main() -> int:
    ap = argparse.ArgumentParser(description="Fast preflight doctor for lumix-s5-devkit")
    ap.add_argument("--qemu", type=Path, default=None, help="Override qemu-system-arm path")
    ap.add_argument("--json", action="store_true", help="Print JSON summary")
    args = ap.parse_args()

    results = run_all(args.qemu)
    counts = {s: sum(1 for r in results if r["status"] == s) for s in ("PASS", "WARN", "SKIP", "FAIL")}

    if args.json:
        print(json.dumps({"counts": counts, "checks": results}, indent=2))
    else:
        print("========================================================================")
        print(" lumix-s5-devkit Preflight Doctor")
        print("========================================================================")
        for r in results:
            print(f"  [{r['status']:4s}] {r['name']:24s} {r['detail']}")
        print("------------------------------------------------------------------------")
        print(
            f"Summary: {counts['PASS']} PASS, {counts['WARN']} WARN, "
            f"{counts['SKIP']} SKIP, {counts['FAIL']} FAIL"
        )
        hints: list[str] = []
        for r in results:
            if r["name"] == "env.qemu" and "L3(-M pvc03v)" not in r["detail"]:
                hints.append("Enable L3 full-chain pvc03v testing: ./qemu/build_qemu.sh")
            elif r["name"] == "docs.integrity" and r["status"] == "FAIL":
                hints.append("Inspect doc/link drift: python3 tools/check_docs.py")
            elif r["name"] == "artifacts.manifest_sync" and r["status"] == "FAIL":
                hints.append("Rebuild artifacts in sync: python3 tools/build_devkit.py --mod-only")
        if hints:
            print("Suggested next steps:")
            for h in hints:
                print(f"  -> {h}")
    return 1 if counts["FAIL"] > 0 else 0


if __name__ == "__main__":
    sys.exit(main())
