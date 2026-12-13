#!/usr/bin/env python3
"""Shared QEMU discovery, QMP control, and pvc03v flash-cache helpers.

Single source of truth used by both:
  - L2 Fast HLE suites (`tools/verify_qemu.py`, `tools/test_*_qemu.py`)
  - L3 Full-Chain `pvc03v` tools (`tools/test_pvc03v_fullchain.py`, `qemu/keys.py`, `qemu/screen.py`)
  - Build/preflight orchestration (`tools/build_devkit.py`, `tools/doctor.py`, `tools/run_qemu_suite.py`)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
QEMU_DIR = DEVKIT_ROOT / "qemu"


def _exe(name: str) -> str:
    return f"{name}.exe" if os.name == "nt" else name


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_default_qemu() -> Path | None:
    """Discover qemu-system-arm: S5_QEMU/QEMU_ARM -> local qemu/build -> PATH -> common dirs."""
    for env_key in ("S5_QEMU", "QEMU_ARM"):
        v = os.environ.get(env_key)
        if v and Path(v).is_file():
            return Path(v)
    exe = _exe("qemu-system-arm")
    local_built = QEMU_DIR / "build" / exe
    if local_built.is_file():
        return local_built
    found = shutil.which("qemu-system-arm")
    if found:
        return Path(found).resolve()
    candidates = [Path.home() / "Tools" / "qemu" / exe]
    if os.name == "nt":
        for prog_dir in (os.environ.get("ProgramFiles"), os.environ.get("ProgramFiles(x86)")):
            if prog_dir:
                candidates.append(Path(prog_dir) / "qemu" / "qemu-system-arm.exe")
    for c in candidates:
        if c.is_file():
            return c
    return None


def resolve_qemu_bin(override: Path | None = None) -> Path:
    """Resolve qemu-system-arm or exit with actionable setup guidance."""
    cand = override if override is not None else find_default_qemu()
    if cand is None or not cand.is_file():
        raise SystemExit(
            f"qemu-system-arm binary not found: {cand}\n"
            f"Install QEMU ARM and add it to PATH, build ./qemu/build_qemu.sh, "
            f"set S5_QEMU, or pass --qemu <path>."
        )
    return cand


def qemu_capabilities(qemu_bin: Path) -> dict[str, Any]:
    """Probe QEMU version string and whether `-M pvc03v` is compiled in."""
    ver = ""
    has_pvc03v = False
    try:
        rv = subprocess.run([str(qemu_bin), "-version"], capture_output=True, text=True, timeout=5)
        if rv.returncode == 0:
            lines = (rv.stdout or rv.stderr).strip().splitlines()
            ver = lines[0] if lines else ""
    except (OSError, subprocess.SubprocessError):
        pass
    try:
        rm = subprocess.run([str(qemu_bin), "-M", "help"], capture_output=True, text=True, timeout=5)
        has_pvc03v = rm.returncode == 0 and "pvc03v" in rm.stdout
    except (OSError, subprocess.SubprocessError):
        pass
    return {
        "path": str(qemu_bin),
        "version": ver,
        "has_pvc03v": has_pvc03v,
        "tiers": "L2(-M none) + L3(-M pvc03v)" if has_pvc03v else "L2(-M none) only",
    }


def default_firmware_path() -> Path:
    """Resolve the default firmware image (preferring unified out/S5___V29_DEVKIT_NET.bin,
    falling back to internal build/S5___V29_DEVKIT_BASE.bin or legacy out/S5___V29_DEVKIT_BASE.bin)."""
    candidates = (
        DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_NET.bin",
        DEVKIT_ROOT / "build" / "S5___V29_DEVKIT_BASE.bin",
        DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_BASE.bin",
    )
    for p in candidates:
        if p.is_file():
            return p
    return candidates[0]


def add_common_qemu_args(ap: argparse.ArgumentParser) -> argparse.ArgumentParser:
    ap.add_argument("--firmware", type=Path, default=default_firmware_path())
    ap.add_argument("--mod-bin", type=Path, default=DEVKIT_ROOT / "out" / "S5_DK.BIN")
    ap.add_argument("--mods-dir", type=Path, default=DEVKIT_ROOT / "out" / "mods")
    ap.add_argument("--mod-manifest", type=Path, default=DEVKIT_ROOT / "build" / "mod_manifest.json")
    ap.add_argument(
        "--qemu", type=Path, default=None,
        help="Path to qemu-system-arm binary (default: auto-detect S5_QEMU / qemu/build / PATH)",
    )
    return ap


def pick_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def pick_port_pair() -> tuple[int, int]:
    """Bind two distinct ephemeral TCP ports simultaneously to eliminate qp == gp races."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s1, \
         socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s2:
        s1.bind(("127.0.0.1", 0))
        s2.bind(("127.0.0.1", 0))
        return s1.getsockname()[1], s2.getsockname()[1]


