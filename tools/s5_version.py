#!/usr/bin/env python3
"""Single-Source-of-Truth Automatic Version Derivation & Binary Header Codec for Luminol.

Automatically computes deterministic, reproducible versions for the 3-layer boot chain:
  - Layer 1 (Unified Base Firmware: Stage-1 Loader @ 0x070FA000 + [30] rootfs1): S5_BASE_VERSION
      Derived from registry/s5_v29.json base_abi_{major,minor} + 16-bit SHA-256 fingerprint
      of loader/s5_devkit_abi.h, loader/s5_devkit_loader.c, sdk/include/s5_memmap.h, and
      the CPU3 unified-base runtime sources under linux/.
  - Layer 2 (Stage-2 Core SDK A:\\S5_DK.BIN): S5_CORE_VERSION
      Derived from registry/s5_v29.json core_abi_{major,minor} + 16-bit SHA-256 fingerprint
      of registry/s5_v29.json, loader/s5_devkit_abi.h, core/*.c, sdk/include/*.h,
      sdk/include/common/*.h, and sdk/src/*.c (strictly excluding sdk/include/generated/*).
  - Layer 3 (Stage-3 Relocatable Plugins A:\\MODS\\*.s5p):
      Stamped with S5_VER_HANDSHAKE_MAGIC + req_base_version + req_core_version in their
      48-byte S5PluginHeader and verified against BOTH runtime base_version and core_version.

Because S5_BASE_VERSION hashes only unified-base/memmap contracts while S5_CORE_VERSION hashes
Core/SDK contracts, editing Core or plugins NEVER mutates S5_BASE_VERSION (preserving
`--mod-only` zero-NAND-reflash workflows), whereas any base/memmap edit automatically
bumps S5_BASE_VERSION and blocks mismatched Core/plugins cleanly back to stock firmware.
"""

from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import tempfile
from pathlib import Path
from typing import Any

DEVKIT_ROOT = Path(__file__).resolve().parent.parent

S5_DK_HDR_MAGIC = 0x4B443553         # "S5DK"
S5_DK_ENV_MAGIC = 0x334B4453         # "SDK3"
S5_PLG_HDR_MAGIC = 0x33503553        # "S5P3"
S5_VER_HANDSHAKE_MAGIC = 0x52563553  # "S5VR"
S5_LDR_STAMP_MAGIC = 0x4D545335      # "5STM" (Stage-1 Loader .rodata version stamp)

S5_DK_ABI_MAJOR = 3
S5_PLG_ABI_MAJOR = 3

S5_DK_HDR_SIZE = 48
S5_DK_HDR_FMT = "<12I"
S5_PLG_HDR_SIZE = 48
S5_PLG_HDR_FMT = "<12I"

LOADER_VA = 0x070FA000
LOADER_CAVE_SIZE = 0x2000
PROG_BASE_LOW = 0x06280000


def format_version(ver: int) -> str:
    """Format packed uint32_t version (0xMMmmHHHH) as human-readable 'M.m+hhhh'."""
    major = (ver >> 24) & 0xFF
    minor = (ver >> 16) & 0xFF
    fp16 = ver & 0xFFFF
    return f"{major}.{minor}+{fp16:04x}"


def _hash_files_u16(root: Path, files: list[Path]) -> tuple[int, str]:
    h = hashlib.sha256()
    seen: set[Path] = set()
    for path in files:
        rp = path.resolve()
        if rp in seen:
            continue
        seen.add(rp)
        if not path.is_file():
            raise FileNotFoundError(f"Version fingerprint input missing: {path}")
        rel = rp.relative_to(root.resolve()).as_posix().encode("utf-8")
        raw = path.read_bytes().replace(b"\r\n", b"\n")
        h.update(rel)
        h.update(b"\x00")
        h.update(raw)
        h.update(b"\x00")
    digest = h.digest()
    fp16 = int.from_bytes(digest[:2], "big")
    if fp16 == 0:
        fp16 = 1  # Reserve 0 as uninitialized / invalid
    return fp16, h.hexdigest()


def _base_fingerprint_files(root: Path) -> list[Path]:
    files: list[Path] = [
        root / "loader" / "s5_devkit_abi.h",
        root / "loader" / "s5_devkit_loader.c",
        root / "sdk" / "include" / "s5_memmap.h",
    ]
    linux_dir = root / "linux"
    if linux_dir.is_dir():
        for name in ("S99-s5netd", "arm_nolibc.h", "s5_sae.c", "s5netd.c", "s5netd_bt.h", "s5netd_wifi.h"):
            p = linux_dir / name
            if p.is_file():
                files.append(p)
    return files


def _core_fingerprint_files(root: Path) -> list[Path]:
    files: list[Path] = [
        root / "registry" / "s5_v29.json",
        root / "loader" / "s5_devkit_abi.h",
    ]
    files.extend(sorted((root / "core").glob("*.c"), key=lambda p: p.as_posix()))
    files.extend(sorted((root / "sdk" / "include").glob("*.h"), key=lambda p: p.as_posix()))
    files.extend(sorted((root / "sdk" / "include" / "common").glob("*.h"), key=lambda p: p.as_posix()))
    files.extend(sorted((root / "sdk" / "src").glob("*.c"), key=lambda p: p.as_posix()))
    return files


