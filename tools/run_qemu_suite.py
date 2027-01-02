#!/usr/bin/env python3
"""Unified multi-tier QEMU test orchestrator with automatic failure forensics bundles.

Suites:
  L2 Fast HLE (-M none -cpu cortex-a7):
    - core     : tools/verify_qemu.py            (14 core/UI/KV/EGL/warm-reboot scenarios)
    - fdl_cjk  : tools/test_fdl_cjk_qemu.py      (12 FDL CJK auto-loader, CAS & sleep/wake tests)
    - vpatch   : tools/test_vpatch_qemu.py       (12 fused v_patch.s5p 6-guard/91MiB/rec-lock/SVPT tests)
    - lut17    : tools/test_lut17_qemu.py        (13 pixel-exact 17^3/33^3 LUT + DAG + DCCIMVAC tests)
    - hdrgm    : tools/test_hdrgm_qemu.py        (3 ABI v3 ISO 21496-1 Gain Map HDR lifecycle + 2-pass tests)
    - sfx      : tools/test_sfx_qemu.py          (6 28-slot WAV SFX + streaming tests)
    - flash    : tools/test_flash_qemu.py        (4 4-in-1 flash optimizer tests)
    - timelapse: tools/test_timelapse_qemu.py    (native still exposure and release timing)
    - shutoff  : tools/test_shutoff_qemu.py      (6 power-off shutter curtain close tests)
    - sdfix    : tools/test_sdfix_qemu.py        (6 SD driver speed & playback UHS-II guard tests)
    - menubg   : tools/test_menubg_qemu.py       (5 OpenVG menu wallpaper tests)
    - wfm      : tools/test_wfm_qemu.py          (8 Hardware WFM/VSC PB1 self-heal + opacity pulse tests)
    - custom   : tools/test_custom_suite_qemu.py (6 5-plugin custom suite + CAS/cinhud/wfm tests)
    - lidareye : tools/test_lidareye_qemu.py     (5 LidarEye S5D gate bypass tests)
    - vpnroff  : tools/test_vpatch_nroff_qemu.py (10 merged v_patch NR/sharpening boot-time, rec-lock, LV/panel, POWER_OFF & replay tests)
    - devlink  : tools/test_devlink_qemu.py      (10 USB-C PTP DevLink hot-reload & DRAM heap tests)
    - allplg   : tools/test_all_plugins_qemu.py  (all built-in plugins co-load from one LIST.TXT)
    - netssh   : tools/test_netssh_qemu.py       (6 s5_net/s5_bt/ZC/Wire v2.0 tests)
    - lumixlab : tools/test_lumixlab_qemu.py     (7 LUMIX Lab Route B USB-C + Route C TLS 1.2 Wi-Fi AP tests)
    - hzoom    : tools/test_hzoom_qemu.py        (14 Hybrid/Crop Zoom ABI v3 8-BL + 1:1 LV/JPEG + EXIF 0xA405 + guards)
  L3 Full-Chain Hardware (-M pvc03v -smp 4):
    - pvc03v   : tools/test_pvc03v_fullchain.py  (loader1->program->RTOS->960x640 GUI + DRAM/NAND audit)
    - deploy   : tools/test_deploy_e2e.py        (offline SD + live pvc03v SVC EEPROM/unlock E2E)

On any failure, automatically saves a self-contained forensics bundle under
`build/qemu_failures/<timestamp>_<suite>/` containing stdout/stderr, git state,
artifact SHA-256s, mod_manifest.json, rendered PNG snapshots, and the exact
minimal repro command.

Exit codes:
  0 = all selected suites passed (or skipped cleanly when optional)
  1 = one or more suites failed
  2 = preflight doctor failed
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import doctor  # noqa: E402
from qemu_common import (  # noqa: E402
    add_common_qemu_args,
    qemu_capabilities,
    resolve_qemu_bin,
    sha256_file,
)

SUITE_META = (
    ("core",   "L2", "~18s", "14 core/UI/KV/EGL/Safe-Gate/warm-reboot scenarios"),
    ("fdl_cjk","L2", "~18s", "12 real-stock 05_postboot1 FDL CJK auto-loader, CAS restore, owner=-1 & sleep/wake tests"),
    ("vpatch", "L2", " ~4s", "12 fused v_patch.s5p (default 200M, 6 stock guards, 91MiB redline, rec-lock, SVPT & rollback) tests"),
    ("vpnroff","L2", " ~3s", "10 merged v_patch+nroff boot-time, anchor/model fail-closed, rec-lock, LV/panel hot-reload, POWER_OFF & replay tests"),
    ("lut17",  "L2", "~45s", "13 pixel-exact 17^3/33^3 LUT (NV16/NV12/Mono) + DAG + EXIF + DCCIMVAC + .VLT/.CUB tests"),
    ("hdrgm",  "L2", " ~4s", "3 ABI v3 ISO 21496-1 Gain Map HDR (hdrgm.s5p) boot + V-Log 2-pass + unload/poweroff tests"),
    ("sfx",    "L2", " ~5s", "6 28-slot custom WAV SFX + 3.50 MiB PB3 cave + 48kHz streaming + warm-reboot tests"),
    ("flash",  "L2", " ~4s", "4 4-in-1 flash optimizer (TTL + FLASH120 + MBURST + Fn2) UI + hot-unload + warm-reboot tests"),
    ("timelapse", "L2", " ~4s", "Time Lapse Shot menu, native release and recording AE"),
    ("shutoff","L2", " ~8s", "6 Power-Off Shutter Curtain Close (Off/Once/Always KV, real stock MSHUT, guards, teardown) tests"),
    ("qsleep", "L2", " ~5s", "6 One-Press DISP Quick Sleep (Core s5_pwr API, real stock 0x06844BEE/0x06844F66, EVF suppression) tests"),
    ("burst",  "L2", " ~5s", "7 E-Shutter burst unlock (0/1/2/stock VD) + telemetry + unified S5_DK.LOG + hot-unload/reload tests"),
    ("sdfix",  "L2", " ~3s", "6 SD Driver Speed Fix (sd_fix.s5p: UHS-I 200mA->800mA, Slot1 cache, playback UHS-II guard, Wi-Fi UHS-II, unload) tests"),
    ("menubg", "L2", " ~4s", "5 1.42 MiB PB3 cave zero-copy OpenVG menu wallpaper + make_bg.py + hot-unload tests"),
    ("wfm",    "L2", " ~4s", "8 Hardware Waveform & Vectorscope (wfm.s5p) PB1 self-heal, opacity pulse & HDMI rect tests"),
    ("custom", "L2", " ~6s", "6 5-plugin custom suite (lut17 + v_patch + wfm + cinhud + dualiso) tests"),
    ("cnlang", "L2", " ~1s", "4 pure-RAM zero-EEPROM 27-language unlock + native Setup priority + PB1 restore tests"),
    ("lidareye","L2"," ~4s", "5 LidarEye (lidareye.s5p) 09_postboot5 S5D gate bypass + USB/PTP spoof tests"),
    ("devlink","L2", " ~4s", "10 USB-C PTP DevLink hot-reload/unload/MEM_READ/FILE_IO/DRAM heap/09_postboot5 tests"),
    ("allplg", "L2", " ~8s", "All built-in plugins co-load from one LIST.TXT (UI page/item table capacity guard)"),
    ("netssh", "L2", " ~5s", "6 s5_net 0-overhead + UDP/ZC + s5_bt + Wire v2.0 (get_file/send_file/8.3/reboot) tests"),
    ("lumixlab","L2"," ~6s", "7 LUMIX Lab v3.1.0 compat (BLE GATT pairing, USB-C PTP LUT/Gallery/Style, TLS 1.2 HTTPS :443, 0B leak)"),
    ("hzoom",  "L2", " ~4s", "14 Hybrid/Crop Zoom (hzoom.s5p ABI v3) 8-BL 0-Inline, caller-LR, PB3 EXIF 0xA405, self-heal & teardown tests"),
    ("galios", "L2", " ~4s", "3 ABI v3 iOS High-Speed BUDP Gallery (galios.s5p) boot, AP creds, unload & poweroff tests"),
    ("geotag", "L2", " ~3s", "ABI v3 BLE Geotag (geotag.s5p) boot, lazy EP, GPS/Time staging, HUD, unload & poweroff tests"),
    ("pvc03v", "L3", "~15s", "Full loader1->program->287-task RTOS->960x640 GUI + live DRAM/NAND audit"),
    ("deploy", "L3", "~16s", "Offline SD staging/rescue/audit + live pvc03v SVC EEPROM backup & RAM unlock E2E"),
)
ALL_SUITES = tuple(s[0] for s in SUITE_META)
TIER_MAP = {
    "all": ALL_SUITES,
    "l2": (
        "core", "fdl_cjk", "vpatch", "vpnroff", "lut17", "hdrgm", "sfx", "flash", "timelapse",
        "shutoff", "qsleep", "burst", "sdfix", "menubg", "cnlang", "wfm", "custom", "lidareye",
        "devlink", "allplg", "netssh", "lumixlab", "hzoom", "galios", "geotag",
    ),
    "l3": ("pvc03v", "deploy"),

}


def _sha256_if_exists(path: Path) -> str | None:
    return sha256_file(path) if path.is_file() else None


def _git_info() -> dict:
    def run_git(*args: str) -> str:
        try:
            r = subprocess.run(["git", "-C", str(DEVKIT_ROOT), *args], capture_output=True, text=True, timeout=5)
            return r.stdout.strip() if r.returncode == 0 else ""
        except OSError:
            return ""
    return {
        "head": run_git("rev-parse", "--short", "HEAD"),
        "branch": run_git("rev-parse", "--abbrev-ref", "HEAD"),
        "status": run_git("status", "--short"),
    }


def _save_failure_bundle(
    base_dir: Path,
    suite: str,
    cmd: list[str],
    rc: int,
    duration_s: float,
    stdout: str,
    stderr: str,
    args: argparse.Namespace,
) -> tuple[Path, str]:
    ts = dt.datetime.now().strftime("%Y%m%d_%H%M%S")
    bundle = base_dir / f"{ts}_{suite}"
    bundle.mkdir(parents=True, exist_ok=True)
    (bundle / "stdout.log").write_text(stdout, encoding="utf-8", errors="replace")
    (bundle / "stderr.log").write_text(stderr, encoding="utf-8", errors="replace")

    manifest = Path(args.mod_manifest)
    if manifest.is_file():
        shutil.copy2(manifest, bundle / "mod_manifest.json")

    shots_dir = bundle / "screenshots"
    out_dir = DEVKIT_ROOT / "out"
    mods_dir = Path(args.mods_dir)
    if out_dir.is_dir():
        pngs = sorted(out_dir.glob("*.png"))
        if pngs:
            shots_dir.mkdir(exist_ok=True)
            for p in pngs:
                shutil.copy2(p, shots_dir / p.name)

    repro_cmd = " ".join(shlex.quote(c) for c in cmd)
    summary = {
        "suite": suite,
        "returncode": rc,
        "duration_s": round(duration_s, 2),
        "repro_cmd": repro_cmd,
        "git": _git_info(),
        "artifacts_sha256": {
            "active_firmware": _sha256_if_exists(Path(args.firmware)),
            "S5___V29_DEVKIT_NET.bin": _sha256_if_exists(out_dir / "S5___V29_DEVKIT_NET.bin"),
            "S5___V29_DEVKIT_BASE.bin": _sha256_if_exists(DEVKIT_ROOT / "build" / "S5___V29_DEVKIT_BASE.bin"),
            "S5_DK.BIN": _sha256_if_exists(Path(args.mod_bin)),
            "lut17.s5p": _sha256_if_exists(mods_dir / "lut17.s5p"),
            "hdrgm.s5p": _sha256_if_exists(mods_dir / "hdrgm.s5p"),
            "v_patch.s5p": _sha256_if_exists(mods_dir / "v_patch.s5p"),
            "sfx.s5p": _sha256_if_exists(mods_dir / "sfx.s5p"),
            "wfm.s5p": _sha256_if_exists(mods_dir / "wfm.s5p"),
            "cinhud.s5p": _sha256_if_exists(mods_dir / "cinhud.s5p"),
            "dualiso.s5p": _sha256_if_exists(mods_dir / "dualiso.s5p"),
            "shutoff.s5p": _sha256_if_exists(mods_dir / "shutoff.s5p"),
            "qsleep.s5p": _sha256_if_exists(mods_dir / "qsleep.s5p"),
            "timelaps.s5p": _sha256_if_exists(mods_dir / "timelaps.s5p"),
            "burst.s5p": _sha256_if_exists(mods_dir / "burst.s5p"),
            "sd_fix.s5p": _sha256_if_exists(mods_dir / "sd_fix.s5p"),
            "lumixlab.s5p": _sha256_if_exists(mods_dir / "lumixlab.s5p"),
            "hzoom.s5p": _sha256_if_exists(mods_dir / "hzoom.s5p"),
            "galios.s5p": _sha256_if_exists(mods_dir / "galios.s5p"),
            "geotag.s5p": _sha256_if_exists(mods_dir / "geotag.s5p"),
        },
    }
    (bundle / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return bundle, repro_cmd


def _build_suite_cmd(suite: str, args: argparse.Namespace, qemu_bin: Path) -> list[str]:
    common = [
        "--firmware", str(args.firmware),
        "--mod-bin", str(args.mod_bin),
        "--mods-dir", str(args.mods_dir),
        "--mod-manifest", str(args.mod_manifest),
        "--qemu", str(qemu_bin),
    ]
    if suite == "core":
        return [sys.executable, str(TOOLS_DIR / "verify_qemu.py"), *common]
    if suite == "fdl_cjk":
        return [sys.executable, str(TOOLS_DIR / "test_fdl_cjk_qemu.py"), *common]
    if suite == "vpatch":
        return [sys.executable, str(TOOLS_DIR / "test_vpatch_qemu.py"), *common]
    if suite == "lut17":
        return [sys.executable, str(TOOLS_DIR / "test_lut17_qemu.py"), *common]
    if suite == "hdrgm":
        return [sys.executable, str(TOOLS_DIR / "test_hdrgm_qemu.py"), *common]
    if suite == "sfx":
        return [sys.executable, str(TOOLS_DIR / "test_sfx_qemu.py"), *common]
    if suite == "flash":
        return [sys.executable, str(TOOLS_DIR / "test_flash_qemu.py"), *common]
    if suite == "timelapse":
        return [sys.executable, str(TOOLS_DIR / "test_timelapse_qemu.py"), *common]
    if suite == "shutoff":
        return [sys.executable, str(TOOLS_DIR / "test_shutoff_qemu.py"), *common]
    if suite == "qsleep":
        return [sys.executable, str(TOOLS_DIR / "test_qsleep_qemu.py"), *common]
    if suite == "burst":
        return [sys.executable, str(TOOLS_DIR / "test_burst_qemu.py"), *common]
    if suite == "sdfix":
        return [sys.executable, str(TOOLS_DIR / "test_sdfix_qemu.py"), *common]
    if suite == "menubg":
        return [sys.executable, str(TOOLS_DIR / "test_menubg_qemu.py"), *common]
    if suite == "wfm":
        return [sys.executable, str(TOOLS_DIR / "test_wfm_qemu.py"), *common]
    if suite == "custom":
        return [sys.executable, str(TOOLS_DIR / "test_custom_suite_qemu.py"), *common]
    if suite == "cnlang":
        return [sys.executable, str(TOOLS_DIR / "test_cnlang_qemu.py"), *common]
    if suite == "lidareye":
        return [sys.executable, str(TOOLS_DIR / "test_lidareye_qemu.py"), *common]
    if suite == "vpnroff":
        return [sys.executable, str(TOOLS_DIR / "test_vpatch_nroff_qemu.py"), *common]
    if suite == "devlink":
        return [sys.executable, str(TOOLS_DIR / "test_devlink_qemu.py"), *common]
    if suite == "allplg":
        return [sys.executable, str(TOOLS_DIR / "test_all_plugins_qemu.py"), *common]
    if suite == "netssh":
        return [sys.executable, str(TOOLS_DIR / "test_netssh_qemu.py"), *common]
    if suite == "lumixlab":
        return [sys.executable, str(TOOLS_DIR / "test_lumixlab_qemu.py"), *common]
    if suite == "hzoom":
        return [sys.executable, str(TOOLS_DIR / "test_hzoom_qemu.py"), *common]
    if suite == "galios":
        return [sys.executable, str(TOOLS_DIR / "test_galios_qemu.py"), *common]
    if suite == "geotag":
        return [sys.executable, str(TOOLS_DIR / "test_geotag_qemu.py"), *common]
    if suite == "pvc03v":
        cmd = [
            sys.executable, str(TOOLS_DIR / "test_pvc03v_fullchain.py"),
            "--firmware", str(args.firmware),
            "--qemu", str(qemu_bin),
        ]
        if args.require_pvc03v:
            cmd.append("--require-pvc03v")
        return cmd
    if suite == "deploy":
        cmd = [
            sys.executable, str(TOOLS_DIR / "test_deploy_e2e.py"),
            "--firmware", str(args.firmware),
            "--mod-bin", str(args.mod_bin),
            "--mods-dir", str(args.mods_dir),
            "--qemu", str(qemu_bin),
        ]
        if args.require_pvc03v:
            cmd.append("--require-pvc03v")
        return cmd
    raise ValueError(f"Unknown suite: {suite}")


def main() -> int:
    ap = add_common_qemu_args(argparse.ArgumentParser(description="Unified multi-tier QEMU suite runner"))
    ap.add_argument(
        "--tier", choices=("all", "l2", "l3"), default="all",
        help="Select test tier (all = L2+L3, l2 = fast HLE only, l3 = pvc03v full-chain only)",
    )
    ap.add_argument(
        "--only", default=None,
        help=f"Comma-separated subset of suites (overrides --tier; valid: {', '.join(ALL_SUITES)})",
    )
    ap.add_argument("--list", action="store_true", help="List available suites and QEMU tier support, then exit")
    ap.add_argument("--require-pvc03v", action="store_true", help="Fail instead of SKIP if QEMU lacks -M pvc03v")
    ap.add_argument("--skip-doctor", action="store_true", help="Skip preflight doctor check")
    ap.add_argument("--continue-on-error", action="store_true", help="Run remaining suites even after a failure")
    ap.add_argument("--report", type=Path, default=DEVKIT_ROOT / "out" / "qemu_suite_report.json")
    ap.add_argument("--failure-dir", type=Path, default=DEVKIT_ROOT / "build" / "qemu_failures")
    args = ap.parse_args()

    qemu_bin = resolve_qemu_bin(args.qemu)
    caps = qemu_capabilities(qemu_bin)

    if args.list:
        print(f"QEMU: {caps['path']} ({caps['version']}) [{caps['tiers']}]")
        print("Suites:")
        for name, tier, est, desc in SUITE_META:
            avail = "ready" if (tier == "L2" or caps["has_pvc03v"]) else "SKIP (build ./qemu/build_qemu.sh)"
            print(f"  {name:8s} [{tier}] {est}  ({avail}) — {desc}")
        return 0

    if args.only is not None:
        selected = [s.strip() for s in args.only.split(",") if s.strip()]
        unknown = [s for s in selected if s not in ALL_SUITES]
        if unknown:
            raise SystemExit(f"Unknown suite(s): {', '.join(unknown)} (valid: {', '.join(ALL_SUITES)})")
    else:
        selected = list(TIER_MAP[args.tier])

    if not args.skip_doctor:
        doc_checks = doctor.run_all(qemu_bin)
        fails = [c for c in doc_checks if c["status"] == "FAIL"]
        warns = [c for c in doc_checks if c["status"] == "WARN"]
        if fails:
            print("[FAIL] Preflight doctor failed:")
            for c in fails:
                print(f"  [FAIL] {c['name']}: {c['detail']}")
            return 2
        print(f"[PASS] Preflight doctor OK ({len(doc_checks)} checks, {len(warns)} warn)")

    t_all = time.perf_counter()
    records: list[dict] = []
    any_failed = False

    print("========================================================================")
    print(f" Running QEMU Suites ({', '.join(selected)})")
    print(f" QEMU: {caps['path']} [{caps['tiers']}]")
    print("========================================================================")

    for suite in selected:
        cmd = _build_suite_cmd(suite, args, qemu_bin)
        print(f"\n>>> [{suite}] {' '.join(cmd)}")
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, capture_output=True, text=True)
        dt_s = time.perf_counter() - t0
        if proc.stdout:
            sys.stdout.write(proc.stdout)
        if proc.stderr:
            sys.stderr.write(proc.stderr)

        skipped = (proc.returncode == 0) and ("[SKIP]" in proc.stdout)
        status = "SKIP" if skipped else ("PASS" if proc.returncode == 0 else "FAIL")
        rec: dict = {"suite": suite, "status": status, "returncode": proc.returncode, "duration_s": round(dt_s, 2)}

        if proc.returncode != 0:
            any_failed = True
            bundle, repro_cmd = _save_failure_bundle(
                args.failure_dir, suite, cmd, proc.returncode, dt_s, proc.stdout, proc.stderr, args,
            )
            rec["failure_bundle"] = str(bundle)
            rec["repro_cmd"] = repro_cmd
            print(f"[FAIL] Suite '{suite}' failed (rc={proc.returncode}, {dt_s:.2f}s)")
            print(f"       Forensics bundle : {bundle}")
            print(f"       Repro command    : {repro_cmd}")
            records.append(rec)
            if not args.continue_on_error:
                break
        else:
            print(f"[{status}] Suite '{suite}' finished in {dt_s:.2f}s")
            records.append(rec)

    total_s = round(time.perf_counter() - t_all, 2)
    report = {
        "qemu": caps,
        "total_duration_s": total_s,
        "all_passed": not any_failed,
        "suites": records,
    }
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print("\n========================================================================")
    for r in records:
        print(f"  [{r['status']:4s}] {r['suite']:8s} ({r['duration_s']:5.2f}s)")
    print(f" Total: {total_s:.2f}s | Report -> {args.report}")
    print("========================================================================")
    return 1 if any_failed else 0


if __name__ == "__main__":
    sys.exit(main())
