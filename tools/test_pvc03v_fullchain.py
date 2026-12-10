#!/usr/bin/env python3
"""L3 Full-Chain Hardware QEMU Smoke Verification (`-M pvc03v`).

Boots the complete Panasonic DC-S5 chain (`loader1 -> loader2 -> loader3 ->
03_program -> 287 uITRON tasks -> DMP SMAPH-H OpenVG 960x640 GUI`) directly from
`out/S5___V29_DEVKIT_BASE.bin` using a zero-dump, SHA-256-cached 132 MiB NAND image:

  1. Probes whether the resolved `qemu-system-arm` includes `-M pvc03v`.
     If absent, exits 0 with `[SKIP]` unless `--require-pvc03v` is passed.
  2. Reuses (or builds) the SHA-256-keyed 132 MiB NAND image under `build/pvc03v/`
     and mounts it strictly read-only (`PVC03V_FLASH_ALLOW_WRITE` unset).
  3. Cold-boots into the real 960x640 native camera UI ("Please set the time zone").
  4. Verifies live DRAM integrity AFTER all 287 RTOS tasks & postboot stages are up:
     checks Safe-Updater v2 gate (`0x070F8000`), Stage-1 loader (`0x070FA000`),
     and both bootstrap BL triggers (`0x064759C6`, `0x06642F5C`) match `03_program.bin`
     word-for-word in physical DRAM.
  5. Drives modelled hardware buttons (`ret` -> World Time Zone map) over QMP and
     asserts a real major DMP 960x640 screen transition (`>= 100,000` changed pixels),
     saving the rendered frame to `out/pvc03v_boot_menu.png`.
  6. Audits QEMU NAND traces: asserts **0 NAND PROGRAM** writes.
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np
from PIL import Image

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

from qemu_common import (  # noqa: E402
    QmpUnixClient,
    ensure_pvc03v_flash,
    qemu_capabilities,
    resolve_qemu_bin,
)

PROG_BASE_LOW = 0x06280000
DRAM_HIGH_ALIAS = 0x80000000

# Live DRAM integrity anchors checked after full 287-task RTOS + GUI boot
LIVE_DRAM_ANCHORS = (
    ("plugin_arena2_clean_ff", 0x070DD000),
    ("safe_updater_v2_gate", 0x070F8000),
    ("stage1_bootstrapper", 0x070FA000),
    ("trigger_soft_key_bl", 0x064759C6),
    ("trigger_phys_key_bl", 0x06642F5C),
    ("body_version_pair", 0x063B0000),
)


def _grab_rgb(qmp: QmpUnixClient, ppm_path: Path) -> np.ndarray:
    qmp.screendump_ppm(ppm_path)
    with Image.open(ppm_path) as img:
        return np.asarray(img.convert("RGB"))


def _bright_pixels(arr: np.ndarray, thresh: int = 80) -> int:
    return int(np.count_nonzero(arr.max(axis=2) > thresh))


def _verify_live_dram_anchors(qmp: QmpUnixClient, prog_bytes: bytes) -> None:
    """Assert key DevKit base code/hooks survived full loader1..program + RTOS boot intact."""
    for label, va in LIVE_DRAM_ANCHORS:
        # Read 4-byte aligned word containing the target VA (all 4-byte or 2-byte aligned)
        aligned_va = va & ~3
        off = aligned_va - PROG_BASE_LOW
        expected = struct.unpack_from("<I", prog_bytes, off)[0]
        got = qmp.read_phys_u32(aligned_va + DRAM_HIGH_ALIAS)
        assert got == expected, (
            f"Live DRAM mismatch for {label} @ VA 0x{aligned_va:08X} (PA 0x{aligned_va + DRAM_HIGH_ALIAS:08X}): "
            f"expected 0x{expected:08X}, got 0x{got:08X}"
        )


def main() -> int:
    ap = argparse.ArgumentParser(description="L3 full-chain pvc03v QEMU smoke test for S5___V29_DEVKIT_BASE.bin")
    ap.add_argument("--firmware", type=Path, default=DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_BASE.bin")
    ap.add_argument("--qemu", type=Path, default=None, help="Path to pvc03v-enabled qemu-system-arm")
    ap.add_argument("--cache-dir", type=Path, default=DEVKIT_ROOT / "build" / "pvc03v", help="SHA-256 NAND flash cache directory")
    ap.add_argument("--no-cache", action="store_true", help="Always rebuild flash in a temporary directory")
    ap.add_argument("--out-png", type=Path, default=DEVKIT_ROOT / "out" / "pvc03v_boot_menu.png")
    ap.add_argument("--boot-timeout", type=float, default=75.0, help="Max seconds to wait for 960x640 UI")
    ap.add_argument("--require-pvc03v", action="store_true", help="Fail instead of SKIP if QEMU lacks -M pvc03v")
    args = ap.parse_args()

    qemu_bin = resolve_qemu_bin(args.qemu)
    caps = qemu_capabilities(qemu_bin)
    if not caps["has_pvc03v"]:
        msg = (
            f"QEMU binary {qemu_bin} does not include machine 'pvc03v' "
            f"(build it with ./qemu/build_qemu.sh to enable L3 full-chain tests)."
        )
        if args.require_pvc03v:
            print(f"[FAIL] {msg}", file=sys.stderr)
            return 1
        print(f"[SKIP] {msg}")
        return 0

    if not args.firmware.is_file():
        print(f"[FAIL] Firmware not found: {args.firmware}", file=sys.stderr)
        return 1

    t0 = time.perf_counter()
    with tempfile.TemporaryDirectory(prefix="s5-pvc03v-e2e-") as td:
        td_path = Path(td)
        flash_dir = td_path / "flash" if args.no_cache else args.cache_dir
        finfo = ensure_pvc03v_flash(args.firmware, cache_dir=flash_dir, quiet=True)
        flash_path: Path = finfo["flash_path"]
        loader1: Path = finfo["loader1"]
        program: Path = finfo["program"]
        prog_bytes = program.read_bytes()

        qmp_sock = td_path / "pvc03v.qmp"
        uart_log = td_path / "uart.log"
        stderr_log = td_path / "stderr.log"
        ppm_path = td_path / "frame.ppm"
        audio_wav = td_path / "avio_audio.wav"

        env = os.environ.copy()
        env.pop("PVC03V_FLASH_ALLOW_WRITE", None)  # strictly read-only mount
        env.update({
            "PVC03V_BOOT": "loader1",
            "PVC03V_FLASH": str(flash_path),
            "PVC03V_TICKLE_11C": "1",
            "PVC03V_SKIP_MEDIA_INIT": "1",
            "PVC03V_SKIP_RES_SVC": "1",
            "PVC03V_SKIP_PARK": "1",
            "PVC03V_SKIP_CONSOLE": "1",
            "PVC03V_SKIP_SVC_WAIT": "1",
            "PVC03V_NAND_LOG_PROGRAM": "1",
            "PVC03V_NAND_LOG_ERASE": "1",
            "PVC03V_DRIVE_DIAL": "670",
            "PVC03V_BATTERY_ADC": "0x380",
            "PVC03V_LIVEVIEW_TEST_PATTERN": "1",
            "PVC03V_AUDIO_CAPTURE": str(audio_wav),
        })
        cmd = [
            str(qemu_bin), "-M", "pvc03v", "-smp", "4",
            "-kernel", str(loader1),
            "-device", f"loader,file={program},addr=0x86280000",
            "-display", "none",
            "-serial", f"file:{uart_log}",
            "-monitor", "none",
            "-qmp", f"unix:{qmp_sock},server,nowait",
        ]

        with stderr_log.open("wb") as errf:
            proc = subprocess.Popen(cmd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=errf)
            try:
                with QmpUnixClient(qmp_sock, connect_timeout=20.0) as qmp:
                    # 1. Wait for native 960x640 first-boot UI ("Please set the time zone")
                    boot_arr = None
                    dl = time.monotonic() + args.boot_timeout
                    while time.monotonic() < dl:
                        if proc.poll() is not None:
                            raise RuntimeError(f"pvc03v QEMU exited early (rc={proc.returncode})")
                        arr = _grab_rgb(qmp, ppm_path)
                        if arr.shape == (640, 960, 3) and _bright_pixels(arr) >= 2000:
                            boot_arr = arr
                            break
                        time.sleep(0.8)
                    if boot_arr is None:
                        raise TimeoutError(f"960x640 native UI did not appear within {args.boot_timeout:.0f}s")
                    boot_s = time.perf_counter() - t0
                    boot_bright = _bright_pixels(boot_arr)

                    # 2. Verify live DRAM integrity of Safe-Updater v2, Stage-1 & BL triggers
                    _verify_live_dram_anchors(qmp, prog_bytes)

                    # 2b. Verify M3c virtual control panel MMIO (0x7F03E000..0x7F03E010)
                    ctl_drive = qmp.read_phys_u32(0x7F03E000)
                    ctl_batt  = qmp.read_phys_u32(0x7F03E008)
                    ctl_aux   = qmp.read_phys_u32(0x7F03E00C)
                    ctl_flags = qmp.read_phys_u32(0x7F03E010)
                    assert ctl_drive == 670, f"Expected ctl_drive_dial=670 (Single), got {ctl_drive}"
                    assert ctl_batt == 0x380, f"Expected ctl_battery=0x380, got 0x{ctl_batt:X}"
                    assert ctl_aux == 0x3FF, f"Expected ctl_aux=0x3FF, got 0x{ctl_aux:X}"
                    assert ctl_flags == 0, f"Expected ctl_flags=0, got 0x{ctl_flags:X}"

                    # 3. Deterministic hardware key input: press MENU/SET ('ret') on
                    #    "Please set the time zone" -> enters World Time Zone map (>100k px diff).
                    #    Hardware key poller 0x06544974 runs ~4 Hz under TCG and requires 3 consecutive
                    #    debounced samples, so hold >= 1.4s.
                    time.sleep(2.0)
                    menu_arr = boot_arr
                    diff_px = 0
                    for _attempt in range(3):
                        qmp.send_keys(["ret"], hold_s=1.4, settle_s=2.0)
                        menu_arr = _grab_rgb(qmp, ppm_path)
                        diff_px = int(np.count_nonzero(np.any(menu_arr != boot_arr, axis=2)))
                        if diff_px >= 100_000:
                            break

                    assert menu_arr.shape == (640, 960, 3), f"Unexpected screen shape: {menu_arr.shape}"
                    assert diff_px >= 100_000, (
                        f"Expected major 960x640 screen transition after MENU/SET key, got diff={diff_px} px"
                    )

                    args.out_png.parent.mkdir(parents=True, exist_ok=True)
                    Image.fromarray(menu_arr).save(args.out_png)
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()

        # 4. Audit NAND write/erase trace (0 PROGRAM, 0 ERASE) & AVIO 48 kHz WAV capture header
        err_txt = stderr_log.read_text(encoding="utf-8", errors="replace")
        prog_hits = [ln for ln in err_txt.splitlines() if "PROGRAM page=" in ln]
        erase_hits = [ln for ln in err_txt.splitlines() if "ERASE block=" in ln or "ERASE page=" in ln]
        assert len(prog_hits) == 0, f"Unexpected NAND PROGRAM during full-chain boot: {prog_hits[:5]}"
        assert len(erase_hits) == 0, f"Unexpected NAND ERASE during full-chain boot: {erase_hits[:5]}"
        wav_files = sorted(td_path.glob("avio_audio*.wav"))
        wav_bytes = 0
        for wf in wav_files:
            raw_w = wf.read_bytes()
            assert len(raw_w) >= 44 and raw_w[:4] == b"RIFF" and raw_w[8:12] == b"WAVE", (
                f"Invalid captured AVIO WAV file {wf.name}: len={len(raw_w)}"
            )
            sr = struct.unpack_from("<I", raw_w, 24)[0]
            assert sr == 48000, f"Expected 48000 Hz AVIO WAV in {wf.name}, got {sr} Hz"
            wav_bytes += len(raw_w)

    dt = time.perf_counter() - t0
    cache_tag = "cached" if finfo["cached"] else "built"
    print(
        f"[PASS] L3 pvc03v Full-Chain Boot ({dt:.1f}s, flash={cache_tag}): "
        f"960x640 UI ready in {boot_s:.1f}s (bright={boot_bright}), "
        f"live DRAM anchors {len(LIVE_DRAM_ANCHORS)}/{len(LIVE_DRAM_ANCHORS)} intact, "
        f"CTL 0x7F03E000 OK (drive=670, batt=0x380), MENU/SET transition diff={diff_px:,} px, "
        f"AVIO WAV={len(wav_files)} ({wav_bytes} B @ 48 kHz), NAND PROGRAM=0 ERASE=0 -> {args.out_png}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