def _check_u8(val: int, label: str) -> int:
    if not (0 <= val <= 0xFF):
        raise ValueError(f"{label} must be in 0..255, got {val}")
    return val


def compute_versions(devkit_root: Path | None = None, reg: dict[str, Any] | None = None) -> dict[str, Any]:
    root = (devkit_root or DEVKIT_ROOT).resolve()
    if reg is None:
        reg = json.loads((root / "registry" / "s5_v29.json").read_text(encoding="utf-8"))
    vcfg = reg.get("versioning", {})
    ver_magic = int(str(vcfg.get("ver_magic", f"0x{S5_VER_HANDSHAKE_MAGIC:08X}")), 0)
    base_maj = _check_u8(int(vcfg.get("base_abi_major", S5_DK_ABI_MAJOR)), "base_abi_major")
    base_min = _check_u8(int(vcfg.get("base_abi_minor", 2)), "base_abi_minor")
    core_maj = _check_u8(int(vcfg.get("core_abi_major", S5_DK_ABI_MAJOR)), "core_abi_major")
    core_min = _check_u8(int(vcfg.get("core_abi_minor", 2)), "core_abi_minor")
    plg_maj = _check_u8(int(vcfg.get("plugin_abi_major", S5_PLG_ABI_MAJOR)), "plugin_abi_major")
    plg_min = _check_u8(int(vcfg.get("plugin_abi_minor", 1)), "plugin_abi_minor")

    base_fp16, base_sha = _hash_files_u16(root, _base_fingerprint_files(root))
    core_fp16, core_sha = _hash_files_u16(root, _core_fingerprint_files(root))

    base_ver = (base_maj << 24) | (base_min << 16) | base_fp16
    core_ver = (core_maj << 24) | (core_min << 16) | core_fp16

    return {
        "ver_magic": ver_magic,
        "base_abi_major": base_maj,
        "base_abi_minor": base_min,
        "core_abi_major": core_maj,
        "core_abi_minor": core_min,
        "plugin_abi_major": plg_maj,
        "plugin_abi_minor": plg_min,
        "base_version": base_ver,
        "base_version_str": format_version(base_ver),
        "base_sha256": base_sha,
        "core_version": core_ver,
        "core_version_str": format_version(core_ver),
        "core_sha256": core_sha,
    }


def extract_loader_base_version(loader_blob: bytes) -> int | None:
    """Extract embedded S5_BASE_VERSION from Stage-1 loader binary (LDR_VER_STAMP[4])."""
    needle = struct.pack("<II", S5_LDR_STAMP_MAGIC, S5_VER_HANDSHAKE_MAGIC)
    pos = loader_blob.find(needle)
    if pos < 0 or pos + 16 > len(loader_blob):
        return None
    _stamp, _vmag, base_ver, _abi = struct.unpack_from("<4I", loader_blob, pos)
    return base_ver if base_ver != 0 else None


