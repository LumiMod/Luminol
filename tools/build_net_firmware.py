#!/usr/bin/env python3
"""Build & Strictly Verify S5___V29_DEVKIT_NET.bin ([3]program + [30]rootfs1 s5ldr + hostapd_sae).

CPU3 Stage-1 packaging pipeline (v4):
  1. Compiles `linux/s5ldr.c` (zero-glibc static ARMv7 ELF, e_flags=0x05000200, <= 16 KiB).
     Also exports `compile_s5netd()` and `compile_s5_sae_ko()` for `build_devkit.py`
     to pack into `out/S5_DK.BIN`'s trailing `S5BD` container.
  2. Resolves & verifies static soft-float ARMv7 `hostapd_sae` (required by default for
     Android LUMIX Lab WPA3-SAE & 5 GHz VHT80 AP; opt-out only via `--no-hostapd-sae`).
  3. Unpacks `[30] rootfs1` (3,145,728 B LZO SquashFS 4.0) from internal `build/S5___V29_DEVKIT_BASE.bin`.
  4. Uses root `unsquashfs` + `mksquashfs -comp lzo -b 131072 -noI -no-xattrs` to preserve
     100% of original `/dev/*` character/block nodes, symlinks, and permissions while adding +3 files:
       - /usr/pvc/bin/s5ldr       (0755 root:root)
       - /etc/init.d/S99-s5ldr    (0755 root:root)
       - /usr/pvc/bin/hostapd_sae (0755 root:root, unless --no-hostapd-sae)
  5. Audits SquashFS 4.0 LZO superblock + `unsquashfs -ll` diff between stock & modified rootfs1:
       - Rejects CR (0x0D) and asserts 0 deleted/mutated files, symlinks, or `/dev/*` nodes
       - Asserts exact added file list and mandatory CPU3 boot nodes (`/dev/console`, `/dev/icc1..3`,
         `/dev/icsm`, `/dev/mem`, `/dev/wmtWifi`, `/sbin/init`, `/bin/sh`, `rcS`, `nwa`)
       - Asserts SquashFS size <= 3,145,728 - 4096 B, pads with 0xFF and atomically publishes
  6. Packs `out/S5___V29_DEVKIT_NET.bin` via `pack_from_safe_updater.mjs --rootfs1` which
     mandatorily passes `safe-updater/tools/verify_s5_v29_flash_safety.mjs --strict --allow-partition rootfs1`.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shlex
import struct
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
from build_devkit import find_default_arm_bin, resolve_arm_tool  # noqa: E402

ROOTFS1_EXACT_SIZE = 3 * 1024 * 1024  # 3,145,728 B (0x300000)
S5LDR_MAX_SIZE = 16384
DEFAULT_HOSTAPD_CACHE = DEVKIT_ROOT / "build" / "hostapd_sae"
STOCK_ROOTFS1_SHA256 = "4a41552e007d5048e32c542899324935c762ae8583b818712cb78b028ba49bf0"


def win_to_wsl_path(p: Path) -> str:
    s = str(p.resolve())
    if len(s) >= 2 and s[1] == ":":
        drv = s[0].lower()
        rest = s[2:].replace("\\", "/")
        return f"/mnt/{drv}{rest}"
    return s.replace("\\", "/")


def _require(cond: bool, msg: str) -> None:
    """Safety gate that CANNOT be stripped by `python3 -O` / `PYTHONOPTIMIZE=1`."""
    if not cond:
        raise RuntimeError(msg)


def _verify_arm_static_elf(raw: bytes, label: str, max_size: int | None = None) -> int:
    """Verify strict ELF32 LE static ARMv7 soft-float executable (0 PT_DYNAMIC/PT_INTERP)."""
    _require(len(raw) >= 52 and raw[:4] == b"\x7fELF", f"{label} is not an ELF!")
    _require(
        raw[4] == 1 and raw[5] == 1,
        f"{label} must be ELF32 little-endian (class={raw[4]}, data={raw[5]})",
    )
    e_type, e_machine = struct.unpack_from("<HH", raw, 16)
    e_phoff = struct.unpack_from("<I", raw, 28)[0]
    e_flags = struct.unpack_from("<I", raw, 36)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", raw, 42)
    _require(e_type == 2, f"{label} must be static ET_EXEC (got e_type={e_type})")
    _require(e_machine == 40, f"{label} must be ARM EM_ARM=40 (got e_machine={e_machine})")
    _require(e_flags == 0x05000200, f"Unexpected {label} e_flags=0x{e_flags:08X} (expected 0x05000200)")
    _require(
        e_phentsize >= 32 and e_phnum > 0 and e_phoff + e_phentsize * e_phnum <= len(raw),
        f"{label} has invalid ELF program headers (phoff={e_phoff}, phentsize={e_phentsize}, phnum={e_phnum})",
    )
    for i in range(e_phnum):
        p_type = struct.unpack_from("<I", raw, e_phoff + i * e_phentsize)[0]
        _require(
            p_type not in (2, 3),
            f"{label} is dynamically linked (found PT_DYNAMIC/PT_INTERP p_type={p_type})!",
        )
    if max_size is not None:
        _require(len(raw) <= max_size, f"{label} size {len(raw)} B exceeds limit {max_size} B!")
    return e_flags


def _compile_nolibc_arm_elf(
    arm_bin: Path | None,
    src: Path,
    out_elf: Path,
    label: str,
    max_size: int | None = None,
) -> bytes:
    gcc = resolve_arm_tool(arm_bin, "arm-none-eabi-gcc")
    strip = resolve_arm_tool(arm_bin, "arm-none-eabi-strip")
    out_elf.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        gcc,
        "-mcpu=cortex-a7+nofp", "-marm", "-mfloat-abi=soft",
        "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
        "-Os", "-Wall", "-Wextra", "-Werror",
        "-I", str(DEVKIT_ROOT / "sdk" / "include"),
        "-nostdlib", "-static",
        "-Wl,-e,_start",
        "-Wl,-Ttext=0x00010000",
        "-Wl,--gc-sections",
        "-Wl,--build-id=none",
        "-Wl,-z,max-page-size=0x1000",
        "-Wl,--no-warn-rwx-segments",
        str(src), "-o", str(out_elf),
    ]
    subprocess.run(cmd, check=True)
    subprocess.run([strip, str(out_elf)], check=True)
    raw = out_elf.read_bytes()
    e_flags = _verify_arm_static_elf(raw, label, max_size=max_size)
    print(f"[PASS] Compiled static zero-glibc ARMv7 Linux {label}: {len(raw)} B (e_flags=0x{e_flags:08X}, 0 PT_DYNAMIC/PT_INTERP)")
    return raw


def compile_s5ldr(arm_bin: Path | None, out_elf: Path) -> bytes:
    return _compile_nolibc_arm_elf(
        arm_bin,
        DEVKIT_ROOT / "linux" / "s5ldr.c",
        out_elf,
        "s5ldr",
        max_size=S5LDR_MAX_SIZE,
    )


def compile_s5netd(arm_bin: Path | None, out_elf: Path) -> bytes:
    return _compile_nolibc_arm_elf(
        arm_bin,
        DEVKIT_ROOT / "linux" / "s5netd.c",
        out_elf,
        "s5netd",
    )


def compile_s5_sae_ko(arm_bin: Path | None, out_ko: Path) -> bytes:
    gcc = resolve_arm_tool(arm_bin, "arm-none-eabi-gcc")
    nm = resolve_arm_tool(arm_bin, "arm-none-eabi-nm")
    src = DEVKIT_ROOT / "linux" / "s5_sae.c"
    out_ko.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        gcc,
        "-march=armv7-a", "-marm", "-mfloat-abi=soft",
        "-fno-pic", "-fno-stack-protector", "-fno-common",
        "-ffreestanding", "-mword-relocations",
        "-Os", "-Wall", "-Wextra", "-Werror",
        "-c", str(src), "-o", str(out_ko),
    ]
    subprocess.run(cmd, check=True)
    raw = out_ko.read_bytes()
    _require(raw[:4] == b"\x7fELF", "s5_sae.ko not an ELF!")
    _require(b"vermagic=3.18.18 SMP mod_unload ARMv7 \x00" in raw, "s5_sae.ko missing exact Linux 3.18.18 vermagic!")
    _require(b"license=GPL\x00" in raw, "s5_sae.ko missing license=GPL!")
    undef = sorted(
        line.split()[-1]
        for line in subprocess.check_output([nm, "-u", str(out_ko)], text=True).splitlines()
        if line.strip()
    )
    _require(undef == ["kallsyms_lookup_name", "printk"], f"Unexpected s5_sae.ko imports: {undef}")
    print(f"[PASS] Compiled Linux 3.18.18 WPA3-SAE companion module s5_sae.ko: {len(raw)} B (imports={undef})")
    return raw


def download_hostapd_sae(url: str, dst: Path, expected_sha256: str | None) -> Path:
    if not expected_sha256 or len(expected_sha256.strip()) != 64:
        raise RuntimeError(
            "Refusing unverified remote download of hostapd_sae: "
            "pass a 64-hex --hostapd-sae-sha256 <SHA256> (or set S5_HOSTAPD_SAE_SHA256)."
        )
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_suffix(".tmp")
    print(f"[INFO] Downloading hostapd_sae from {url} -> {dst} ...")
    req = urllib.request.Request(url, headers={"User-Agent": "Luminol-build_net_firmware/1.0"})
    with urllib.request.urlopen(req, timeout=60) as resp:
        data = resp.read()
    got_sha = hashlib.sha256(data).hexdigest()
    want = expected_sha256.strip().lower()
    _require(got_sha == want, f"hostapd_sae SHA-256 mismatch: got {got_sha}, expected {want}")
    tmp.write_bytes(data)
    os.chmod(tmp, 0o755)
    tmp.replace(dst)
    print(f"[PASS] Downloaded hostapd_sae ({len(data):,} B, SHA-256={got_sha})")
    return dst


def resolve_hostapd_sae(
    cli_path: Path | None,
    cli_url: str | None,
    cli_sha256: str | None,
    no_hostapd_sae: bool,
) -> Path | None:
    if no_hostapd_sae:
        print(
            "[WARN] --no-hostapd-sae explicitly set: omitting /usr/pvc/bin/hostapd_sae (+2 files).\n"
            "       Android LUMIX Lab WPA3-SAE and 5 GHz VHT80 AP will NOT work on this image!"
        )
        return None
    if cli_path is not None:
        _require(cli_path.is_file(), f"Specified --hostapd-sae not found: {cli_path}")
        return cli_path
    env_path = os.environ.get("S5_HOSTAPD_SAE", "").strip()
    if env_path:
        p = Path(env_path)
        _require(p.is_file(), f"S5_HOSTAPD_SAE not found: {p}")
        return p
    if DEFAULT_HOSTAPD_CACHE.is_file():
        return DEFAULT_HOSTAPD_CACHE
    url = (cli_url or os.environ.get("S5_HOSTAPD_SAE_URL", "")).strip()
    sha = (cli_sha256 or os.environ.get("S5_HOSTAPD_SAE_SHA256", "")).strip() or None
    if url:
        return download_hostapd_sae(url, DEFAULT_HOSTAPD_CACHE, sha)
    raise RuntimeError(
        "ABORT: Required static hostapd_sae binary not found (needed for Android LUMIX Lab WPA3-SAE & 5 GHz VHT80 AP).\n"
        "  Provide it via one of:\n"
        "    1) bash linux/build_hostapd_sae.sh  (builds build/hostapd_sae reproducibly from upstream source)\n"
        "    2) --hostapd-sae <path>             (or env S5_HOSTAPD_SAE)\n"
        "    3) --hostapd-sae-url <URL> --hostapd-sae-sha256 <SHA256>\n"
        "  To build a dev-only WPA2-only image without hostapd_sae, explicitly pass --no-hostapd-sae."
    )


def verify_hostapd_sae(bin_path: Path) -> None:
    _require(bin_path.is_file(), f"Missing static hostapd_sae at {bin_path}")
    raw = bin_path.read_bytes()
    e_flags = _verify_arm_static_elf(raw, "hostapd_sae")
    print(f"[PASS] Verified static soft-float ARMv7 hostapd_sae: {len(raw):,} B (e_flags=0x{e_flags:08X})")


def parse_unsquashfs_ll(txt: str) -> dict[str, str]:
    """Map path -> 'mode owner [size] type/dev/link' (strictly preserves file/symlink sizes & rejects CR!)."""
    out: dict[str, str] = {}
    for line in txt.split("\n"):
        if "\r" in line:
            raise RuntimeError(f"ABORT: CR (0x0D) detected in SquashFS listing line (Issue #147 CRLF hazard): {line!r}")
        if not line or line.startswith("Parallel") or line.startswith("squashfs-root"):
            continue
        parts = line.split()
        if len(parts) < 6:
            continue
        mode = parts[0]
        owner = parts[1]
        # Character / block device nodes have 'major, minor' instead of size
        if mode[0] in ("c", "b"):
            if len(parts) < 7:
                continue
            dev = f"{parts[2]}{parts[3]}"
            path = parts[6]
            out[path] = f"{mode} {owner} {dev}"
        elif mode[0] == "d":
            path = parts[5]
            out[path] = f"{mode} {owner}"
        else:
            # Preserve exact byte size (parts[2]) for regular files and symlink target lengths!
            size_tok = parts[2]
            path = parts[5]
            extra = " ".join(parts[6:]) if len(parts) > 6 else ""
            out[path] = f"{mode} {owner} {size_tok} {extra}".strip()
    return out


def verify_squashfs4_superblock(raw_sqfs: bytes) -> None:
    """Validate SquashFS 4.0 LE superblock for DC-S5 Linux 3.18.18 (LZO comp_id=3)."""
    _require(len(raw_sqfs) >= 96, f"Repacked rootfs1 too small for SquashFS superblock: {len(raw_sqfs)} B")
    magic, _inodes, _mkfs_t, _blk_sz, _frags, comp_id, _blk_log, _flags, _id_cnt, s_maj, s_min = struct.unpack_from(
        "<IIIIIHHHHHH", raw_sqfs, 0
    )
    bytes_used = struct.unpack_from("<Q", raw_sqfs, 40)[0]
    _require(magic == 0x73717368, f"Repacked rootfs1 bad SquashFS magic: 0x{magic:08X}")
    _require((s_maj, s_min) == (4, 0), f"Repacked rootfs1 bad SquashFS version: {s_maj}.{s_min} (expect 4.0)")
    _require(comp_id == 3, f"Repacked rootfs1 unsupported compression id={comp_id} (DC-S5 requires LZO=3)")
    _require(96 < bytes_used <= len(raw_sqfs), f"Repacked rootfs1 bad bytes_used={bytes_used} vs file={len(raw_sqfs)}")


def repack_rootfs1_wsl(
    stock_rfs1: Path,
    s5ldr_bin: Path,
    init_script: Path,
    hostapd_sae_bin: Path | None,
    out_rfs1: Path,
    distro: str,
) -> None:
    q_in   = shlex.quote(win_to_wsl_path(stock_rfs1))
    q_bin  = shlex.quote(win_to_wsl_path(s5ldr_bin))
    q_init = shlex.quote(win_to_wsl_path(init_script))
    hapd_install = ""
    if hostapd_sae_bin is not None:
        q_hapd = shlex.quote(win_to_wsl_path(hostapd_sae_bin))
        hapd_install = f'install -m 0755 -o 0 -g 0 {q_hapd} "$WORK/root/usr/pvc/bin/hostapd_sae"\n'

    with tempfile.TemporaryDirectory(prefix="s5-rfs1-audit-") as ad:
        before_p = Path(ad) / "before.txt"
        after_p  = Path(ad) / "after.txt"
        tmp_out  = out_rfs1.with_suffix(".bin.tmp")
        q_bef    = shlex.quote(win_to_wsl_path(before_p))
        q_aft    = shlex.quote(win_to_wsl_path(after_p))
        q_tmp    = shlex.quote(win_to_wsl_path(tmp_out))

        script = f"""set -euo pipefail