class QmpUnixClient:
    """Minimal, dependency-free QMP client over a UNIX domain socket for pvc03v."""

    def __init__(self, sock_path: Path | str, connect_timeout: float = 15.0, io_timeout: float = 5.0):
        self.sock_path = Path(sock_path)
        self.connect_timeout = connect_timeout
        self.io_timeout = io_timeout
        self.sock: socket.socket | None = None
        self.fp = None

    def connect(self) -> "QmpUnixClient":
        dl = time.monotonic() + self.connect_timeout
        while True:
            if self.sock_path.exists():
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(self.io_timeout)
                try:
                    s.connect(str(self.sock_path))
                    self.sock = s
                    break
                except OSError:
                    s.close()
            if time.monotonic() >= dl:
                raise TimeoutError(f"Timeout waiting for QMP socket {self.sock_path}")
            time.sleep(0.1)

        self.fp = self.sock.makefile("rwb", buffering=0)
        self._read_msg()  # greeting
        self.cmd({"execute": "qmp_capabilities"})
        return self

    def __enter__(self) -> "QmpUnixClient":
        return self.connect()

    def __exit__(self, *_: Any) -> None:
        self.close()

    def close(self) -> None:
        if self.fp is not None:
            try:
                self.fp.close()
            except OSError:
                pass
            self.fp = None
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def _read_msg(self) -> dict[str, Any]:
        assert self.fp is not None
        while True:
            line = self.fp.readline()
            if not line:
                raise RuntimeError("QMP socket closed unexpectedly")
            try:
                obj = json.loads(line.decode("utf-8", errors="replace"))
            except json.JSONDecodeError:
                continue
            if "event" in obj:
                continue
            return obj

    def cmd(self, payload: dict[str, Any]) -> dict[str, Any]:
        assert self.fp is not None
        self.fp.write(json.dumps(payload).encode("utf-8") + b"\n")
        resp = self._read_msg()
        if "error" in resp:
            raise RuntimeError(f"QMP command {payload.get('execute')} failed: {resp['error']}")
        return resp

    def send_keys(self, qcodes: list[str], hold_s: float = 0.65, settle_s: float = 0.0) -> None:
        def ev(down: bool) -> dict[str, Any]:
            return {
                "execute": "input-send-event",
                "arguments": {
                    "events": [
                        {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": q}}}
                        for q in qcodes
                    ]
                },
            }
        self.cmd(ev(True))
        time.sleep(max(hold_s, 0.001))
        self.cmd(ev(False))
        if settle_s > 0.0:
            time.sleep(settle_s)

    def screendump_ppm(self, ppm_path: Path) -> Path:
        if ppm_path.exists():
            ppm_path.unlink()
        self.cmd({"execute": "screendump", "arguments": {"filename": str(ppm_path), "format": "ppm"}})
        for _ in range(30):
            if ppm_path.is_file() and ppm_path.stat().st_size > 64:
                return ppm_path
            time.sleep(0.05)
        raise RuntimeError(f"QMP screendump did not produce {ppm_path}")

    def read_phys_u32(self, phys_addr: int) -> int:
        """Read one little-endian 32-bit physical memory word via QMP HMP `xp /1wx`."""
        resp = self.cmd({
            "execute": "human-monitor-command",
            "arguments": {"command-line": f"xp /1wx 0x{phys_addr:08x}"},
        })
        txt = str(resp.get("return", ""))
        m = re.search(r":\s*0x([0-9a-fA-F]+)", txt)
        if not m:
            raise RuntimeError(f"Unexpected xp response for 0x{phys_addr:08X}: {txt!r}")
        return int(m.group(1), 16)


def ensure_pvc03v_flash(
    upd_path: Path,
    cache_dir: Path | None = None,
    quiet: bool = False,
) -> dict[str, Any]:
    """Return cached (or freshly synthesized) 132 MiB pvc03v flash + loader1 + program.

    Uses the input UPD's SHA-256 so repeated L3 runs skip unpacking all 48 partitions
    and rewriting 138 MB unless the UPD firmware actually changed.
    """
    if cache_dir is None:
        cache_dir = DEVKIT_ROOT / "build" / "pvc03v"
    flash_path = cache_dir / "flash_full.bin"
    loader1_path = cache_dir / "00_loader1.bin"
    program_path = cache_dir / "03_program.bin"
    stamp_path = cache_dir / ".upd_sha256"

    upd_sha = sha256_file(upd_path)
    if (
        stamp_path.is_file()
        and flash_path.is_file()
        and loader1_path.is_file()
        and program_path.is_file()
        and stamp_path.read_text(encoding="utf-8").strip() == upd_sha
    ):
        return {
            "cached": True,
            "upd_sha256": upd_sha,
            "flash_path": flash_path,
            "loader1": loader1_path,
            "program": program_path,
        }

    if str(QEMU_DIR) not in sys.path:
        sys.path.insert(0, str(QEMU_DIR))
    import mk_flash_from_upd  # noqa: E402

    mk_flash_from_upd.build_flash_from_upd(upd_path, flash_path, export_dir=cache_dir, quiet=quiet)
    stamp_path.write_text(upd_sha + "\n", encoding="utf-8")
    return {
        "cached": False,
        "upd_sha256": upd_sha,
        "flash_path": flash_path,
        "loader1": loader1_path,
        "program": program_path,
    }
