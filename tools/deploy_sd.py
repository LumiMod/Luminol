#!/usr/bin/env python3
"""Foolproof SD card staging, hot-sync, rescue card builder & auditor for Luminol (DC-S5 MC801 V2.9).

Zero external Python dependencies (uses stdlib + Node.js built-in safe-updater verifier).

Subcommands:
  stage-first-flash --target <sd_root>   Verify firmware (--strict), stage 8.3 S5___V20.BIN + S5_DK.BIN + MODS/
                                         with full read-back SHA-256 verification (critical when 0x8631801A=1).
  sync-mods         --target <sd_root>   Hot-update S5_DK.BIN + MODS/*.s5p without touching KV/LUT/SFX/DCIM.
  make-rescue       --official <fw> --target <sd_root>
                                         Verify exact official V2.90 SHA-256 and write Channel-4 MC801.upd.
  audit             --target <sd_root>   Audit FAT32 8.3 compliance, S5_DK.BIN / *.s5p / LUT/*.S5L CRC32, LIST.TXT,
                                         plugin arena budget (<= 1,012 KiB), MC801e.upd danger, and logs.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path
from typing import Any

from bake_s5l import read_verified_s5l
from s5_version import (
    S5_DK_ABI_MAJOR as S5_DK_ABI,
    S5_DK_HDR_MAGIC as S5_DK_MAGIC,
    S5_DK_HDR_SIZE,
    S5_PLG_ABI_MAJOR as S5_PLG_ABI,
    S5_PLG_HDR_MAGIC as S5_PLG_MAGIC,
    S5_PLG_HDR_SIZE,
    S5_VER_HANDSHAKE_MAGIC,
    extract_firmware_base_version,
    format_version,
    unpack_devkit_header,
    unpack_plugin_header,
)

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent

DEFAULT_FIRMWARE = DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_NET.bin"
DEFAULT_MOD_BIN = DEVKIT_ROOT / "out" / "S5_DK.BIN"
DEFAULT_MODS_DIR = DEVKIT_ROOT / "out" / "mods"
SAFE_UPDATER_VERIFY = DEVKIT_ROOT / "safe-updater" / "tools" / "verify_s5_v29_flash_safety.mjs"

OFFICIAL_V29_SHA256 = "b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1"
EXPECTED_UPD_SIZE = 90_238_464

MOD_LOAD_VA = 0x07100000
MOD_CODE_LIMIT = 0x00040000  # 256 KiB (0x07100000..0x0713FFFF)
# 3-segment safe 03_program tail RWX plugin arenas (matches sdk/src/s5_plugin_mgr.c Best-Fit 1:1):
#   Arena 0: 0x07205000..0x07266FFF (392 KiB)
#   Arena 1: 0x07140000..0x071BFFFF (512 KiB; 0x071C0000..0x071FFFFF reserved for DevLink RX)
#   Arena 2: 0x070DD000..0x070F7FFF (108 KiB)
PLUGIN_ARENA_SEGMENTS = (0x00062000, 0x00080000, 0x0001B000)
PLUGIN_ARENA_LIMIT = sum(PLUGIN_ARENA_SEGMENTS)  # 1,036,288 B (1,012 KiB)
PLUGIN_MAX_COUNT = 24

FAT32_83_STEM_RE = re.compile(r"^[A-Za-z0-9_-]{1,8}$")
FAT32_83_EXT_RE = re.compile(r"^[A-Za-z0-9_-]{1,3}$")


def is_valid_fat32_83(name: str) -> bool:
    """Strict Panasonic FAT32 8.3 filename validator (0x06678908 rejects LFN with 0xA402)."""
    if not name or "/" in name or "\\" in name or name in (".", ".."):
        return False
    parts = name.split(".")
    if len(parts) == 1:
        return bool(FAT32_83_STEM_RE.match(parts[0]))
    if len(parts) == 2:
        return bool(FAT32_83_STEM_RE.match(parts[0]) and FAT32_83_EXT_RE.match(parts[1]))
    return False


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def copy_and_verify(src: Path, dst: Path, label: str = "") -> dict[str, Any]:
    """Copy `src` -> `dst`, fsync, then perform a fresh full read-back SHA-256 check."""
    if not src.is_file():
        raise RuntimeError(f"Source file not found: {src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    src_size = src.stat().st_size
    src_hasher = hashlib.sha256()

    with src.open("rb") as fin, dst.open("wb") as fout:
        while True:
            chunk = fin.read(1 << 20)
            if not chunk:
                break
            src_hasher.update(chunk)
            fout.write(chunk)
        fout.flush()
        try:
            os.fsync(fout.fileno())
        except OSError:
            pass

    src_sha = src_hasher.hexdigest()
    dst_size = dst.stat().st_size
    dst_sha = sha256_file(dst)
    if dst_size != src_size or dst_sha != src_sha:
        raise RuntimeError(
            f"READ-BACK VERIFICATION FAILED for {label or dst.name}!\n"
            f"  src: {src_size} B, sha256={src_sha}\n"
            f"  dst: {dst_size} B, sha256={dst_sha}"
        )
    return {
        "src": str(src),
        "dst": str(dst),
        "size_bytes": dst_size,
        "sha256": dst_sha,
        "verified": True,
    }


def write_text_and_verify(text: str, dst: Path) -> dict[str, Any]:
    data = text.encode("utf-8")
    dst.parent.mkdir(parents=True, exist_ok=True)
    with dst.open("wb") as fout:
        fout.write(data)
        fout.flush()
        try:
            os.fsync(fout.fileno())
        except OSError:
            pass
    exp_sha = hashlib.sha256(data).hexdigest()
    got_sha = sha256_file(dst)
    if got_sha != exp_sha:
        raise RuntimeError(f"Read-back SHA-256 mismatch writing {dst}")
    return {"dst": str(dst), "size_bytes": len(data), "sha256": got_sha, "verified": True}


def find_dangerous_mc801e(target: Path) -> list[Path]:
    hits: list[Path] = []
    if not target.is_dir():
        return hits
    for p in target.iterdir():
        if p.name.lower() == "mc801e.upd":
            hits.append(p)
    return hits


def inspect_upd_header(path: Path) -> dict[str, Any]:
    if not path.is_file():
        raise RuntimeError(f"Firmware file not found: {path}")
    size = path.stat().st_size
    with path.open("rb") as f:
        head = f.read(0x300)
    if len(head) < 0x300:
        raise RuntimeError(f"UPD file too small ({size} B): {path}")
    magic = head[0:4]
    hdr_size, fmt_ver = struct.unpack_from("<II", head, 4)
    model = head[0x0C:0x1C].split(b"\x00", 1)[0].decode("ascii", errors="replace")
    vers = [struct.unpack_from("<H", head, off)[0] for off in (0x01C, 0x01E, 0x2BC, 0x2BE)]
    u_type = struct.unpack_from("<I", head, 0x20)[0]
    outer_crc = struct.unpack_from("<I", head, 0x40)[0]
    ver_bcd = vers[0]
    ver_consistent = len(set(vers)) == 1 and ver_bcd > 0
    return {
        "path": str(path),
        "size_bytes": size,
        "size_ok": size == EXPECTED_UPD_SIZE,
        "magic_ok": magic == b"UPD\x00",
        "hdr_size": hdr_size,
        "fmt_ver": fmt_ver,
        "model": model,
        "version_bcd": f"0x{ver_bcd:04X}",
        "version_bcd_int": ver_bcd,
        "version_consistent": ver_consistent,
        "u_type": f"0x{u_type:08X}",
        "u_type_ok": u_type == 0x00010004,
        "outer_crc32": f"0x{outer_crc:08X}",
    }


def derive_sd_fw_name(version_bcd: int) -> str:
    """Map UPD BCD version (e.g. 0x0200 -> S5___V20.BIN, 0x0300 -> S5___V30.BIN)."""
    major = (version_bcd >> 8) & 0xF
    minor = (version_bcd >> 4) & 0xF
    name = f"S5___V{major}{minor}.BIN"
    if not is_valid_fat32_83(name):
        name = "S5___V20.BIN"
    return name


def verify_s5_dk_bin(path: Path) -> dict[str, Any]:
    if not path.is_file():
        raise RuntimeError(f"S5_DK.BIN not found: {path}")
    raw = path.read_bytes()
    if len(raw) < S5_DK_HDR_SIZE:
        raise RuntimeError(f"S5_DK.BIN truncated ({len(raw)} B < {S5_DK_HDR_SIZE} B): {path}")
    hdr = unpack_devkit_header(raw)
    magic = hdr["magic"]
    abi = hdr["abi_major"]
    load_va = hdr["load_addr"]
    entry_va = hdr["entry_addr"]
    payload_sz = hdr["payload_size"]
    bss_sz = hdr["bss_size"]
    crc_hdr = hdr["crc32"]
    if magic != S5_DK_MAGIC or abi != S5_DK_ABI or load_va != MOD_LOAD_VA:
        raise RuntimeError(
            f"Invalid S5_DK.BIN header: magic=0x{magic:08X} abi={abi} load_va=0x{load_va:08X}"
        )
    if hdr["ver_magic"] != S5_VER_HANDSHAKE_MAGIC or hdr["base_version"] == 0 or hdr["core_version"] == 0:
        raise RuntimeError(
            f"Invalid S5_DK.BIN version block: ver_magic=0x{hdr['ver_magic']:08X} "
            f"base=0x{hdr['base_version']:08X} core=0x{hdr['core_version']:08X}"
        )
    if len(raw) != S5_DK_HDR_SIZE + payload_sz:
        raise RuntimeError(f"S5_DK.BIN size mismatch: file={len(raw)}, header expects {S5_DK_HDR_SIZE + payload_sz}")
    crc_calc = zlib.crc32(raw[S5_DK_HDR_SIZE:]) & 0xFFFFFFFF
    if crc_calc != crc_hdr:
        raise RuntimeError(f"S5_DK.BIN CRC32 mismatch: hdr=0x{crc_hdr:08X} calc=0x{crc_calc:08X}")
    total_ram = payload_sz + bss_sz
    if total_ram > MOD_CODE_LIMIT:
        raise RuntimeError(f"S5_DK.BIN RAM footprint {total_ram} B exceeds 256 KiB limit ({MOD_CODE_LIMIT} B)")
    return {
        "path": str(path),
        "size_bytes": len(raw),
        "payload_bytes": payload_sz,
        "bss_bytes": bss_sz,
        "ram_bytes": total_ram,
        "headroom_bytes": MOD_CODE_LIMIT - total_ram,
        "entry_va": f"0x{entry_va:08X}",
        "crc32": f"0x{crc_hdr:08X}",
        "base_version": hdr["base_version"],
        "core_version": hdr["core_version"],
        "base_version_str": format_version(hdr["base_version"]),
        "core_version_str": format_version(hdr["core_version"]),
    }


def verify_s5p_plugin(path: Path) -> dict[str, Any]:
    if not path.is_file():
        raise RuntimeError(f"Plugin not found: {path}")
    if not is_valid_fat32_83(path.name):
        raise RuntimeError(f"Plugin filename violates strict FAT32 8.3: {path.name}")
    raw = path.read_bytes()
    if len(raw) < S5_PLG_HDR_SIZE:
        raise RuntimeError(f"Plugin truncated ({len(raw)} B < {S5_PLG_HDR_SIZE} B): {path.name}")
    hdr = unpack_plugin_header(raw)
    magic = hdr["magic"]
    abi = hdr["abi_major"]
    entry_off = hdr["entry_off"]
    payload_sz = hdr["payload_size"]
    bss_sz = hdr["bss_size"]
    reloc_cnt = hdr["reloc_count"]
    crc_hdr = hdr["crc32"]
    if magic != S5_PLG_MAGIC or abi != S5_PLG_ABI:
        raise RuntimeError(f"{path.name}: bad header magic=0x{magic:08X} abi={abi}")
    if hdr["ver_magic"] != S5_VER_HANDSHAKE_MAGIC or hdr["req_base_version"] == 0 or hdr["req_core_version"] == 0:
        raise RuntimeError(
            f"{path.name}: missing/invalid version block ver_magic=0x{hdr['ver_magic']:08X} "
            f"base=0x{hdr['req_base_version']:08X} core=0x{hdr['req_core_version']:08X}"
        )
    if (entry_off & 1) == 0:
        raise RuntimeError(f"{path.name}: entry_off=0x{entry_off:X} missing Thumb bit")
    expected_len = S5_PLG_HDR_SIZE + payload_sz + reloc_cnt * 4
    if len(raw) != expected_len:
        raise RuntimeError(f"{path.name}: size {len(raw)} != expected {expected_len}")
    crc_calc = zlib.crc32(raw[S5_PLG_HDR_SIZE:]) & 0xFFFFFFFF
    if crc_calc != crc_hdr:
        raise RuntimeError(f"{path.name}: CRC32 mismatch hdr=0x{crc_hdr:08X} calc=0x{crc_calc:08X}")
    # Loader aligns both peak_bytes and arena_bytes to 128 bytes (matches plg_arena_alloc)
    peak_raw = max(payload_sz + bss_sz, payload_sz + reloc_cnt * 4)
    peak_bytes = ((peak_raw + 127) // 128) * 128
    arena_bytes = ((payload_sz + bss_sz + 127) // 128) * 128
    return {
        "name": path.name,
        "size_bytes": len(raw),
        "payload_bytes": payload_sz,
        "bss_bytes": bss_sz,
        "peak_bytes": peak_bytes,
        "arena_bytes": arena_bytes,
        "reloc_count": reloc_cnt,
        "crc32": f"0x{crc_hdr:08X}",
        "req_base_version": hdr["req_base_version"],
        "req_core_version": hdr["req_core_version"],
    }


def simulate_best_fit_arenas(enabled: list[str], plg_map: dict[str, dict[str, Any]]) -> tuple[bool, int, str | None]:
    """Mirror sdk/src/s5_plugin_mgr.c Best-Fit 3-segment arena placement exactly."""
    rem = list(PLUGIN_ARENA_SEGMENTS)
    total_used = 0
    for name in enabled:
        info = plg_map.get(name.lower())
        if info is None:
            continue
        peak = info["peak_bytes"]
        commit = info["arena_bytes"]
        best_i = -1
        best_rem = 1 << 30
        for i, r in enumerate(rem):
            if r >= peak and r < best_rem:
                best_rem = r
                best_i = i
        if best_i < 0:
            return False, total_used, (
                f"plugin '{name}' (peak {peak:,} B) does not fit in remaining 3-segment arenas {rem}"
            )
        rem[best_i] -= commit
        total_used += commit
    return True, total_used, None


def parse_list_txt(text: str) -> list[str]:
    entries: list[str] = []
    seen: set[str] = set()
    for raw_line in text.lstrip("\ufeff").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        key = line.lower()
        if key not in seen:
            seen.add(key)
            entries.append(line)
    return entries


def build_list_txt(
    available_plugins: list[str],
    enable_sfx: bool,
    enable_wfm: bool = False,
) -> str:
    avail_map = {p.lower(): p for p in available_plugins}
    lines = [
        "# Luminol explicit plugin load list (strict FAT32 8.3, top-to-bottom Hook & UI order)",
        "# Lines starting with # are disabled. Only listed .s5p files are loaded.",
    ]
    preferred_enabled = ["lut17.s5p", "v_patch.s5p"]
    if enable_sfx:
        preferred_enabled.append("sfx.s5p")
    if enable_wfm:
        preferred_enabled.append("wfm.s5p")

    emitted: set[str] = set()
    for want in preferred_enabled:
        if want in avail_map:
            lines.append(avail_map[want])
            emitted.add(want)

    for p in sorted(available_plugins):
        low = p.lower()
        if low not in emitted:
            if low == "lidareye.s5p":
                lines.append("# Unstable test build (not yet real-hardware verified):")
            elif low == "spktr.s5p":
                lines.append("# Beta plugin (mutually exclusive with lut17.s5p; requires A:\\SPK\\):")
            lines.append(f"# {p}")
            emitted.add(low)

    return "\n".join(lines) + "\n"


def _glob_s5p(directory: Path) -> list[Path]:
    """Case-insensitive *.s5p scan (FAT32 on Linux frequently stores uppercase .S5P)."""
    return sorted(
        (p for p in directory.iterdir() if p.is_file() and p.suffix.lower() == ".s5p"),
        key=lambda p: p.name.lower(),
    )


def run_safe_updater_strict(fw_path: Path, allow_partitions: list[str] | None = None) -> None:
    if not SAFE_UPDATER_VERIFY.is_file():
        raise RuntimeError(f"Safe-Updater verifier not found: {SAFE_UPDATER_VERIFY}")
    cmd = ["node", str(SAFE_UPDATER_VERIFY), str(fw_path), "--strict"]
    for part in (allow_partitions or []):
        cmd.extend(["--allow-partition", part])
    proc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"Safe-Updater --strict verification FAILED for {fw_path}:\n"
            f"{proc.stdout}\n{proc.stderr}"
        )


def _stage_mods_tree(
    target: Path,
    mod_bin: Path,
    mods_dir: Path,
    write_list: bool,
    enable_sfx: bool,
    enable_wfm: bool = False,
) -> dict[str, Any]:
    dk_info = verify_s5_dk_bin(mod_bin)
    if not mods_dir.is_dir():
        raise RuntimeError(f"Mods directory not found: {mods_dir}")

    s5ps = _glob_s5p(mods_dir)
    if not s5ps:
        raise RuntimeError(f"No *.s5p plugins found in {mods_dir}")

    plugin_infos: dict[str, dict[str, Any]] = {}
    for p in s5ps:
        pinfo = verify_s5p_plugin(p)
        if (
            pinfo["req_base_version"] != dk_info["base_version"]
            or pinfo["req_core_version"] != dk_info["core_version"]
        ):
            raise RuntimeError(
                f"{p.name}: version mismatch vs S5_DK.BIN "
                f"({format_version(pinfo['req_base_version'])}/{format_version(pinfo['req_core_version'])} != "
                f"{dk_info['base_version_str']}/{dk_info['core_version_str']}); rebuild plugins and S5_DK.BIN together"
            )
        plugin_infos[p.name.lower()] = pinfo

    # Decide LIST.TXT content and validate enabled plugin arena footprint BEFORE copying
    dst_mods = target / "MODS"
    dst_list = dst_mods / "LIST.TXT"
    if write_list or not dst_list.is_file():
        list_text = build_list_txt(
            [p.name for p in s5ps],
            enable_sfx=enable_sfx,
            enable_wfm=enable_wfm,
        )
        enabled = parse_list_txt(list_text)
        will_write_list = True
    else:
        list_text = dst_list.read_text(encoding="utf-8", errors="replace")
        enabled = parse_list_txt(list_text)
        will_write_list = False

    if len(enabled) > PLUGIN_MAX_COUNT:
        raise RuntimeError(f"LIST.TXT enables {len(enabled)} plugins (max {PLUGIN_MAX_COUNT})")

    # Preserved lists can enable custom plugins that are already on the card.
    retained_plugins = {} if will_write_list else {p.name.lower(): p for p in _glob_s5p(dst_mods)}
    for name in enabled:
        if not is_valid_fat32_83(name):
            raise RuntimeError(f"LIST.TXT entry violates FAT32 8.3: {name}")
        key = name.lower()
        if key not in plugin_infos:
            retained = retained_plugins.get(key)
            if retained is None:
                raise RuntimeError(f"LIST.TXT references missing .s5p: {name}")
            pinfo = verify_s5p_plugin(retained)
            if (
                pinfo["req_base_version"] != dk_info["base_version"]
                or pinfo["req_core_version"] != dk_info["core_version"]
            ):
                raise RuntimeError(
                    f"Retained enabled plugin {retained.name}: version mismatch vs S5_DK.BIN "
                    f"({format_version(pinfo['req_base_version'])}/{format_version(pinfo['req_core_version'])} != "
                    f"{dk_info['base_version_str']}/{dk_info['core_version_str']}); "
                    f"update or disable it in LIST.TXT before syncing"
                )
            plugin_infos[key] = pinfo
    fits, arena_used, fit_err = simulate_best_fit_arenas(enabled, plugin_infos)
    if not fits:
        raise RuntimeError(
            f"Enabled plugins ({', '.join(enabled)}) exceed {PLUGIN_ARENA_LIMIT // 1024} KiB 3-segment arena: {fit_err}"
        )

    copied: list[dict[str, Any]] = []
    copied.append(copy_and_verify(mod_bin, target / "S5_DK.BIN", "S5_DK.BIN"))
    for p in s5ps:
        copied.append(copy_and_verify(p, dst_mods / p.name, f"MODS/{p.name}"))
    if will_write_list:
        copied.append(write_text_and_verify(list_text, dst_list))

    return {
        "s5_dk": dk_info,
        "plugins_staged": [p.name for p in s5ps],
        "list_txt_written": will_write_list,
        "enabled_plugins": enabled,
        "arena_used_bytes": arena_used,
        "arena_limit_bytes": PLUGIN_ARENA_LIMIT,
        "files_verified": copied,
    }


def cmd_stage_first_flash(args: argparse.Namespace) -> int:
    target = Path(args.target).resolve()
    if not target.is_dir():
        raise SystemExit(f"Target SD directory does not exist: {target}")

    danger = find_dangerous_mc801e(target)
    if danger:
        raise SystemExit(
            f"REFUSED: Dangerous `MC801e.upd` found on target root ({danger[0]})!\n"
            "MC801e.upd triggers Channel 4 mode=3 which skips Phase C and WIPES 128 KiB eep_adj calibration!\n"
            "Delete MC801e.upd manually before staging this card."
        )

    fw_src = Path(args.firmware).resolve()
    hdr = inspect_upd_header(fw_src)
    if not (hdr["size_ok"] and hdr["magic_ok"] and hdr["model"] == "MC801" and hdr["version_consistent"] and hdr["u_type_ok"]):
        raise SystemExit(f"REFUSED: Invalid MC801 UPD header in {fw_src}: {json.dumps(hdr)}")

    allow_parts = list(getattr(args, "allow_partition", None) or [])
    if getattr(args, "net_firmware", False) or "DEVKIT_NET" in fw_src.name.upper():
        if "rootfs1" not in allow_parts:
            allow_parts.append("rootfs1")

    if not args.json:
        extra = f" (allow-partition: {', '.join(allow_parts)})" if allow_parts else ""
        print(f"[1/4] Running mandatory Safe-Updater v2 --strict gate on {fw_src.name}{extra}...")
    run_safe_updater_strict(fw_src, allow_partitions=allow_parts)

    fw_name = derive_sd_fw_name(hdr["version_bcd_int"]) if args.fw_name == "auto" else args.fw_name
    if not is_valid_fat32_83(fw_name):
        raise SystemExit(f"REFUSED: --fw-name '{fw_name}' violates strict FAT32 8.3 (would fail with 0xA402 on <=32 GB FAT32 cards)!")
    if fw_name.lower() == "mc801e.upd":
        raise SystemExit("REFUSED: Never name a firmware file MC801e.upd!")

    if not args.only_firmware:
        dk_pre = verify_s5_dk_bin(Path(args.mod_bin).resolve())
        fw_base_ver = extract_firmware_base_version(fw_src, DEVKIT_ROOT)
        if fw_base_ver is None:
            raise SystemExit(
                f"REFUSED: {fw_src.name} lacks Stage-1 version stamp (rebuild base firmware with current loader)."
            )
        if fw_base_ver != dk_pre["base_version"]:
            raise SystemExit(
                f"REFUSED: Base firmware version {format_version(fw_base_ver)} does not match "
                f"S5_DK.BIN required base version {dk_pre['base_version_str']}; rebuild firmware + S5_DK.BIN together!"
            )

    if not args.json:
        print(f"[2/4] Copying {fw_src.name} -> {target / fw_name} ({hdr['size_bytes']:,} B, ver={hdr['version_bcd']}) + full read-back SHA-256...")
    fw_copy = copy_and_verify(fw_src, target / fw_name, fw_name)

    mods_res: dict[str, Any] | None = None
    if not args.only_firmware:
        if not args.json:
            print(f"[3/4] Staging S5_DK.BIN + MODS/ (8.3 + CRC32 + arena budget + read-back SHA-256)...")
        mods_res = _stage_mods_tree(
            target=target,
            mod_bin=Path(args.mod_bin).resolve(),
            mods_dir=Path(args.mods_dir).resolve(),
            write_list=True,
            enable_sfx=args.enable_sfx,
            enable_wfm=args.enable_wfm,
        )
    else:
        if not args.json:
            print("[3/4] Skipping S5_DK.BIN / MODS/ (--only-firmware)")

    if not args.json:
        print("[4/4] Running post-stage SD audit...")
    audit_res = run_audit(target)
    if not audit_res["ok"]:
        raise SystemExit("Post-stage SD audit FAILED:\n" + json.dumps(audit_res, indent=2))

    result = {
        "ok": True,
        "target": str(target),
        "firmware_sd_name": fw_name,
        "firmware_version_bcd": hdr["version_bcd"],
        "firmware_copy": fw_copy,
        "mods": mods_res,
        "audit": audit_res,
    }
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print("========================================================================")
        print(f" PASS: First-Flash SD Card Staged & Read-Back Verified -> {target}")
        print("========================================================================")
        print(f"  Base Firmware : {fw_name} (ver {hdr['version_bcd']}, SHA-256={fw_copy['sha256']})")
        if mods_res:
            print(f"  Core Runtime  : S5_DK.BIN ({mods_res['s5_dk']['ram_bytes']:,} / {MOD_CODE_LIMIT:,} B RAM)")
            print(f"  Enabled Mods  : {', '.join(mods_res['enabled_plugins'])} "
                  f"({mods_res['arena_used_bytes']:,} / {PLUGIN_ARENA_LIMIT:,} B arena)")
            net_mods = [m for m in mods_res["enabled_plugins"] if m.lower() in ("netssh.s5p", "lumixlab.s5p")]
            if net_mods and "rootfs1" not in allow_parts:
                print(
                    f"  [WARN] Network plugins enabled ({', '.join(net_mods)}) with plain DEVKIT_BASE firmware:\n"
                    f"         Wi-Fi/BLE/NetSSH require S5___V29_DEVKIT_NET.bin (--net-firmware)!"
                )
        root_clean_chk = next((c for c in audit_res["checks"] if c["name"] == "sd.root_hygiene"), None)
        if root_clean_chk and root_clean_chk["status"] == "PASS":
            print(f"  SD Root Clean : {root_clean_chk['detail']}")
        elif root_clean_chk:
            print(f"  SD Root Warn  : [{root_clean_chk['status']}] {root_clean_chk['detail']}")
        print("  Eject SD card safely before inserting into camera Slot 1.")
    return 0


def cmd_sync_mods(args: argparse.Namespace) -> int:
    target = Path(args.target).resolve()
    if not target.is_dir():
        raise SystemExit(f"Target SD directory does not exist: {target}")

    danger = find_dangerous_mc801e(target)
    if danger:
        raise SystemExit(f"REFUSED: Dangerous `MC801e.upd` detected on {target}; remove it first!")

    write_list = bool(args.update_list or args.enable_sfx or args.enable_wfm)
    mods_res = _stage_mods_tree(
        target=target,
        mod_bin=Path(args.mod_bin).resolve(),
        mods_dir=Path(args.mods_dir).resolve(),
        write_list=write_list,
        enable_sfx=args.enable_sfx,
        enable_wfm=args.enable_wfm,
    )
    audit_res = run_audit(target)
    if not audit_res["ok"]:
        raise SystemExit("Post-sync SD audit FAILED:\n" + json.dumps(audit_res, indent=2))

    result = {"ok": True, "target": str(target), "mods": mods_res, "audit": audit_res}
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print(f"PASS: Hot-synced S5_DK.BIN + {len(mods_res['plugins_staged'])} plugins -> {target}")
        print(f"  Enabled Mods : {', '.join(mods_res['enabled_plugins'])} "
              f"({mods_res['arena_used_bytes']:,} / {PLUGIN_ARENA_LIMIT:,} B arena)")
        print("  Preserved    : S5_UD_A/B.BIN, LUT/, SFX/, DCIM/ untouched.")
        print("  Tip          : Power switch OFF -> ON hot-reloads cleanly (no battery pull needed).")
    return 0


def cmd_make_rescue(args: argparse.Namespace) -> int:
    official = Path(args.official).resolve()
    target = Path(args.target).resolve()
    if not official.is_file():
        raise SystemExit(f"Official firmware not found: {official}")
    if not target.is_dir():
        raise SystemExit(f"Target SD directory does not exist: {target}")

    danger = find_dangerous_mc801e(target)
    if danger:
        raise SystemExit(
            f"REFUSED: Dangerous `MC801e.upd` exists on {target}!\n"
            "Channel 4 probes MC801e.upd BEFORE MC801.upd and would block recovery or wipe eep_adj!\n"
            "Delete MC801e.upd first."
        )

    size = official.stat().st_size
    if size != EXPECTED_UPD_SIZE:
        raise SystemExit(f"REFUSED: Official firmware size is {size:,} B, expected exact V2.90 ({EXPECTED_UPD_SIZE:,} B).")
    actual_sha = sha256_file(official)
    if actual_sha != OFFICIAL_V29_SHA256:
        raise SystemExit(
            "REFUSED: SHA-256 does NOT match authentic Panasonic DC-S5 (MC801) V2.90!\n"
            f"  got     : {actual_sha}\n"
            f"  expected: {OFFICIAL_V29_SHA256}"
        )

    if not args.json:
        print(f"[1/2] Official MC801 V2.90 SHA-256 verified ({actual_sha[:16]}...)")
        print(f"[2/2] Writing {target / 'MC801.upd'} + full 90 MB read-back SHA-256...")
    copy_info = copy_and_verify(official, target / "MC801.upd", "MC801.upd")

    result = {
        "ok": True,
        "target": str(target),
        "rescue_file": str(target / "MC801.upd"),
        "sha256": copy_info["sha256"],
        "size_bytes": copy_info["size_bytes"],
    }
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print("========================================================================")
        print(f" PASS: Channel 4 Emergency Recovery Card Ready -> {target / 'MC801.upd'}")
        print("========================================================================")
        print(f"  SHA-256 : {copy_info['sha256']} (100% stock Panasonic V2.90)")
        print("\nCHANNEL 4 BLIND-FLASH RECOVERY CARD (KEEP WITH THIS SD CARD):")
        print("  1. Insert this SD card into SLOT 1 (Slot 1 is checked first with NO fallback if occupied!).")
        print("  2. Use a fully charged genuine Panasonic battery (>= 80%).")
        print("  3. Turn Left Drive Dial to SELF-TIMER (timer icon).")
        print("  4. Hold AF-ON + PLAY together and switch Power ON.")
        print("  5. Screen stays dark & blue LED blinks ~30s -> auto-reboots into 100% stock V2.90.")
        print("  6. NEVER place `MC801e.upd` on any SD card!")
    return 0


def run_audit(target: Path) -> dict[str, Any]:
    checks: list[dict[str, str]] = []

    def add(name: str, status: str, detail: str) -> None:
        checks.append({"name": name, "status": status, "detail": detail})

    if not target.is_dir():
        add("sd.target", "FAIL", f"directory not found: {target}")
        return {"ok": False, "target": str(target), "checks": checks}

    # 1. Dangerous MC801e.upd check
    danger = find_dangerous_mc801e(target)
    if danger:
        add("sd.no_mc801e", "FAIL", f"DANGEROUS MC801e.upd present ({danger[0].name}) — wipes 128 KiB eep_adj in Channel 4!")
    else:
        add("sd.no_mc801e", "PASS", "no MC801e.upd on SD root")

    # 2. Check firmware packages on root (S5___*.BIN / MC801.upd) & SD root directory hygiene
    root_entries = sorted(target.iterdir(), key=lambda p: p.name.lower())
    fw_candidates = [
        p for p in root_entries
        if p.is_file() and (p.name.upper().startswith("S5___") or p.name.lower() == "mc801.upd")
    ]
    for fw in fw_candidates:
        if not is_valid_fat32_83(fw.name):
            add(f"fw.{fw.name}", "FAIL", f"firmware filename '{fw.name}' violates FAT32 8.3 (rename e.g. S5___V30.BIN)")
            continue
        try:
            hdr = inspect_upd_header(fw)
            if hdr["size_ok"] and hdr["magic_ok"] and hdr["model"] == "MC801" and hdr["version_consistent"] and hdr["u_type_ok"]:
                add(f"fw.{fw.name}", "PASS", f"MC801 UPD ver={hdr['version_bcd']} size={hdr['size_bytes']:,} B crc={hdr['outer_crc32']}")
            else:
                add(f"fw.{fw.name}", "FAIL", f"invalid UPD header: {hdr}")
        except Exception as exc:
            add(f"fw.{fw.name}", "FAIL", str(exc))

    # Panasonic's firmware updater scans a small fixed window of SD root directory entries
    # and can skip S5___V30.BIN if macOS dotfiles (._*, .Spotlight-*, .Trashes) or excess clutter exist!
    os_junk = [
        p.name for p in root_entries
        if p.name.startswith("._")
        or p.name in (".DS_Store", ".Trashes", ".fseventsd", ".Spotlight-V100", "System Volume Information")
        or p.name.startswith(".Spotlight")
    ]
    non_83_root = [
        p.name for p in root_entries
        if p.name not in os_junk and not is_valid_fat32_83(p.name)
    ]
    fw_appledouble = [n for n in os_junk if n.upper().startswith("._S5___") or n.lower() == "._mc801.upd"]
    if fw_appledouble:
        add(
            "sd.root_hygiene", "FAIL",
            f"macOS AppleDouble sidecar(s) for firmware found ({', '.join(fw_appledouble)}) — run `dot_clean` or delete them!",
        )
    elif os_junk or non_83_root or (fw_candidates and len(root_entries) > 16):
        reasons: list[str] = []
        if os_junk:
            reasons.append(f"OS metadata clutter: {', '.join(os_junk[:6])}")
        if non_83_root:
            reasons.append(f"non-8.3 root entries: {', '.join(non_83_root[:6])}")
        if fw_candidates and len(root_entries) > 16:
            reasons.append(f"{len(root_entries)} root entries (Panasonic updater may miss firmware when root is cluttered; keep <=16 or use freshly formatted card)")
        add("sd.root_hygiene", "WARN", "; ".join(reasons))
    else:
        add("sd.root_hygiene", "PASS", f"{len(root_entries)} root entry(ies), 100% strict FAT32 8.3 and zero OS clutter")

    # 3. S5_DK.BIN check
    dk_path = target / "S5_DK.BIN"
    dk_ver_pair: tuple[int, int] | None = None
    if dk_path.is_file():
        try:
            dk = verify_s5_dk_bin(dk_path)
            dk_ver_pair = (dk["base_version"], dk["core_version"])
            add(
                "core.S5_DK.BIN", "PASS",
                f"CRC={dk['crc32']} ver={dk['base_version_str']}/{dk['core_version_str']} "
                f"RAM={dk['ram_bytes']:,}/{MOD_CODE_LIMIT:,} B (free {dk['headroom_bytes']:,} B)",
            )
        except Exception as exc:
            add("core.S5_DK.BIN", "FAIL", str(exc))
    else:
        add("core.S5_DK.BIN", "WARN", "S5_DK.BIN not present on SD root (OK for rescue-only card)")

    # 4. MODS/ directory + LIST.TXT + *.s5p + arena budget
    mods_dir = target / "MODS"
    if mods_dir.is_dir():
        bad_83 = [p.name for p in sorted(mods_dir.iterdir()) if not is_valid_fat32_83(p.name)]
        if bad_83:
            add("mods.fat32_83", "FAIL", f"non-8.3 entry in MODS/: {', '.join(bad_83)}")
        else:
            add("mods.fat32_83", "PASS", "all entries in MODS/ comply with strict FAT32 8.3")

        list_path = mods_dir / "LIST.TXT"
        enabled_set = (
            {n.lower() for n in parse_list_txt(list_path.read_text(encoding="utf-8", errors="replace"))}
            if list_path.is_file()
            else set()
        )
        plg_map: dict[str, dict[str, Any]] = {}
        plg_bad: list[str] = []
        plg_warn: list[str] = []
        for p in _glob_s5p(mods_dir):
            try:
                pinfo = verify_s5p_plugin(p)
                if dk_ver_pair is not None and (pinfo["req_base_version"], pinfo["req_core_version"]) != dk_ver_pair:
                    msg = (
                        f"{p.name}: version mismatch ({format_version(pinfo['req_base_version'])}/"
                        f"{format_version(pinfo['req_core_version'])} != "
                        f"{format_version(dk_ver_pair[0])}/{format_version(dk_ver_pair[1])})"
                    )
                    if p.name.lower() in enabled_set or not enabled_set:
                        plg_bad.append(msg)
                    else:
                        plg_warn.append(msg)
                else:
                    plg_map[p.name.lower()] = pinfo
            except Exception as exc:
                plg_bad.append(str(exc))
        if plg_bad:
            add("mods.plugins", "FAIL", "; ".join(plg_bad))
        elif plg_warn:
            add("mods.plugins", "WARN", f"{len(plg_map)} matching; disabled stale .s5p: " + "; ".join(plg_warn))
        else:
            add("mods.plugins", "PASS", f"{len(plg_map)} .s5p plugin(s) passed header, version & CRC32")
        if list_path.is_file():
            enabled = parse_list_txt(list_path.read_text(encoding="utf-8", errors="replace"))
            missing: list[str] = []
            bad_names: list[str] = []
            for name in enabled:
                if not is_valid_fat32_83(name):
                    bad_names.append(name)
                elif name.lower() not in plg_map:
                    missing.append(name)
            fits, arena_used, fit_err = simulate_best_fit_arenas(enabled, plg_map)
            if bad_names:
                add("mods.list_txt", "FAIL", f"non-8.3 entries in LIST.TXT: {', '.join(bad_names)}")
            elif missing:
                add("mods.list_txt", "FAIL", f"LIST.TXT references missing .s5p: {', '.join(missing)}")
            elif len(enabled) > PLUGIN_MAX_COUNT:
                add("mods.list_txt", "FAIL", f"LIST.TXT enables {len(enabled)} plugins (max {PLUGIN_MAX_COUNT})")
            elif not fits:
                add("mods.list_txt", "FAIL", f"3-segment arena OOM: {fit_err}")
            else:
                add(
                    "mods.list_txt", "PASS",
                    f"{len(enabled)} enabled ({', '.join(enabled) or 'none'}), "
                    f"arena={arena_used:,}/{PLUGIN_ARENA_LIMIT:,} B (free {PLUGIN_ARENA_LIMIT - arena_used:,} B)",
                )
        else:
            add("mods.list_txt", "WARN", "MODS/LIST.TXT not found (0 plugins will be loaded)")

    # 5. Optional SFX/, LUT/, BG/, and SPK/ strict 8.3 check
    for sub_name in ("SFX", "LUT", "BG", "SPK"):
        sub_dir = target / sub_name
        if sub_dir.is_dir():
            bad = [p.name for p in sorted(sub_dir.iterdir()) if not is_valid_fat32_83(p.name)]
            if bad:
                add(f"assets.{sub_name}", "FAIL", f"non-8.3 files in {sub_name}/ (will fail 0xA402 on FAT32): {', '.join(bad)}")
            else:
                cnt = sum(1 for p in sub_dir.iterdir() if p.is_file())
                add(f"assets.{sub_name}", "PASS", f"{cnt} file(s) in {sub_name}/ all strict FAT32 8.3")

    lut_dir = target / "LUT"
    if lut_dir.is_dir():
        for path in sorted(lut_dir.iterdir()):
            if path.suffix.lower() != ".s5l" or not path.is_file():
                continue
            try:
                _, grid = read_verified_s5l(path)
            except (OSError, ValueError) as exc:
                add(f"LUT/{path.name}", "FAIL", str(exc))
            else:
                add(f"LUT/{path.name}", "PASS", f"{grid}^3 S5L header and CRC32 verified")

    # 6. Camera unified diagnostic log summary (read-only; only present when Debug Log is ON)
    for log_name in ("S5_DK.LOG",):
        lp = target / log_name
        if lp.is_file():
            lines = [ln.strip() for ln in lp.read_text(encoding="utf-8", errors="replace").splitlines() if ln.strip()]
            tail = lines[-1] if lines else "(empty)"
            add(f"log.{log_name}", "PASS", f"{len(lines)} line(s); last: {tail[:120]}")

    fails = sum(1 for c in checks if c["status"] == "FAIL")
    warns = sum(1 for c in checks if c["status"] == "WARN")
    return {
        "ok": fails == 0,
        "target": str(target),
        "fails": fails,
        "warns": warns,
        "checks": checks,
    }


def cmd_audit(args: argparse.Namespace) -> int:
    res = run_audit(Path(args.target).resolve())
    if args.json:
        print(json.dumps(res, indent=2))
    else:
        print(f"=== Luminol SD Card Audit: {res['target']} ===")
        for c in res["checks"]:
            print(f"[{c['status']:4s}] {c['name']:18s} {c['detail']}")
        print(f"Summary: {'PASS' if res['ok'] else 'FAIL'} (FAIL={res['fails']}, WARN={res['warns']})")
    return 0 if res["ok"] else 1


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Luminol DC-S5 SD card deploy, hot-sync, rescue & audit CLI")
    ap.add_argument("--json", action="store_true", help="Emit machine-readable JSON output")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_first = sub.add_parser("stage-first-flash", help="Stage verified Luminol base firmware (8.3) + S5_DK.BIN + MODS/ for first flash")
    p_first.add_argument("--target", required=True, help="Mounted SD card root directory")
    p_first.add_argument("--firmware", default=str(DEFAULT_FIRMWARE), help="Luminol base UPD firmware path (default: out/S5___V29_DEVKIT_NET.bin)")
    p_first.add_argument("--fw-name", default="auto", help="8.3 filename on SD root (default: auto -> S5___V30.BIN)")
    p_first.add_argument("--net-firmware", action="store_true", help="Compatibility alias (auto-enabled for S5___V29_DEVKIT_NET.bin)")
    p_first.add_argument("--allow-partition", action="append", default=[], help="Pass --allow-partition <name> to Safe-Updater --strict (repeatable)")
    p_first.add_argument("--mod-bin", default=str(DEFAULT_MOD_BIN), help="Path to S5_DK.BIN")
    p_first.add_argument("--mods-dir", default=str(DEFAULT_MODS_DIR), help="Directory containing *.s5p plugins")
    p_first.add_argument("--enable-sfx", action="store_true", help="Enable sfx.s5p in MODS/LIST.TXT")
    p_first.add_argument("--enable-wfm", action="store_true", help="Enable wfm.s5p (Hardware Waveform & Vectorscope) in MODS/LIST.TXT")
    p_first.add_argument("--only-firmware", action="store_true", help="Stage only the base firmware UPD without S5_DK.BIN/MODS")

    p_sync = sub.add_parser("sync-mods", help="Hot-update S5_DK.BIN and MODS/*.s5p without touching KV/LUT/SFX/DCIM")
    p_sync.add_argument("--target", required=True, help="Mounted SD card root directory")
    p_sync.add_argument("--mod-bin", default=str(DEFAULT_MOD_BIN), help="Path to S5_DK.BIN")
    p_sync.add_argument("--mods-dir", default=str(DEFAULT_MODS_DIR), help="Directory containing *.s5p plugins")
    p_sync.add_argument("--update-list", action="store_true", help="Regenerate MODS/LIST.TXT (default: preserve existing)")
    p_sync.add_argument("--enable-sfx", action="store_true", help="Enable sfx.s5p (implies --update-list)")
    p_sync.add_argument("--enable-wfm", action="store_true", help="Enable wfm.s5p (implies --update-list)")

    p_res = sub.add_parser("make-rescue", help="Build Channel 4 emergency recovery SD card (MC801.upd)")
    p_res.add_argument("--official", required=True, help="Official stock Panasonic S5___V29.bin")
    p_res.add_argument("--target", required=True, help="Mounted SD card root directory")

    p_aud = sub.add_parser("audit", help="Audit an SD card for FAT32 8.3, CRC32, arena budget, MC801e.upd & logs")
    p_aud.add_argument("--target", required=True, help="Mounted SD card root directory")

    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    if args.cmd == "stage-first-flash":
        return cmd_stage_first_flash(args)
    if args.cmd == "sync-mods":
        return cmd_sync_mods(args)
    if args.cmd == "make-rescue":
        return cmd_make_rescue(args)
    if args.cmd == "audit":
        return cmd_audit(args)
    ap.error(f"Unknown command: {args.cmd}")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