WORK=$(mktemp -d /tmp/s5-rfs1-XXXXXX)
case "$WORK" in /tmp/s5-rfs1-*) ;; *) echo "BAD WORK=$WORK" >&2; exit 99 ;; esac
trap 'rm -rf "$WORK"' EXIT
unsquashfs -ll {q_in} > "$WORK/before.txt"
unsquashfs -d "$WORK/root" {q_in} >/dev/null
install -m 0755 -o 0 -g 0 {q_bin} "$WORK/root/usr/pvc/bin/s5ldr"
{hapd_install}tr -d '\\r' < {q_init} > "$WORK/root/etc/init.d/S99-s5ldr"
chown 0:0 "$WORK/root/etc/init.d/S99-s5ldr"
chmod 0755 "$WORK/root/etc/init.d/S99-s5ldr"
mksquashfs "$WORK/root" "$WORK/new.sqfs" -comp lzo -b 131072 -noI -no-xattrs -noappend >/dev/null
unsquashfs -ll "$WORK/new.sqfs" > "$WORK/after.txt"
cp "$WORK/new.sqfs" {q_tmp}
cp "$WORK/before.txt" {q_bef}
cp "$WORK/after.txt" {q_aft}
"""
        try:
            if os.name == "nt":
                subprocess.run(["wsl", "-d", distro, "-u", "root", "--", "bash", "-s"], input=script.encode("utf-8"), check=True)
            else:
                if os.geteuid() == 0:
                    subprocess.run(["bash", "-s"], input=script.encode("utf-8"), check=True)
                else:
                    uid, gid = os.getuid(), os.getgid()
                    script_sudo = script + f"chown {uid}:{gid} {q_tmp} {q_bef} {q_aft}\n"
                    subprocess.run(["sudo", "bash", "-s"], input=script_sudo.encode("utf-8"), check=True)

            raw_sqfs = tmp_out.read_bytes()
            verify_squashfs4_superblock(raw_sqfs)
            _require(
                len(raw_sqfs) <= ROOTFS1_EXACT_SIZE - 4096,
                f"Repacked rootfs1 too large: {len(raw_sqfs)} > {ROOTFS1_EXACT_SIZE - 4096}",
            )

            before_map = parse_unsquashfs_ll(before_p.read_bytes().decode("utf-8", errors="replace"))
            after_map  = parse_unsquashfs_ll(after_p.read_bytes().decode("utf-8", errors="replace"))

            missing = sorted(set(before_map) - set(after_map))
            added   = sorted(set(after_map) - set(before_map))
            changed = sorted(k for k in (set(before_map) & set(after_map)) if before_map[k] != after_map[k])

            _require(not missing, f"ABORT: Repacked rootfs1 lost entries: {missing[:10]}")
            _require(not changed, f"ABORT: Repacked rootfs1 mutated existing entries (size/mode/symlink/dev): {changed[:10]}")
            expected_added = [
                "squashfs-root/etc/init.d/S99-s5ldr",
                "squashfs-root/usr/pvc/bin/s5ldr",
            ]
            if hostapd_sae_bin is not None:
                expected_added.append("squashfs-root/usr/pvc/bin/hostapd_sae")
                expected_added.sort()
            _require(added == expected_added, f"ABORT: Unexpected added entries: {added} (expected {expected_added})")

            # Verify critical boot binaries & device nodes (including icc1/console for nwa 0x500F handshake and icc2/icc3!)
            for dev in (
                "squashfs-root/dev/console",
                "squashfs-root/dev/icc1",
                "squashfs-root/dev/icc2",
                "squashfs-root/dev/icc3",
                "squashfs-root/dev/icsm",
                "squashfs-root/dev/mem",
                "squashfs-root/dev/wmtWifi",
            ):
                _require(dev in after_map and after_map[dev].startswith("c"), f"Missing char device node {dev}!")
            for req_boot in (
                "squashfs-root/sbin/init",
                "squashfs-root/bin/sh",
                "squashfs-root/etc/init.d/rcS",
                "squashfs-root/usr/pvc/bin/nwa",
            ):
                _require(req_boot in after_map, f"Missing critical CPU3 boot entry {req_boot}!")

            # Pad with 0xFF to exact 3,145,728 B and atomically publish only after ALL audits pass
            padded = raw_sqfs + b"\xff" * (ROOTFS1_EXACT_SIZE - len(raw_sqfs))
            tmp_out.write_bytes(padded)
            os.replace(tmp_out, out_rfs1)
        except Exception:
            try:
                tmp_out.unlink(missing_ok=True)
            except OSError:
                pass
            raise
    tag = "s5ldr + S99-s5ldr + hostapd_sae" if hostapd_sae_bin is not None else "s5ldr + S99-s5ldr (NO hostapd_sae)"
    print(
        f"[PASS] Repacked 30_rootfs1.bin (LZO SquashFS 4.0, Stage-1): "
        f"used={len(raw_sqfs):,}/{ROOTFS1_EXACT_SIZE:,} B (free={ROOTFS1_EXACT_SIZE - len(raw_sqfs):,} B), "
        f"+{len(expected_added)} files verified ({tag}), 0 existing entries/dev nodes/symlinks altered!"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Build Safe-Updater-verified S5___V29_DEVKIT_NET.bin with CPU3 Stage-1 s5ldr + hostapd_sae")
    ap.add_argument("--base", type=Path, default=None, help="Internal [3]program base UPD (default: build/S5___V29_DEVKIT_BASE.bin)")
    ap.add_argument("--out", type=Path, default=DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_NET.bin")
    ap.add_argument("--arm-bin", type=Path, default=find_default_arm_bin())
    ap.add_argument("--wsl-distro", default="Ubuntu-24.04")
    ap.add_argument("--version-bcd", default="0x0300")
    ap.add_argument("--hostapd-sae", type=Path, default=None, help="Path to static soft-float ARMv7 hostapd_sae binary (required by default)")
    ap.add_argument("--hostapd-sae-url", default=None, help="URL to auto-download hostapd_sae into build/hostapd_sae")
    ap.add_argument("--hostapd-sae-sha256", default=None, help="64-hex SHA-256 for downloaded hostapd_sae")
    ap.add_argument("--no-hostapd-sae", action="store_true", help="Explicitly omit hostapd_sae (dev-only; disables WPA3-SAE & 5GHz VHT80 AP)")
    args = ap.parse_args()

    if args.base is None:
        internal_base = DEVKIT_ROOT / "build" / "S5___V29_DEVKIT_BASE.bin"
        legacy_base = DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_BASE.bin"
        args.base = internal_base if internal_base.is_file() else (legacy_base if legacy_base.is_file() else internal_base)
    _require(args.base.is_file(), f"Internal base firmware not found: {args.base} (run build_devkit.py --official <S5___V29.bin> first)")

    build_dir = DEVKIT_ROOT / "build"
    build_dir.mkdir(parents=True, exist_ok=True)
    s5ldr_elf = build_dir / "s5ldr"

    compile_s5ldr(args.arm_bin, s5ldr_elf)
    hostapd_sae = resolve_hostapd_sae(args.hostapd_sae, args.hostapd_sae_url, args.hostapd_sae_sha256, args.no_hostapd_sae)
    if hostapd_sae is not None:
        verify_hostapd_sae(hostapd_sae)

    with tempfile.TemporaryDirectory(prefix="s5-net-fw-") as td:
        td_path = Path(td)
        unpacked = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.base), "--out-dir", str(unpacked), "--indices", "30",
        ], check=True)
        stock_rfs1 = unpacked / "30_rootfs1.bin"
        _require(stock_rfs1.is_file(), f"ABORT: Unpacked 30_rootfs1.bin missing at {stock_rfs1}")
        stock_sha = hashlib.sha256(stock_rfs1.read_bytes()).hexdigest()
        _require(
            stock_sha == STOCK_ROOTFS1_SHA256,
            f"ABORT: Stock 30_rootfs1.bin SHA-256 mismatch: {stock_sha} != {STOCK_ROOTFS1_SHA256} "
            f"(refusing to repack non-official V2.9 rootfs1!)",
        )
        new_rfs1 = build_dir / "30_rootfs1_net.bin"
        repack_rootfs1_wsl(
            stock_rfs1, s5ldr_elf, DEVKIT_ROOT / "linux" / "S99-s5ldr",
            hostapd_sae, new_rfs1, args.wsl_distro,
        )

        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--pack",
            "--base", str(args.base),
            "--rootfs1", str(new_rfs1),
            "--out", str(args.out),
            "--version-bcd", args.version_bcd,
        ], check=True)


if __name__ == "__main__":
    main()