def extract_firmware_base_version(fw_path: Path, devkit_root: Path | None = None) -> int | None:
    """Unpack [3]program from a packed DevKit UPD firmware and read Stage-1's S5_BASE_VERSION."""
    root = (devkit_root or DEVKIT_ROOT).resolve()
    pack_script = root / "tools" / "pack_from_safe_updater.mjs"
    if not fw_path.is_file() or not pack_script.is_file():
        return None
    with tempfile.TemporaryDirectory(prefix="s5-fw-ver-") as td:
        proc = subprocess.run(
            ["node", str(pack_script), "--unpack", "--in", str(fw_path), "--out-dir", td, "--indices", "3"],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if proc.returncode != 0:
            return None
        prog_path = Path(td) / "03_program.bin"
        if not prog_path.is_file():
            return None
        prog = prog_path.read_bytes()
        ldr_off = LOADER_VA - PROG_BASE_LOW
        if ldr_off + LOADER_CAVE_SIZE > len(prog):
            return None
        return extract_loader_base_version(prog[ldr_off : ldr_off + LOADER_CAVE_SIZE])


def render_version_header(info: dict[str, Any]) -> str:
    return "\n".join([
        "/* AUTO-GENERATED by tools/sdkgen.py via tools/s5_version.py — DO NOT HAND-EDIT! */",
        "#ifndef S5_VERSION_H",
        "#define S5_VERSION_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define S5_VER_HANDSHAKE_MAGIC   0x{info['ver_magic']:08X}u /* \"S5VR\" */",
        f"#define S5_LDR_STAMP_MAGIC       0x{S5_LDR_STAMP_MAGIC:08X}u /* \"5STM\" */",
        f"#define S5_BASE_ABI_MAJOR        {info['base_abi_major']}u",
        f"#define S5_BASE_ABI_MINOR        {info['base_abi_minor']}u",
        f"#define S5_BASE_VERSION          0x{info['base_version']:08X}u",
        f"#define S5_BASE_VERSION_STR      \"{info['base_version_str']}\"",
        "",
        f"#define S5_CORE_ABI_MAJOR        {info['core_abi_major']}u",
        f"#define S5_CORE_ABI_MINOR        {info['core_abi_minor']}u",
        f"#define S5_CORE_VERSION          0x{info['core_version']:08X}u",
        f"#define S5_CORE_VERSION_STR      \"{info['core_version_str']}\"",
        "",
        f"#define S5_PLG_ABI_MAJOR_GEN     {info['plugin_abi_major']}u",
        f"#define S5_PLG_ABI_MINOR_GEN     {info['plugin_abi_minor']}u",
        "",
        "/* Format packed uint32_t version (0xMMmmHHHH) into 'M.m+hhhh' (zero-libc, <= 13 B incl. NUL). */",
        "static inline void s5_format_version(char *buf, uint32_t cap, uint32_t ver) {",
        "    if (!buf || cap == 0u) return;",
        "    uint32_t pos = 0u;",
        "    uint32_t maj = (ver >> 24) & 0xFFu;",
        "    uint32_t min = (ver >> 16) & 0xFFu;",
        "    uint32_t fp  = ver & 0xFFFFu;",
        "    char tmp[4];",
        "    uint32_t n = 0u;",
        "    do { tmp[n++] = (char)('0' + (maj % 10u)); maj /= 10u; } while (maj > 0u && n < 4u);",
        "    while (n > 0u && pos + 1u < cap) buf[pos++] = tmp[--n];",
        "    if (pos + 1u < cap) buf[pos++] = '.';",
        "    n = 0u;",
        "    do { tmp[n++] = (char)('0' + (min % 10u)); min /= 10u; } while (min > 0u && n < 4u);",
        "    while (n > 0u && pos + 1u < cap) buf[pos++] = tmp[--n];",
        "    if (pos + 1u < cap) buf[pos++] = '+';",
        "    static const char HEX[] = \"0123456789abcdef\";",
        "    for (int sh = 12; sh >= 0 && pos + 1u < cap; sh -= 4)",
        "        buf[pos++] = HEX[(fp >> sh) & 0xFu];",
        "    buf[pos] = '\\0';",
        "}",
        "",
        "#endif /* S5_VERSION_H */",
        "",
    ])


def pack_devkit_header(
    abi_major: int,
    load_va: int,
    entry_va: int,
    payload_size: int,
    bss_size: int,
    crc32_val: int,
    base_version: int,
    core_version: int,
    *,
    flags: int = 0,
    ver_magic: int = S5_VER_HANDSHAKE_MAGIC,
    reserved: int = 0,
) -> bytes:
    return struct.pack(
        S5_DK_HDR_FMT,
        S5_DK_HDR_MAGIC,
        abi_major,
        load_va,
        entry_va,
        payload_size,
        bss_size,
        crc32_val,
        flags,
        ver_magic,
        base_version,
        core_version,
        reserved,
    )


def unpack_devkit_header(raw: bytes) -> dict[str, int]:
    if len(raw) < S5_DK_HDR_SIZE:
        raise ValueError(f"S5_DK.BIN header truncated: {len(raw)} < {S5_DK_HDR_SIZE}")
    vals = struct.unpack_from(S5_DK_HDR_FMT, raw, 0)
    return {
        "magic": vals[0],
        "abi_major": vals[1],
        "load_addr": vals[2],
        "entry_addr": vals[3],
        "payload_size": vals[4],
        "bss_size": vals[5],
        "crc32": vals[6],
        "flags": vals[7],
        "ver_magic": vals[8],
        "base_version": vals[9],
        "core_version": vals[10],
        "reserved": vals[11],
    }


def pack_plugin_header(
    abi_major: int,
    entry_off: int,
    payload_size: int,
    bss_size: int,
    reloc_count: int,
    crc32_val: int,
    req_base_version: int,
    req_core_version: int,
    *,
    flags: int = 0,
    ver_magic: int = S5_VER_HANDSHAKE_MAGIC,
    reserved: int = 0,
) -> bytes:
    return struct.pack(
        S5_PLG_HDR_FMT,
        S5_PLG_HDR_MAGIC,
        abi_major,
        entry_off,
        payload_size,
        bss_size,
        reloc_count,
        crc32_val,
        flags,
        ver_magic,
        req_base_version,
        req_core_version,
        reserved,
    )


def unpack_plugin_header(raw: bytes) -> dict[str, int]:
    if len(raw) < S5_PLG_HDR_SIZE:
        raise ValueError(f"S5P3 header truncated: {len(raw)} < {S5_PLG_HDR_SIZE}")
    vals = struct.unpack_from(S5_PLG_HDR_FMT, raw, 0)
    return {
        "magic": vals[0],
        "abi_major": vals[1],
        "entry_off": vals[2],
        "payload_size": vals[3],
        "bss_size": vals[4],
        "reloc_count": vals[5],
        "crc32": vals[6],
        "flags": vals[7],
        "ver_magic": vals[8],
        "req_base_version": vals[9],
        "req_core_version": vals[10],
        "reserved": vals[11],
    }


if __name__ == "__main__":
    print(json.dumps(compute_versions(), indent=2))
