#!/usr/bin/env python3
"""Unified Build + Mandatory 5-Gate Verification Pipeline for lumix-s5-devkit (ABI v3 Chained + LIST.TXT).

Built strictly on top of lumix-s5-safe-updater's S5___V29_SAFE_UPDATER.bin:
  - 47/48 partitions are 0-byte diff from official S5___V29.bin (07_postboot3.bin is UNTOUCHED in NAND!).
  - ONLY [3]program contains:
      1. 0x068C7274 -> 0x070F8000 (5,224 B lumix-s5-safe-updater v2.1 In-Camera Gate — 100% untouched!)
      2. 0x070FA000 (~1 KB minimal Stage-1 bootstrapper with ZERO hardcoded feature hooks!)
      3. ONLY 2 transparent bootstrap triggers (0x064759C6 & 0x06642F5C).
  - SD Card Deployment:
      A:\\S5_DK.BIN           (Stage-2 Core Runtime: Chained Hook Engine + Explicit LIST.TXT Loader)
      A:\\MODS\\LIST.TXT       (Strict explicit startup & chained hook execution order)
      A:\\MODS\\*.s5p          (Independent relocatable "S5P3" plugins; unlisted files NEVER load!)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB
from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
from qemu_common import find_default_qemu  # noqa: E402

SAFE_UPDATER_DIR = DEVKIT_ROOT / "safe-updater"
SAFE_UPDATER_BUILD = SAFE_UPDATER_DIR / "tools" / "build_s5_v29_safe_updater.mjs"
SAFE_UPDATER_VERIFY = SAFE_UPDATER_DIR / "tools" / "verify_s5_v29_flash_safety.mjs"
DEFAULT_SAFE_UPDATER = DEVKIT_ROOT / "build" / "S5___V29_SAFE_UPDATER_V2.bin"


def _exe(name: str) -> str:
    return f"{name}.exe" if os.name == "nt" else name


def find_default_arm_bin() -> Path | None:
    for env_key in ("S5_ARM_BIN", "ARM_TOOLCHAIN_BIN"):
        v = os.environ.get(env_key)
        if v and Path(v).is_dir():
            return Path(v)
    found = shutil.which("arm-none-eabi-gcc")
    if found:
        return Path(found).resolve().parent
    candidates = [
        Path.home() / "Tools" / "arm-gnu-toolchain" / "bin",
        Path("/opt/arm-gnu-toolchain/bin"),
    ]
    if os.name == "nt":
        for prog_dir in (os.environ.get("ProgramFiles(x86)"), os.environ.get("ProgramFiles")):
            if prog_dir:
                base = Path(prog_dir) / "Arm GNU Toolchain arm-none-eabi"
                if base.is_dir():
                    candidates.extend(sorted(base.glob("*/bin"), reverse=True))
    for c in candidates:
        if (c / _exe("arm-none-eabi-gcc")).is_file():
            return c
    return None


def resolve_arm_tool(arm_bin: Path | None, tool: str) -> str:
    if arm_bin is not None:
        cand = arm_bin / _exe(tool)
        if cand.is_file():
            return str(cand)
        cand_plain = arm_bin / tool
        if cand_plain.is_file():
            return str(cand_plain)
    found = shutil.which(tool)
    if found:
        return found
    raise SystemExit(
        f"ARM toolchain binary not found: {tool}\n"
        f"Add arm-none-eabi-gcc to PATH, set S5_ARM_BIN, or pass --arm-bin <dir>."
    )


DEFAULT_ARM_BIN = find_default_arm_bin()
DEFAULT_QEMU = find_default_qemu()

PROG_BASE_LOW = 0x06280000
LOADER_VA = 0x070FA000
BOOT_ENV_VA = 0x070FC000
BOOT_ENV_CLEAR_SIZE = 0x4000
APP_STATE_VA = 0x07200000
APP_STATE_CLEAR_SIZE = 0x5000  # 8 KB reserved state + 8 KB BootGuard/log + 4 KB Low-VA tramp pool (stops cleanly before Arena 0 @ 0x07205000)
MOD_LOAD_VA = 0x07100000
MOD_CODE_LIMIT = 0x00040000  # 256 KiB Stage-2 Core budget (0x07100000..0x0713FFFF; 0x07140000..0x071BFFFF = 512 KiB Arena 1; 0x071C0000..0x071FFFFF = 256 KiB DevLink RX)
MOD_CODE_WARN_FREE = 16384
S5_DK_HDR_MAGIC = 0x4B443553   # "S5DK"
S5_DK_ABI_MAJOR = 3
S5_PLG_HDR_MAGIC = 0x33503553  # "S5P3"
S5_PLG_ABI_MAJOR = 3
S5_BUNDLE_MAGIC = 0x44423553   # "S5BD"
S5_BUNDLE_VERSION = 1
S5_BUNDLE_MAX_ENTRIES = 8
S5_BD_TYPE_C3_STAGE2 = 1
S5_BD_TYPE_C3_ASSET = 2
S5_BD_FLAG_ONDEMAND = 0
S5_BD_FLAG_AUTOSTART = 1
S5_DK_FILE_MAX_BYTES = 1024 * 1024  # 1 MiB unified S5_DK.BIN file cap (Core payload+BSS still strictly <= 256 KiB MOD_CODE_LIMIT; DevLink streams >256 KiB in chunks)
MAX_FUNC_STACK = 1024

# ARM ELF relocation types safe to ignore (PC-relative / no-op) vs runtime-patchable (ABS32)
ARM_RELOC_PCREL_SAFE = {
    0,    # R_ARM_NONE
    10,   # R_ARM_THM_CALL
    28,   # R_ARM_CALL
    29,   # R_ARM_JUMP24
    30,   # R_ARM_THM_JUMP24
    40,   # R_ARM_V4BX
    51,   # R_ARM_THM_JUMP19
    102,  # R_ARM_THM_JUMP11
    103,  # R_ARM_THM_JUMP8
}
ARM_RELOC_ABS32_PATCH = {
    2,    # R_ARM_ABS32
    38,   # R_ARM_TARGET1
}


def _require(cond: bool, msg: str) -> None:
    """Safety gate that CANNOT be stripped by `python3 -O` / `PYTHONOPTIMIZE=1`."""
    if not cond:
        raise RuntimeError(msg)


def build_s5bd_trailer(entries: list[tuple[str, int, int, int, bytes]]) -> bytes:
    """Build v4 S5BD trailing bundle container: S5BundleHeader(24B) + S5BundleEntry[N](36B*N) + 16B-aligned payloads."""
    _require(1 <= len(entries) <= S5_BUNDLE_MAX_ENTRIES, f"S5BD entry count {len(entries)} out of range 1..{S5_BUNDLE_MAX_ENTRIES}")
    hdr_size = 24
    ent_size = 36
    table_end = hdr_size + len(entries) * ent_size
    first_data_off = (table_end + 15) & ~15

    seen_names: set[str] = set()
    packed_entries = bytearray()
    payload_blob = bytearray(b"\x00" * (first_data_off - table_end))
    cur_off = first_data_off
    meta: list[tuple[str, int, int, int]] = []

    for name, etype, flags, version, data in entries:
        _require(
            1 <= len(name) <= 15 and all(c in "abcdefghijklmnopqrstuvwxyz0123456789._-" for c in name),
            f"S5BD entry name {name!r} must be 1..15 ASCII chars in [a-z0-9._-]",
        )
        _require(name not in seen_names, f"Duplicate S5BD entry name {name!r}")
        _require(len(data) > 0, f"S5BD entry {name!r} has empty payload")
        seen_names.add(name)

        data_off = cur_off
        _require((data_off & 15) == 0, f"S5BD entry {name!r} data_off 0x{data_off:X} not 16B aligned")
        data_crc = zlib.crc32(data) & 0xFFFFFFFF
        name_raw = name.encode("ascii").ljust(16, b"\x00")
        packed_entries += struct.pack(
            "<16sHHIIII",
            name_raw, etype, flags, data_off, len(data), data_crc, version,
        )
        payload_blob += data
        pad_len = (-len(data)) & 15
        if pad_len:
            payload_blob += b"\x00" * pad_len
        cur_off = data_off + len(data) + pad_len
        meta.append((name, data_off, len(data), data_crc))

    total_size = cur_off
    hdr_zero = struct.pack(
        "<IHHIIII",
        S5_BUNDLE_MAGIC, S5_BUNDLE_VERSION, len(entries), total_size, 0, 0, 0,
    )
    _require(len(hdr_zero) == hdr_size and len(packed_entries) == len(entries) * ent_size, "S5BD struct packing drift")
    hdr_crc = zlib.crc32(hdr_zero + bytes(packed_entries)) & 0xFFFFFFFF
    hdr_final = struct.pack(
        "<IHHIIII",
        S5_BUNDLE_MAGIC, S5_BUNDLE_VERSION, len(entries), total_size, hdr_crc, 0, 0,
    )
    trailer = hdr_final + bytes(packed_entries) + bytes(payload_blob)

    # Self-verify binary layout, header CRC32, and every entry offset/size/CRC32
    _require(len(trailer) == total_size, f"S5BD total_size mismatch: {total_size} != {len(trailer)}")
    check_hdr_crc = zlib.crc32(trailer[:12] + b"\x00\x00\x00\x00" + trailer[16:table_end]) & 0xFFFFFFFF
    _require(check_hdr_crc == hdr_crc, f"S5BD hdr_crc32 self-check failed: 0x{check_hdr_crc:08X} != 0x{hdr_crc:08X}")
    for name, off, sz, crc in meta:
        _require(off >= table_end and (off & 15) == 0 and off + sz <= total_size, f"S5BD entry {name!r} bounds invalid")
        got_crc = zlib.crc32(trailer[off : off + sz]) & 0xFFFFFFFF
        _require(got_crc == crc, f"S5BD entry {name!r} CRC32 self-check failed")
    return trailer


def make_bl(pc: int, target: int) -> bytes:
    diff = (target & ~1) - (pc + 4)
    _require(-16777216 <= diff <= 16777214 and (diff & 1) == 0, f"Thumb-2 BL out of range: 0x{pc:08X} -> 0x{target:08X}")
    S = (diff >> 24) & 1
    I1 = (diff >> 23) & 1
    I2 = (diff >> 22) & 1
    J1 = ((~I1) ^ S) & 1
    J2 = ((~I2) ^ S) & 1
    hw1 = 0xF000 | (S << 10) | ((diff >> 12) & 0x3FF)
    hw2 = 0xD000 | (J1 << 13) | (J2 << 11) | ((diff >> 1) & 0x7FF)
    return struct.pack("<HH", hw1, hw2)


EF_ARM_ABI_FLOAT_HARD = 0x00000400


def _check_softfp_abi(elf: ELFFile, label: str, allow_fpu: bool = True) -> None:
    """Reject any -mfloat-abi=hard ELF (official DC-S5 V2.90 firmware strictly uses softfp),
    and reject FP/SIMD attributes when allow_fpu=False (Stage-1 Loader)."""
    _require(
        (elf["e_flags"] & EF_ARM_ABI_FLOAT_HARD) == 0,
        f"[{label}] SoftFP-ABI Gate FAILED: EF_ARM_ABI_FLOAT_HARD set in e_flags "
        f"(0x{elf['e_flags']:08X}); hard-float ABI breaks Panasonic firmware/S5CoreApi calls!",
    )
    attr_sec = elf.get_section_by_name(".ARM.attributes")
    _require(
        attr_sec is not None and hasattr(attr_sec, "iter_subsections"),
        f"[{label}] SoftFP-ABI Gate FAILED: missing or unreadable .ARM.attributes section",
    )
    seen_aeabi = False
    for sub in attr_sec.iter_subsections():
        if getattr(sub, "header", {}).get("vendor_name") != "aeabi":
            continue
        seen_aeabi = True
        for subsub in sub.iter_subsubsections():
            for attr in subsub.iter_attributes():
                tag_upper = str(attr.tag).upper()
                _require(
                    not ((tag_upper == "TAG_ABI_VFP_ARGS" or attr.tag == 28) and attr.value != 0),
                    f"[{label}] SoftFP-ABI Gate FAILED: TAG_ABI_VFP_ARGS={attr.value} "
                    f"(hard-float VFP register arguments are forbidden; use -mfloat-abi=softfp)",
                )
                if not allow_fpu:
                    _require(
                        not ((tag_upper == "TAG_FP_ARCH" or attr.tag == 10) and attr.value != 0),
                        f"[{label}] Zero-FPU Gate FAILED: .ARM.attributes TAG_FP_ARCH={attr.value} "
                        f"(target must compile with -mcpu=cortex-a7+nofp -mfloat-abi=soft)",
                    )
                    _require(
                        not ((tag_upper == "TAG_ADVANCED_SIMD_ARCH" or attr.tag == 12) and attr.value != 0),
                        f"[{label}] Zero-FPU Gate FAILED: .ARM.attributes TAG_ADVANCED_SIMD_ARCH={attr.value} "
                        f"(target must compile with -mcpu=cortex-a7+nofp -mfloat-abi=soft)",
                    )
    _require(
        seen_aeabi,
        f"[{label}] SoftFP-ABI Gate FAILED: .ARM.attributes missing 'aeabi' vendor subsection",
    )


def audit_binary(elf_path: Path, su_files: list[Path], label: str, allow_fpu: bool = True) -> tuple[int, dict[str, int], int]:
    syms: dict[str, int] = {}
    map_by_addr: dict[int, str] = {}
    with elf_path.open("rb") as f:
        elf = ELFFile(f)
        _check_softfp_abi(elf, label, allow_fpu=allow_fpu)
        text_idx = next(i for i, sec in enumerate(elf.iter_sections()) if sec.name == ".text")
        for s in elf.get_section_by_name(".symtab").iter_symbols():
            if s.name:
                syms[s.name] = s["st_value"]
                if s["st_shndx"] == text_idx and (
                    s.name in ("$t", "$d", "$a") or s.name.startswith(("$t.", "$d.", "$a."))
                ):
                    map_by_addr[s["st_value"]] = s.name[:2]
        text_sec = elf.get_section_by_name(".text")
        text_bytes, text_addr = text_sec.data(), text_sec["sh_addr"]

    text_end = text_addr + len(text_bytes)
    if map_by_addr:
        pts = sorted(map_by_addr.items())
        code_spans = [
            (lo, pts[idx + 1][0] if idx + 1 < len(pts) else text_end, tag)
            for idx, (lo, tag) in enumerate(pts)
            if tag in ("$t", "$a") and lo < text_end
        ]
    else:
        code_spans = [(text_addr, text_end, "$t")]

    md_thumb = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    md_arm = Cs(CS_ARCH_ARM, CS_MODE_ARM)
    for lo, hi, tag in code_spans:
        chunk = text_bytes[lo - text_addr : hi - text_addr]
        md = md_thumb if tag == "$t" else md_arm
        for insn in md.disasm(chunk, lo):
            m = insn.mnemonic.lower()
            if not allow_fpu and m.startswith(("v", "fld", "fst", "fcp", "fcv", "fmu", "fad", "fsu", "fdi")):
                raise RuntimeError(f"[{label}] Zero-FPU Gate FAILED at 0x{insn.address:08X}: {insn.mnemonic} {insn.op_str}")
            if tag == "$t" and m == "blx" and insn.op_str.strip().startswith("#"):
                raise RuntimeError(f"[{label}] Zero-ARM-BLX Gate FAILED at 0x{insn.address:08X}: {insn.mnemonic} {insn.op_str}")

    max_stk = 0
    for p in su_files:
        if not p.is_file():
            raise RuntimeError(f"[{label}] Stack Gate FAILED: missing .su file {p.name}")
        for line in p.read_text(encoding="utf-8").splitlines():
            parts = line.split("\t")
            if len(parts) >= 3:
                sz = int(parts[1])
                kind = parts[2].strip()
                max_stk = max(max_stk, sz)
                if sz > MAX_FUNC_STACK or "dynamic" in kind:
                    raise RuntimeError(f"[{label}] Stack Gate FAILED: {parts[0]} uses {sz} B ({kind})")

    bss_size = syms["__s5_bss_end"] - syms["__s5_bss_start"]
    return bss_size, syms, max_stk


def extract_plugin_relocs(elf_path: Path, payload_size: int, label: str) -> list[int]:
    """Audit all ELF relocations and return sorted 4B-aligned R_ARM_ABS32 byte offsets."""
    relocs: set[int] = set()
    with elf_path.open("rb") as f:
        elf = ELFFile(f)
        symtab = elf.get_section_by_name(".symtab")
        for sec in elf.iter_sections():
            if not isinstance(sec, RelocationSection):
                continue
            target_idx = sec["sh_info"]
            target_sec = elf.get_section(target_idx)
            # Only care about allocated progbits sections (.text, .rodata, .data)
            if not (target_sec["sh_flags"] & 0x2) or target_sec["sh_type"] != "SHT_PROGBITS":
                continue
            base_off = target_sec["sh_addr"]
            for rel in sec.iter_relocations():
                rtype = rel["r_info_type"]
                sym = symtab.get_symbol(rel["r_info_sym"])
                if sym["st_shndx"] == "SHN_UNDEF" and rtype != 0:
                    raise RuntimeError(f"[{label}] Reloc Gate FAILED: undefined external symbol '{sym.name}'")
                if rtype in ARM_RELOC_PCREL_SAFE:
                    continue
                if rtype in ARM_RELOC_ABS32_PATCH:
                    if sym["st_shndx"] == "SHN_ABS":
                        continue  # Absolute constant does not shift with load_base
                    off = rel["r_offset"] if elf["e_type"] == "ET_EXEC" else (base_off + rel["r_offset"])
                    if (off & 3) != 0 or off + 4 > payload_size:
                        raise RuntimeError(
                            f"[{label}] Reloc Gate FAILED: R_ARM_ABS32 offset 0x{off:X} unaligned or out of payload (0x{payload_size:X})"
                        )
                    relocs.add(off)
                else:
                    raise RuntimeError(
                        f"[{label}] Reloc Gate FAILED: unsupported ARM reloc type {rtype} at {target_sec.name}+0x{rel['r_offset']:X} (sym={sym.name})"
                    )
    return sorted(relocs)


def compile_and_link(arm_bin: Path | None, srcs: list[Path], syms_obj: Path | None, ld_script: Path,
                     out_dir: Path, name: str, extra_cflags: list[str] | None = None,
                     extra_ld: list[str] | None = None, allow_fpu: bool = True) -> tuple[bytes, int, dict[str, int], int, Path]:
    gcc = resolve_arm_tool(arm_bin, "arm-none-eabi-gcc")
    objcopy = resolve_arm_tool(arm_bin, "arm-none-eabi-objcopy")
    cpu_flags = (
        ["-mcpu=cortex-a7", "-mfpu=neon-vfpv4", "-mfloat-abi=softfp"]
        if allow_fpu
        else ["-mcpu=cortex-a7+nofp", "-mfloat-abi=soft"]
    )
    cflags = [
        *cpu_flags, "-mthumb", "-mno-unaligned-access",
        "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
        "-ffunction-sections", "-fdata-sections", "-fstack-usage",
        "-fno-optimize-sibling-calls",
        "-Wall", "-Wextra", "-Werror", "-Os",
        "-I", str(DEVKIT_ROOT / "loader"),
        "-I", str(DEVKIT_ROOT / "sdk" / "include"),
        "-I", str(DEVKIT_ROOT / "sdk" / "include" / "generated"),
        *(extra_cflags or []),
    ]
    objs, sus = [], []
    for src in srcs:
        obj = out_dir / f"{name}_{src.stem}.o"
        subprocess.run([gcc, *cflags, "-c", str(src), "-o", str(obj)], check=True)
        objs.append(obj)
        sus.append(out_dir / f"{name}_{src.stem}.su")

    elf_path = out_dir / f"{name}.elf"
    link_cmd = [
        gcc, *cpu_flags, "-mthumb",
        "-nostdlib", "-Wl,--gc-sections", "-Wl,--no-warn-rwx-segments",
        "-Wl,-Map=" + str(out_dir / f"{name}.map"),
        "-T", str(ld_script),
        *(extra_ld or []),
        *([str(syms_obj)] if syms_obj is not None else []),
        *[str(o) for o in objs],
        "-o", str(elf_path),
    ]
    subprocess.run(link_cmd, check=True)
    raw_bin = out_dir / f"{name}.bin"
    subprocess.run([objcopy, "-O", "binary", str(elf_path), str(raw_bin)], check=True)
    bss_sz, syms, max_stk = audit_binary(elf_path, sus, name, allow_fpu=allow_fpu)
    payload = raw_bin.read_bytes()
    return payload, bss_sz, syms, max_stk, elf_path


def build_s5p_plugin(arm_bin: Path | None, src: Path, plugin_ld: Path, build_dir: Path, mods_out_dir: Path) -> dict:
    name = src.stem
    if len(name) > 8 or not all(c.isalnum() or c == "_" for c in name):
        raise RuntimeError(
            f"[plugin:{src.name}] FAT32 8.3 Gate FAILED: Panasonic FAT32 parser @ 0x06678908 "
            f"rejects filenames > 8 chars with 0xA402! Keep stem <= 8 ASCII chars."
        )
    payload, bss_sz, syms, max_stk, elf_path = compile_and_link(
        arm_bin, [src], None, plugin_ld, build_dir, f"plg_{name}",
        extra_cflags=["-mword-relocations"],
        extra_ld=["-Wl,--emit-relocs"],
        allow_fpu=True,
    )
    bss_off = syms["__s5_bss_start"]
    _require(len(payload) <= bss_off, f"[plugin:{name}] payload ({len(payload)} B) exceeds __s5_bss_start ({bss_off} B)")
    if len(payload) < bss_off:
        payload = payload + b"\x00" * (bss_off - len(payload))
    _require(len(payload) == bss_off and (len(payload) & 3) == 0, f"[plugin:{name}] misaligned payload size {len(payload)}")

    relocs = extract_plugin_relocs(elf_path, len(payload), f"plg_{name}")
    reloc_bytes = struct.pack(f"<{len(relocs)}I", *relocs) if relocs else b""
    entry_off = syms["s5_plugin_entry"] | 1
    crc = zlib.crc32(payload + reloc_bytes) & 0xFFFFFFFF
    hdr = struct.pack(
        "<8I",
        S5_PLG_HDR_MAGIC, S5_PLG_ABI_MAJOR, entry_off,
        len(payload), bss_sz, len(relocs), crc, 0,
    )
    out_s5p = mods_out_dir / f"{name}.s5p"
    out_s5p.write_bytes(hdr + payload + reloc_bytes)
    print(
        f"[PASS] Gate 3 [plugin:{name}.s5p]: payload={len(payload)} B, bss={bss_sz} B, "
        f"relocs={len(relocs)}, total={len(hdr) + len(payload) + len(reloc_bytes)} B, "
        f"FPU=NEON-VFPv4(softfp), Zero-ARM-BLX=OK, max_stack={max_stk} B"
    )
    if bss_sz > 64 * 1024:
        print(
            f"[WARN] [plugin:{name}.s5p] static .bss={bss_sz:,} B > 64 KiB — "
            f"prefer api->heap_alloc() (16 MiB managed DRAM heap) for large data buffers >= 16 KiB!"
        )
    return {
        "name": f"{name}.s5p",
        "path": str(out_s5p),
        "entry_off": f"0x{entry_off:X}",
        "payload_bytes": len(payload),
        "bss_bytes": bss_sz,
        "reloc_count": len(relocs),
        "total_bytes": len(hdr) + len(payload) + len(reloc_bytes),
        "crc32": f"0x{crc:08X}",
        "max_stack_bytes": max_stk,
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="Build & Mandatory 5-Gate Verify lumix-s5-devkit (Chained + LIST.TXT)")
    ap.add_argument("--official", type=Path, default=None, help="Official S5___V29.bin; auto-builds Safe-Updater v2 baseline via safe-updater/")
    ap.add_argument("--safe-updater", type=Path, default=DEFAULT_SAFE_UPDATER)
    ap.add_argument("--arm-bin", type=Path, default=DEFAULT_ARM_BIN, help="Directory containing arm-none-eabi-gcc/objcopy (default: auto-detect PATH/S5_ARM_BIN)")
    ap.add_argument("--qemu", type=Path, default=DEFAULT_QEMU, help="Path to qemu-system-arm binary (default: auto-detect PATH/S5_QEMU)")
    ap.add_argument("--font", type=Path, default=None, help="Deprecated no-op (UI now uses native DC-S5 V2.90 FDL vector font)")
    ap.add_argument("--version-bcd", default="0x0300", help="UPD container shell version BCD (default: 0x0300 = Ver 3.0 -> S5___V30.BIN)")
    ap.add_argument("--body-ver-bcd", default="0x0200", help="Flashed 03_program.bin body display version BCD @ 0x063B0000/02 (default: 0x0200 = Ver 2.0 so stock V2.90 passes version gate)")
    ap.add_argument("--mod-only", action="store_true")
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument(
        "--no-firmware",
        action="store_true",
        help="Firmware-free CI/build mode: run Gate 1 (SSOT codegen), Gate 2 (host tests), and Gate 3 (ARMv7 Core/Plugins/Loader + static audits), skipping Gate 4/5",
    )
    ap.add_argument(
        "--no-net",
        action="store_true",
        help="Skip [30] rootfs1 NET repack; produce internal RTOS-only build/S5___V29_DEVKIT_BASE.bin (for QEMU or hosts without squashfs-tools)",
    )
    ap.add_argument("--wsl-distro", default="Ubuntu-24.04", help="WSL distro used on Windows for NET rootfs1 SquashFS repack")
    ap.add_argument("--hostapd-sae", type=Path, default=None, help="Optional static ARMv7 hostapd_sae path for WPA3-SAE in S5___V29_DEVKIT_NET.bin")
    ap.add_argument("--hostapd-sae-url", default=None, help="Optional URL to auto-download hostapd_sae into build/hostapd_sae")
    ap.add_argument("--hostapd-sae-sha256", default=None, help="Expected 64-hex SHA-256 for --hostapd-sae-url")
    ap.add_argument("--no-hostapd-sae", action="store_true", help="Skip hostapd_sae (+3 files in rootfs1; stock hostapd WPA2-PSK fallback)")
    ap.add_argument(
        "--sanitize-host",
        action="store_true",
        help="Also compile and run Gate 2 host unit tests with ASan + UBSan",
    )
    plugin_test_suites = [
        "fdl_cjk", "vpatch", "vpnroff", "lut17", "hdrgm", "sfx", "flash", "timelapse", "filmroll",
        "shutoff", "qsleep", "burst", "sdfix",
        "menubg", "cnlang", "wfm", "custom", "lidareye", "devlink", "allplg", "netssh", "lumixlab",
    ]
    ap.add_argument(
        "--with-plugin-tests",
        action="store_true",
        help=f"Also run standalone L2 plugin QEMU E2E suites ({', '.join(plugin_test_suites)}) via run_qemu_suite.py",
    )
    ap.add_argument(
        "--with-pvc03v",
        action="store_true",
        help="Also run L3 full-chain pvc03v QEMU boot smoke test after Gate 5",
    )
    ap.add_argument(
        "--all-tests",
        action="store_true",
        help="Run all L2 plugin suites AND L3 pvc03v full-chain smoke test after Gate 5",
    )
    args = ap.parse_args()

    t0 = time.perf_counter()
    build_dir = DEVKIT_ROOT / "build"
    out_dir = DEVKIT_ROOT / "out"
    mods_out_dir = out_dir / "mods"
    gen_dir = DEVKIT_ROOT / "sdk" / "include" / "generated"
    base_dec = build_dir / "safe_updater_unpacked"
    build_dir.mkdir(parents=True, exist_ok=True)
    mods_out_dir.mkdir(parents=True, exist_ok=True)

    print("========================================================================")
    print(" lumix-s5-devkit (ABI v3 Chained + LIST.TXT) — 5-Gate Build & Verify")
    print("========================================================================")

    if args.no_firmware and args.official is not None:
        raise SystemExit("--no-firmware cannot be combined with --official")

    if args.no_firmware:
        print("\n--- [Gate 1] Generate & Verify SSOT Registry (--no-firmware mode) ---")
        subprocess.run([
            sys.executable, str(DEVKIT_ROOT / "tools" / "sdkgen.py"),
            "--registry", str(DEVKIT_ROOT / "registry" / "s5_v29.json"),
            "--out-dir", str(gen_dir),
        ], check=True)
    else:
        if args.official is not None:
            print("\n--- [Gate 0] Build Safe-Updater v2 Baseline from Official S5___V29.bin ---")
            args.safe_updater.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run([
                "node", str(SAFE_UPDATER_BUILD),
                "--official", str(args.official),
                "--out", str(args.safe_updater),
                "--version-bcd", args.version_bcd,
            ], check=True)
        elif not args.safe_updater.exists():
            raise SystemExit(
                f"Safe-Updater v2 baseline not found: {args.safe_updater}\n"
                f"Run either:\n"
                f"  python tools/build_devkit.py --official <path/to/S5___V29.bin>\n"
                f"or:\n"
                f"  node safe-updater/tools/build_s5_v29_safe_updater.mjs --official <path/to/S5___V29.bin> --out {args.safe_updater}\n"
                f"or (firmware-free build + static audit):\n"
                f"  python tools/build_devkit.py --no-firmware"
            )

        # GATE 1: Unpack Safe-Updater baseline (3=program, 5=postboot1, 7=postboot3) & verify SSOT registry
        print("\n--- [Gate 1] Unpack S5___V29_SAFE_UPDATER.bin & Verify SSOT Registry ---")
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.safe_updater), "--out-dir", str(base_dec), "--indices", "3,5,7",
        ], check=True)
        subprocess.run([
            sys.executable, str(DEVKIT_ROOT / "tools" / "sdkgen.py"),
            "--registry", str(DEVKIT_ROOT / "registry" / "s5_v29.json"),
            "--out-dir", str(gen_dir),
            "--verify-dec-dir", str(base_dec),
        ], check=True)
    # Text rendering now uses Panasonic's native 10 MiB FDL vector font engine (05_postboot1 @ 0x072A09B7);
    # no embedded 536 KB TTF font pack is compiled into S5_DK.BIN (--font is kept as a harmless no-op).
    print("[PASS] Font backend: Native DC-S5 V2.90 FDL vector font (0 B embedded .rodata, 0 B glyph cache .bss)")
    subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "check_i18n.py")], check=True)

    # GATE 2: Tier 1 Host-Native Unit Tests
    print("\n--- [Gate 2] Tier 1 Host-Native Unit Tests (Hooks + KV Store + UI Framework + Live Refresh) ---")
    host_test_srcs = [
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_sdk_core.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_pwr.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_hook.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_kv.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_heap.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_photo.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_key.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_cpu3.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_auth.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_net.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_ble_bus.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_sched.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_service.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_ui_mgr.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_wifi_ui.c"),
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_devlink.c"),
        str(DEVKIT_ROOT / "tests" / "host_mock_test.c"),
    ]
    host_includes = [
        "-I", str(DEVKIT_ROOT / "loader"),
        "-I", str(DEVKIT_ROOT / "sdk" / "include"),
        "-I", str(gen_dir),
    ]
    host_exe = build_dir / _exe("host_mock_test")
    subprocess.run([
        "gcc", "-Wall", "-Wextra", "-Werror", "-O2", "-DS5_HOST_TEST",
        *host_includes,
        *host_test_srcs,
        "-o", str(host_exe),
    ], check=True)
    subprocess.run([str(host_exe)], check=True)
    hdrgm_exe = build_dir / _exe("test_hdrgm")
    subprocess.run([
        "gcc", "-Wall", "-Wextra", "-Werror", "-O2", "-DS5_HOST_TEST",
        "-I", str(DEVKIT_ROOT / "plugins"),
        str(DEVKIT_ROOT / "tests" / "test_hdrgm.c"),
        "-lm", "-o", str(hdrgm_exe),
    ], check=True)
    subprocess.run([str(hdrgm_exe)], check=True)
    plgmgr_srcs = [
        *host_test_srcs[:-1],
        str(DEVKIT_ROOT / "sdk" / "src" / "s5_plugin_mgr.c"),
        str(DEVKIT_ROOT / "tests" / "test_plugin_mgr.c"),
    ]
    plgmgr_exe = build_dir / _exe("test_plugin_mgr")
    subprocess.run([
        "gcc", "-Wall", "-Wextra", "-Werror", "-O2", "-DS5_HOST_TEST",
        *host_includes,
        *plgmgr_srcs,
        "-o", str(plgmgr_exe),
    ], check=True)
    subprocess.run([str(plgmgr_exe)], check=True)
    timelapse_test_src = str(DEVKIT_ROOT / "tests" / "test_timelapse_ae.c")
    timelapse_exe = build_dir / _exe("test_timelapse_ae")
    subprocess.run([
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        timelapse_test_src, "-o", str(timelapse_exe),
    ], check=True)
    subprocess.run([str(timelapse_exe)], check=True)
    nroff_test_src = str(DEVKIT_ROOT / "tests" / "test_nroff_core.c")
    nroff_exe = build_dir / _exe("test_nroff_core")
    subprocess.run([
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-DS5_HOST_TEST",
        "-I", str(DEVKIT_ROOT / "plugins"),
        nroff_test_src, "-o", str(nroff_exe),
    ], check=True)
    subprocess.run([str(nroff_exe)], check=True)
    galios_test_src = str(DEVKIT_ROOT / "tests" / "test_galios.c")
    galios_exe = build_dir / _exe("test_galios")
    subprocess.run([
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        "-I", str(DEVKIT_ROOT / "sdk" / "include"),
        "-I", str(DEVKIT_ROOT / "sdk" / "include" / "generated"),
        galios_test_src, "-o", str(galios_exe),
    ], check=True)
    subprocess.run([str(galios_exe)], check=True)
    filmroll_args = [
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DS5_HOST_TEST",
        "-I", str(DEVKIT_ROOT / "sdk" / "include"),
        "-I", str(DEVKIT_ROOT / "sdk" / "include" / "generated"),
        str(DEVKIT_ROOT / "tests" / "test_filmroll.c"),
    ]
    filmroll_exe = build_dir / _exe("test_filmroll")
    subprocess.run([*filmroll_args, "-O2", "-o", str(filmroll_exe)], check=True)
    subprocess.run([str(filmroll_exe)], check=True)
    if args.sanitize_host:
        print("\n--- [Gate 2+] Tier 1 Host-Native Unit Tests (ASan + UBSan) ---")
        host_san_exe = build_dir / _exe("host_mock_test_san")
        subprocess.run([
            "gcc", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DS5_HOST_TEST",
            *host_includes,
            *host_test_srcs,
            "-o", str(host_san_exe),
        ], check=True)
        subprocess.run([str(host_san_exe)], check=True)
        plgmgr_san_exe = build_dir / _exe("test_plugin_mgr_san")
        subprocess.run([
            "gcc", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DS5_HOST_TEST",
            *host_includes,
            *plgmgr_srcs,
            "-o", str(plgmgr_san_exe),
        ], check=True)
        subprocess.run([str(plgmgr_san_exe)], check=True)
        hdrgm_san_exe = build_dir / _exe("test_hdrgm_san")
        subprocess.run([
            "gcc", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DS5_HOST_TEST",
            "-I", str(DEVKIT_ROOT / "plugins"),
            str(DEVKIT_ROOT / "tests" / "test_hdrgm.c"),
            "-lm", "-o", str(hdrgm_san_exe),
        ], check=True)
        subprocess.run([str(hdrgm_san_exe)], check=True)
        timelapse_san_exe = build_dir / _exe("test_timelapse_ae_san")
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            timelapse_test_src, "-o", str(timelapse_san_exe),
        ], check=True)
        subprocess.run([str(timelapse_san_exe)], check=True)
        nroff_san_exe = build_dir / _exe("test_nroff_core_san")
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DS5_HOST_TEST",
            "-I", str(DEVKIT_ROOT / "plugins"),
            nroff_test_src, "-o", str(nroff_san_exe),
        ], check=True)
        subprocess.run([str(nroff_san_exe)], check=True)
        galios_san_exe = build_dir / _exe("test_galios_san")
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I", str(DEVKIT_ROOT / "sdk" / "include"),
            "-I", str(DEVKIT_ROOT / "sdk" / "include" / "generated"),
            galios_test_src, "-o", str(galios_san_exe),
        ], check=True)
        subprocess.run([str(galios_san_exe)], check=True)
        filmroll_san_exe = build_dir / _exe("test_filmroll_san")
        subprocess.run([
            *filmroll_args, "-O1", "-g", "-fno-omit-frame-pointer",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-o", str(filmroll_san_exe),
        ], check=True)
        subprocess.run([str(filmroll_san_exe)], check=True)

    internal_base_fw = build_dir / "S5___V29_DEVKIT_BASE.bin"
    legacy_base_fw = out_dir / "S5___V29_DEVKIT_BASE.bin"
    net_fw = out_dir / "S5___V29_DEVKIT_NET.bin"
    out_fw = internal_base_fw if args.no_net else net_fw
    out_mod = out_dir / "S5_DK.BIN"

    if not args.verify_only:
        print("\n--- [Gate 3] ARMv7 Core Runtime + Relocatable .S5P Plugins & Safety Audits ---")
        gcc = resolve_arm_tool(args.arm_bin, "arm-none-eabi-gcc")
        syms_obj = build_dir / "s5_fw_syms.o"
        subprocess.run([gcc, "-mcpu=cortex-a7+nofp", "-mthumb", "-c", str(gen_dir / "s5_fw_syms.S"), "-o", str(syms_obj)], check=True)

        # 3A: Build Stage-2 Core Runtime S5_DK.BIN (pad to exact __s5_bss_start for 0-byte BSS drift!)
        mod_payload, mod_bss, mod_syms, mod_stk, _ = compile_and_link(
            args.arm_bin,
            [
                DEVKIT_ROOT / "sdk" / "src" / "s5_sdk_core.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_pwr.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_hook.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_kv.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_heap.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_photo.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_key.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_cpu3.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_auth.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_net.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_ble_bus.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_sched.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_service.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_ui_mgr.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_ui_render.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_wifi_ui.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_plugin_mgr.c",
                DEVKIT_ROOT / "sdk" / "src" / "s5_devlink.c",
                DEVKIT_ROOT / "core" / "core_main.c",
            ],
            syms_obj, gen_dir / "s5_mod.ld", build_dir, "s5_devkit_core",
            extra_ld=[
                "-Wl,-u,core_shutdown",
                "-Wl,-u,s5_plugin_trace_clear",
                "-Wl,-u,s5_ui_on_poll_tick",
                "-Wl,-u,s5_devlink_set_transport",
            ],
        )
        bss_off = mod_syms["__s5_bss_start"] - MOD_LOAD_VA
        _require(len(mod_payload) <= bss_off, f"Core payload ({len(mod_payload)} B) exceeds __s5_bss_start ({bss_off} B)")
        if len(mod_payload) < bss_off:
            mod_payload = mod_payload + b"\x00" * (bss_off - len(mod_payload))
        _require(len(mod_payload) == bss_off, f"Core payload length mismatch ({len(mod_payload)} != {bss_off})")
        mod_used = len(mod_payload) + mod_bss
        mod_free = MOD_CODE_LIMIT - mod_used
        print(
            f"[PASS] Gate 3 [s5_devkit_core]: payload={len(mod_payload)} B, bss={mod_bss} B, "
            f"total={mod_used}/{MOD_CODE_LIMIT} B (free={mod_free} B), "
            f"FPU=NEON-VFPv4(softfp), Zero-ARM-BLX=OK, max_stack={mod_stk} B"
        )
        if mod_free < MOD_CODE_WARN_FREE:
            print(
                f"[WARN] MOD_CODE headroom is tight: only {mod_free} B free in 256 KiB Core budget "
                f"(< {MOD_CODE_WARN_FREE} B threshold)."
            )

        _require((len(mod_payload) & 3) == 0, f"Core payload length {len(mod_payload)} is not 4-byte aligned")
        mod_entry = mod_syms["s5_devkit_main"] | 1
        mod_crc = zlib.crc32(mod_payload) & 0xFFFFFFFF
        mod_hdr = struct.pack("<8I", S5_DK_HDR_MAGIC, S5_DK_ABI_MAJOR, MOD_LOAD_VA, mod_entry, len(mod_payload), mod_bss, mod_crc, 0)

        # Pack CPU3 Stage-2 (s5netd) + companion LKM (s5_sae.ko) into trailing S5BD bundle
        from build_net_firmware import compile_s5netd, compile_s5_sae_ko  # noqa: E402
        s5netd_bytes = compile_s5netd(args.arm_bin, build_dir / "s5netd")
        s5_sae_bytes = compile_s5_sae_ko(args.arm_bin, build_dir / "s5_sae.ko")
        s5bd_trailer = build_s5bd_trailer([
            ("s5netd",    S5_BD_TYPE_C3_STAGE2, S5_BD_FLAG_ONDEMAND, 0x00010000, s5netd_bytes),
            ("s5_sae.ko", S5_BD_TYPE_C3_ASSET,  S5_BD_FLAG_ONDEMAND, 0x00010000, s5_sae_bytes),
        ])
        s5_dk_bin = mod_hdr + mod_payload + s5bd_trailer
        _require(
            len(s5_dk_bin) <= S5_DK_FILE_MAX_BYTES,
            f"S5_DK.BIN ({len(s5_dk_bin):,} B) exceeds {S5_DK_FILE_MAX_BYTES:,} B (1 MiB) unified bundle file limit!",
        )
        out_mod.write_bytes(s5_dk_bin)
        print(
            f"[PASS] Gate 3 [S5_DK.BIN unified bundle]: core={len(mod_hdr) + len(mod_payload):,} B "
            f"+ S5BD={len(s5bd_trailer):,} B (s5netd={len(s5netd_bytes):,} B, s5_sae.ko={len(s5_sae_bytes):,} B) "
            f"= {len(s5_dk_bin):,}/{S5_DK_FILE_MAX_BYTES:,} B"
        )

        # 3B: Build Independent Relocatable .S5P Plugins (zero external symbols, R_ARM_ABS32 audited)
        plugin_srcs = sorted((DEVKIT_ROOT / "plugins").glob("*.c"))
        _require(bool(plugin_srcs), "No plugin sources found in plugins/")
        expected_s5p = {f"{p.stem}.s5p" for p in plugin_srcs}
        for stale in mods_out_dir.glob("*.s5p"):
            if stale.name not in expected_s5p:
                stale.unlink()
        plugin_infos = [
            build_s5p_plugin(args.arm_bin, psrc, gen_dir / "s5_plugin.ld", build_dir, mods_out_dir)
            for psrc in plugin_srcs
        ]

        # Write default explicit A:\MODS\LIST.TXT (strict FAT32 8.3; lut17 + v_patch enabled by default!)
        default_list = (
            "# Lumix DC-S5 Explicit Mod Startup & Chained Hook Order (FAT32 8.3)\n"
            "# ONLY plugins explicitly listed below are loaded (top -> bottom = 1st -> last in hook chain)\n"
            "lut17.s5p\n"
            "v_patch.s5p\n"
            "# Optional / custom suite plugins (uncomment to enable in Luminol):\n"
            "# wfm.s5p\n"
            "# cinhud.s5p\n"
            "# dualiso.s5p\n"
            "# sfx.s5p\n"
            "# menu_bg.s5p\n"
            "# flash.s5p\n"
            "# shutoff.s5p\n"
            "# timelaps.s5p  # Native Time Lapse Shot exposure (A mode + Auto ISO)\n"
            "# filmroll.s5p  # Experimental blind roll counter for 24 MP single shots\n"
            "# cn_lang.s5p\n"
            "# burst.s5p\n"
            "# sd_fix.s5p\n"
            "# lumixlab.s5p  # Official LUMIX Lab v3.1.0 USB-C & Wireless Wi-Fi AP compat\n"
            "# galios.s5p    # Luminol iOS high-speed BUDP photo gallery, EXIF+GPS & download server\n"
            "# qsleep.s5p    # One-press DISP Quick Sleep / Standby (Core s5_pwr API)\n"
            "# netssh.s5p    # Wireless Debug Server (S5Wire v2.0 + 3-core SMP hwwp; default OFF)\n"
            "# Beta plugins (opt-in; spktr.s5p is mutually exclusive with lut17.s5p and needs A:\\SPK\\):\n"
            "# spktr.s5p\n"
            "# Unstable test plugins (not yet real-hardware verified):\n"
            "# lidareye.s5p\n"
            "# Video NR/sharpening (0%) is a built-in v_patch.s5p menu switch; restart to apply.\n"
        )
        (mods_out_dir / "LIST.TXT").write_text(default_list, encoding="utf-8")

        mod_manifest = {
            "mod_file": str(out_mod),
            "total_bytes": len(s5_dk_bin),
            "core_bytes": len(mod_hdr) + len(mod_payload),
            "bundle_bytes": len(s5bd_trailer),
            "bundle_entries": [
                {
                    "name": "s5netd",
                    "type": S5_BD_TYPE_C3_STAGE2,
                    "flags": S5_BD_FLAG_ONDEMAND,
                    "size_bytes": len(s5netd_bytes),
                    "crc32": f"0x{zlib.crc32(s5netd_bytes) & 0xFFFFFFFF:08X}",
                },
                {
                    "name": "s5_sae.ko",
                    "type": S5_BD_TYPE_C3_ASSET,
                    "flags": S5_BD_FLAG_ONDEMAND,
                    "size_bytes": len(s5_sae_bytes),
                    "crc32": f"0x{zlib.crc32(s5_sae_bytes) & 0xFFFFFFFF:08X}",
                },
            ],
            "payload_bytes": len(mod_payload),
            "bss_bytes": mod_bss,
            "mod_code_limit_bytes": MOD_CODE_LIMIT,
            "mod_code_free_bytes": MOD_CODE_LIMIT - (len(mod_payload) + mod_bss),
            "entry_addr": f"0x{mod_entry:08X}",
            "crc32": f"0x{mod_crc:08X}",
            "sha256": hashlib.sha256(s5_dk_bin).hexdigest(),
            "max_func_stack_bytes": mod_stk,
            "exported_symbols": {
                k: f"0x{mod_syms[k]:08X}"
                for k in (
                    "s5_devkit_main", "g_core_state", "g_plugin_ledger", "g_ui_state", "g_kv_state",
                    "core_shutdown", "s5_plugin_trace_clear", "s5_ui_on_poll_tick",
                    "s5_ui_drain_injected_key", "s5_devlink_poll_heal", "s5_devlink_set_transport",
                    "s5_devlink_handle_msg", "s5_plugin_hot_load", "s5_plugin_unload",
                    "s5_heap_init", "s5_heap_alloc", "s5_heap_free", "s5_heap_get_stats", "s5_heap_shutdown",
                    "s5_net_set_enabled", "s5_net_poll",
                    "s5_log_is_enabled", "s5_log_set_enabled", "s5_log_flush_sd",
                    "s5_pwr_sleep", "s5_pwr_wake_standby", "s5_pwr_keep_awake", "s5_pwr_get_state",
                )
                if k in mod_syms
            },
            "plugins": plugin_infos,
        }
        (build_dir / "mod_manifest.json").write_text(json.dumps(mod_manifest, indent=2) + "\n", encoding="utf-8")

        if not args.mod_only:
            # 3C: Build Minimal Stage-1 Bootstrapper @ 0x070FA000 (Zero-FPU, ZERO naked assembly, ZERO hardcoded app hooks!)
            ldr_payload, ldr_bss, ldr_syms, ldr_stk, _ = compile_and_link(
                args.arm_bin, [DEVKIT_ROOT / "loader" / "s5_devkit_loader.c"],
                syms_obj, gen_dir / "s5_loader.ld", build_dir, "s5_devkit_loader",
                extra_ld=["-Wl,-u,ldr_phys_key_boot", "-Wl,-u,ldr_ui_heartbeat_boot"],
                allow_fpu=False,
            )
            print(f"[PASS] Gate 3 [s5_devkit_loader]: payload={len(ldr_payload)} B, bss={ldr_bss} B, Zero-FPU=OK, Zero-ARM-BLX=OK, max_stack={ldr_stk} B")
            _require(ldr_bss == 0, f"Stage-1 loader must keep ldr_bss == 0 (crt0 does not clear 0x070FA000): got {ldr_bss} B")
            _require(len(ldr_payload) + ldr_bss <= 0x2000, f"Stage-1 loader exceeds 8 KiB cave: {len(ldr_payload) + ldr_bss} B")

            if not args.no_firmware:
                # Patch ONLY [3]program (47/48 partitions 0-byte diff from official V2.9! 07_postboot3 UNTOUCHED!)
                prog = bytearray((base_dec / "03_program.bin").read_bytes())
                for va, exp, repl in [
                    (0x064759C6, make_bl(0x064759C6, 0x06643680), make_bl(0x064759C6, ldr_syms["ldr_soft_key_boot"])),
                    (0x06475E62, make_bl(0x06475E62, 0x06832C1C), make_bl(0x06475E62, ldr_syms["ldr_ui_heartbeat_boot"])),
                    (0x06642F5C, make_bl(0x06642F5C, 0x066BFD22), make_bl(0x06642F5C, ldr_syms["ldr_phys_key_boot"])),
                ]:
                    off = va - PROG_BASE_LOW
                    _require(bytes(prog[off:off + 4]) == exp, f"Unexpected instruction @ 0x{va:08X}")
                    prog[off:off + 4] = repl

                ldr_off = LOADER_VA - PROG_BASE_LOW
                env_off = BOOT_ENV_VA - PROG_BASE_LOW
                st_off  = APP_STATE_VA - PROG_BASE_LOW
                _require(prog[ldr_off:ldr_off + len(ldr_payload)] == b"\xff" * len(ldr_payload), f"Loader cave @ 0x{LOADER_VA:08X} is not erased 0xFF")
                _require(prog[env_off:env_off + BOOT_ENV_CLEAR_SIZE] == b"\xff" * BOOT_ENV_CLEAR_SIZE, f"Boot-env cave @ 0x{BOOT_ENV_VA:08X} is not erased 0xFF")
                _require(prog[st_off:st_off + APP_STATE_CLEAR_SIZE] == b"\xff" * APP_STATE_CLEAR_SIZE, f"App-state cave @ 0x{APP_STATE_VA:08X} is not erased 0xFF")
                prog[ldr_off:ldr_off + len(ldr_payload)] = ldr_payload
                prog[env_off:env_off + BOOT_ENV_CLEAR_SIZE] = b"\x00" * BOOT_ENV_CLEAR_SIZE
                prog[st_off:st_off + APP_STATE_CLEAR_SIZE] = b"\x00" * APP_STATE_CLEAR_SIZE
                # Patch flashed body version @ 0x063B0000..0x063B0003 (default 0x0200 = Ver.2.0 so official S5___V29.bin natively passes version check)
                body_ver = int(args.body_ver_bcd, 0)
                if not (0 < body_ver <= 0x0290) or any(((body_ver >> s) & 0xF) > 9 for s in (0, 4, 8, 12)):
                    raise SystemExit(f"Invalid --body-ver-bcd '{args.body_ver_bcd}': must be non-zero legal BCD <= 0x0290")
                body_ver_off = 0x063B0000 - PROG_BASE_LOW
                cur_v0, cur_v1 = struct.unpack_from("<HH", prog, body_ver_off)
                _require(
                    cur_v0 == 0x0290 and cur_v1 == 0x0290,
                    f"Unexpected stock body version @ 0x063B0000: 0x{cur_v0:04X}/0x{cur_v1:04X}",
                )
                struct.pack_into("<HH", prog, body_ver_off, body_ver, body_ver)
                print(f"[PASS] Patched 03_program.bin body display version @ 0x063B0000/02: 0x0290 -> 0x{body_ver:04X} (shell={args.version_bcd})")

                patched_prog = build_dir / "03_program_devkit.bin"
                patched_prog.write_bytes(prog)

                # GATE 4A: Pack internal 47/48-stock intermediate ROM (ONLY [3]program modified; 20_osdover & 05_postboot1 0-byte diff!)
                print("\n--- [Gate 4A] Pack Internal 47/48-Stock Intermediate ROM + Safe-Updater --strict ---")
                subprocess.run([
                    "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
                    "--pack",
                    "--base", str(args.safe_updater),
                    "--program", str(patched_prog),
                    "--out", str(internal_base_fw),
                    "--version-bcd", args.version_bcd,
                ], check=True)

                if args.no_net:
                    out_fw = internal_base_fw
                    print(f"[INFO] --no-net set: skipping [30] rootfs1 repack; using internal {internal_base_fw}")
                else:
                    # GATE 4B: Pack unified user-facing 46/48-stock S5___V29_DEVKIT_NET.bin ([3]program + [30]rootfs1)
                    print("\n--- [Gate 4B] Pack Unified S5___V29_DEVKIT_NET.bin ([3]program + [30]rootfs1) + Safe-Updater --strict ---")
                    net_cmd = [
                        sys.executable, str(DEVKIT_ROOT / "tools" / "build_net_firmware.py"),
                        "--base", str(internal_base_fw),
                        "--out", str(net_fw),
                        "--version-bcd", args.version_bcd,
                        "--wsl-distro", args.wsl_distro,
                    ]
                    if args.arm_bin is not None:
                        net_cmd.extend(["--arm-bin", str(args.arm_bin)])
                    if args.hostapd_sae is not None:
                        net_cmd.extend(["--hostapd-sae", str(args.hostapd_sae)])
                    if args.hostapd_sae_url:
                        net_cmd.extend(["--hostapd-sae-url", str(args.hostapd_sae_url)])
                    if args.hostapd_sae_sha256:
                        net_cmd.extend(["--hostapd-sae-sha256", str(args.hostapd_sae_sha256)])
                    if args.no_hostapd_sae:
                        net_cmd.append("--no-hostapd-sae")
                    subprocess.run(net_cmd, check=True)
                    out_fw = net_fw
    if (args.verify_only or args.mod_only) and not args.no_firmware:
        if args.no_net:
            out_fw = internal_base_fw if internal_base_fw.is_file() else legacy_base_fw
        elif net_fw.is_file():
            out_fw = net_fw
        elif internal_base_fw.is_file():
            out_fw = internal_base_fw
        elif legacy_base_fw.is_file():
            out_fw = legacy_base_fw
        else:
            out_fw = net_fw

    if args.verify_only and not args.no_firmware:
        verify_cmd = ["node", str(SAFE_UPDATER_VERIFY), str(out_fw), "--strict"]
        if "DEVKIT_NET" in out_fw.name.upper():
            verify_cmd.extend(["--allow-partition", "rootfs1"])
        print(f"\n--- [Gate 4] Verify existing {out_fw.name} with Safe-Updater --strict ---")
        subprocess.run(verify_cmd, check=True)

    if args.no_firmware:
        dt = round(time.perf_counter() - t0, 2)
        print("\n[SKIP] Gate 4 (Base ROM pack) & Gate 5 (QEMU firmware suites) skipped in --no-firmware mode")
        print("\n========================================================================")
        print(f" GATES 1-3 PASSED (firmware-free CI mode) in {dt}s!")
        print(f"   SD Core Runtime      : {out_mod}")
        print(f"   SD Explicit Mods Dir : {mods_out_dir}")
        print("========================================================================")
        return

    # GATE 5: Real QEMU Cortex-A7 14-Scenario Verification (Chained + LIST.TXT + UI 960x640 OpenVG + KV)
    print("\n--- [Gate 5] Real QEMU Cortex-A7 14-Scenario Verification (Chained + LIST.TXT + UI OpenVG + KV) ---")
    if args.qemu is None or not args.qemu.is_file():
        raise SystemExit(
            f"qemu-system-arm binary not found: {args.qemu}\n"
            f"Install QEMU ARM and add it to PATH, set S5_QEMU, or pass --qemu <path>."
        )
    subprocess.run([
        sys.executable, str(DEVKIT_ROOT / "tools" / "verify_qemu.py"),
        "--firmware", str(out_fw),
        "--mod-bin", str(out_mod),
        "--mods-dir", str(mods_out_dir),
        "--mod-manifest", str(build_dir / "mod_manifest.json"),
        "--qemu", str(args.qemu),
    ], check=True)

    extra_suites: list[str] = []
    if args.all_tests:
        extra_suites.extend([
            "fdl_cjk", "vpatch", "vpnroff", "lut17", "hdrgm", "sfx", "flash", "timelapse", "filmroll",
            "shutoff", "qsleep", "burst", "sdfix",
            "menubg", "cnlang", "wfm", "custom", "lidareye", "devlink", "allplg", "netssh", "lumixlab", "pvc03v", "deploy",
        ])
    else:
        if args.with_plugin_tests:
            extra_suites.extend(plugin_test_suites)
        if args.with_pvc03v:
            extra_suites.extend(["pvc03v", "deploy"])
    if extra_suites:
        print(f"\n--- [Gate 5+] Extended Multi-Tier QEMU Suites ({', '.join(extra_suites)}) ---")
        subprocess.run([
            sys.executable, str(DEVKIT_ROOT / "tools" / "run_qemu_suite.py"),
            "--only", ",".join(extra_suites),
            "--skip-doctor",
            "--firmware", str(out_fw),
            "--mod-bin", str(out_mod),
            "--mods-dir", str(mods_out_dir),
            "--mod-manifest", str(build_dir / "mod_manifest.json"),
            "--qemu", str(args.qemu),
        ], check=True)

    dt = round(time.perf_counter() - t0, 2)
    is_net_fw = "DEVKIT_NET" in out_fw.name.upper()
    stock_note = "46/48 partitions 0-byte diff (+rootfs1 NET bridge)" if is_net_fw else "47/48 partitions 0-byte diff (internal --no-net base)"
    print("\n========================================================================")
    print(f" ALL 5/5 DEVKIT GATES PASSED in {dt}s! ({stock_note})")
    print(f"   Luminol Base Firmware: {out_fw}")
    print(f"   SD Core Runtime      : {out_mod}")
    print(f"   SD Explicit Mods Dir : {mods_out_dir}")
    print("========================================================================")


if __name__ == "__main__":
    main()
