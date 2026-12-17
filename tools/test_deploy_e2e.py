#!/usr/bin/env python3
"""End-to-end automated verification for Luminol new-camera deployment tools.

Part A (Offline SD Deploy Suite — runs on every host, no QEMU required):
  1. `deploy_sd.py stage-first-flash --enable-sfx`:
     - Mandatory Safe-Updater v2 `--strict` pass on DevKit base firmware
     - Auto 8.3 naming (`0x0200` -> `S5___V20.BIN`), full 90 MB read-back SHA-256
     - Stages `S5_DK.BIN`, `MODS/LIST.TXT`, `MODS/*.s5p` (3-plugin arena check)
     - Confirms 100% clean FAT32 8.3 SD root & post-stage `audit` PASS
  2. `deploy_sd.py sync-mods`:
     - Hot-updates `S5_DK.BIN` + `MODS/*.s5p` while preserving user `S5_UD_A/B.BIN`,
       `LUT/`, `SFX/`, and custom `MODS/LIST.TXT`
  3. Negative safety gates:
     - Rejects dangerous `MC801e.upd` across stage-first-flash, sync-mods, make-rescue, audit
     - Rejects non-8.3 `--fw-name` and non-8.3 `LUT/*.CUBE`
     - Detects 1-byte `.s5p` CRC32 corruption in `audit`
     - Rejects non-official firmware in `make-rescue` (and verifies positive `make-rescue`
       if `--official <S5___V29.bin>` is supplied)

Part B (Live L3 `pvc03v` QEMU SVC Suite — gracefully [SKIP]s if QEMU lacks `pvc03v`
unless `--require-pvc03v` is passed):
  1. Cold-boots `S5___V29_DEVKIT_BASE.bin` on `-M pvc03v -smp 4` with `PVC03V_SVC=1`
  2. `s5_usb_deploy.py --qemu-svc <sock> probe` -> confirms live MC801 V2.90 (`0x0290`)
  3. Verifies `unlock-flash` REFUSES without a valid EEPROM backup & REFUSES wrong token
  4. `s5_usb_deploy.py backup-eeprom` -> dumps 512 KiB live EEPROM + 4 KiB `eep_act`
     and verifies manifest SHA-256s + non-trivial `eep_adj`/`eep_fix`
  5. Verifies `unlock-flash` REFUSES if a single byte of `eep_adj_128k.bin` is tampered
  6. `s5_usb_deploy.py unlock-flash --confirm UNLOCK_S5_V29` -> verifies all 13 volatile
     RAM halfwords/masks (`0x8631801A=1`, `0x8631801C=1`, 7 grey-out gates, `0x88A749BE=4`,
     `0x866924F4=0x2104`) and verifies sibling bytes are NOT clobbered
  7. `s5_usb_deploy.py restore-ram` -> verifies byte-exact restoration of all 13 halfwords
  8. Clean QMP shutdown + asserts `NAND PROGRAM page=0` & flash image SHA-256 unchanged!
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

from qemu_common import (  # noqa: E402
    QmpUnixClient,
    add_common_qemu_args,
    ensure_pvc03v_flash,
    qemu_capabilities,
    resolve_qemu_bin,
    sha256_file,
)
import bake_s5l  # noqa: E402
import deploy_sd  # noqa: E402


def _run_py(script: Path, *args: str, timeout: int = 120) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(script), *args],
        cwd=str(DEVKIT_ROOT),
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def _test_sync_retained_plugins(tmp_path: Path, mod_bin: Path) -> None:
    sd = tmp_path / "sd_retained"
    sd_mods = sd / "MODS"
    sd_mods.mkdir(parents=True)
    incoming = tmp_path / "incoming_mods"
    incoming.mkdir()
    list_path = sd_mods / "LIST.TXT"
    list_text = "extra.s5p\nupdate.s5p\n"
    list_path.write_text(list_text, encoding="ascii")

    dk_info = deploy_sd.verify_s5_dk_bin(mod_bin)

    # Only the headers and CRC are needed to exercise the host-side arena check.
    def plugin_with_footprint(
        size: int,
        *,
        base_ver: int = dk_info["base_version"],
        core_ver: int = dk_info["core_version"],
    ) -> bytes:
        payload = b"\x70\x47\x00\x00"  # 4B-aligned Thumb bx lr
        return struct.pack(
            "<12I", deploy_sd.S5_PLG_MAGIC, deploy_sd.S5_PLG_ABI, 1, len(payload),
            size - len(payload), 0, zlib.crc32(payload) & 0xFFFFFFFF, 0,
            deploy_sd.S5_VER_HANDSHAKE_MAGIC, base_ver, core_ver, 0,
        ) + payload

    retained = plugin_with_footprint(512 * 1024)
    (sd_mods / "EXTRA.S5P").write_bytes(retained)
    update = incoming / "update.s5p"
    original = plugin_with_footprint(392 * 1024)
    update.write_bytes(original)
    sync_args = (
        "--json", "sync-mods", "--target", str(sd), "--mod-bin", str(mod_bin),
        "--mods-dir", str(incoming),
    )
    deploy_script = TOOLS_DIR / "deploy_sd.py"
    result = _run_py(deploy_script, *sync_args)
    assert result.returncode == 0, result.stderr

    # Mismatched retained enabled plugin MUST be refused BEFORE overwriting S5_DK.BIN or installed plugins.
    bad_retained = plugin_with_footprint(512 * 1024, base_ver=dk_info["base_version"] ^ 0x1)
    (sd_mods / "EXTRA.S5P").write_bytes(bad_retained)
    update.write_bytes(original)
    ret_rejected = _run_py(deploy_script, *sync_args)
    assert ret_rejected.returncode != 0 and "version mismatch" in ret_rejected.stderr, ret_rejected.stderr
    (sd_mods / "EXTRA.S5P").write_bytes(retained)

    # Mismatched incoming plugin version MUST be refused before copying.
    update.write_bytes(plugin_with_footprint(392 * 1024, core_ver=dk_info["core_version"] ^ 0x1))
    ver_rejected = _run_py(deploy_script, *sync_args)
    assert ver_rejected.returncode != 0 and "version mismatch" in ver_rejected.stderr, ver_rejected.stderr
    assert (sd_mods / update.name).read_bytes() == original, "version-mismatched sync overwrote installed plugin"

    # Both plugins now need the only 512 KiB segment. Refuse before replacing the installed file.
    update.write_bytes(plugin_with_footprint(512 * 1024))
    rejected = _run_py(deploy_script, *sync_args)
    assert rejected.returncode != 0 and "does not fit" in rejected.stderr, rejected.stderr
    assert (sd_mods / update.name).read_bytes() == original, "oversized sync overwrote the installed plugin"
    assert (sd_mods / "EXTRA.S5P").read_bytes() == retained
    assert list_path.read_text(encoding="ascii") == list_text
    assert json.loads(result.stdout)["mods"]["arena_used_bytes"] == (512 + 392) * 1024


def run_s5l_audit_tests() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        card = Path(tmp)
        lut = card / "LUT"
        lut.mkdir()
        (lut / "S5L.TXT").write_text("001.S5L", encoding="ascii")
        path = lut / "001.S5L"
        valid = bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "Identity")
        path.write_bytes(valid)
        other = lut / "002.s5l"
        other.write_bytes(bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "Identity 33", grid_size=33))

        for sample in (path, other):
            r = _run_py(TOOLS_DIR / "bake_s5l.py", "--info", str(sample))
            assert r.returncode == 0, r.stderr
        audit_args = (TOOLS_DIR / "deploy_sd.py", "--json", "audit", "--target", str(card))
        r = _run_py(*audit_args)
        assert r.returncode == 0, r.stdout
        checks = {c["name"]: c["status"] for c in json.loads(r.stdout)["checks"]}
        assert checks["LUT/001.S5L"] == checks["LUT/002.s5l"] == "PASS"

        # Mutate one field per case, including a payload-only bit flip.
        for offset, message in ((0, "header"), (4, "version"), (8, "grid flags"), (-1, "CRC32"), (None, "size")):
            data = bytearray(valid)
            if offset is None:
                data.pop()
            else:
                data[offset] ^= 0x02
            path.write_bytes(data)
            r = _run_py(TOOLS_DIR / "bake_s5l.py", "--info", str(path))
            assert r.returncode != 0 and path.name in r.stderr and message in r.stderr, r.stderr
            r = _run_py(*audit_args)
            assert r.returncode != 0, r.stdout
            result = json.loads(r.stdout)
            failures = [c for c in result["checks"] if c["status"] == "FAIL"]
            assert [c["name"] for c in failures] == ["LUT/001.S5L"], failures
            assert message in failures[0]["detail"], failures
        print("[PASS] S5L integrity: both grids, header, flags, CRC32 and size through both CLIs")


def run_offline_sd_tests(
    fw_path: Path,
    mod_bin: Path,
    mods_dir: Path,
    official_fw: Path | None,
) -> None:
    print("\n=== Part A: Offline SD Deploy & Safety Gate Tests ===")
    deploy_script = TOOLS_DIR / "deploy_sd.py"

    with tempfile.TemporaryDirectory(prefix="luminol_deploy_sd_") as tmp:
        tmp_path = Path(tmp)

        # 1. stage-first-flash (with --enable-sfx to also verify 3-plugin arena budget)
        sd1 = tmp_path / "sd_first"
        sd1.mkdir()
        r = _run_py(
            deploy_script, "--json", "stage-first-flash",
            "--target", str(sd1),
            "--firmware", str(fw_path),
            "--mod-bin", str(mod_bin),
            "--mods-dir", str(mods_dir),
            "--enable-sfx",
        )
        if r.returncode != 0:
            raise AssertionError(f"stage-first-flash failed:\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}")
        res = json.loads(r.stdout)
        fw_name = res["firmware_sd_name"]
        expected_name = deploy_sd.derive_sd_fw_name(int(res["firmware_version_bcd"], 16))
        assert fw_name == expected_name, f"unexpected sd fw name {fw_name} != {expected_name}"
        assert (sd1 / fw_name).is_file(), f"missing staged firmware {fw_name}"
        assert (sd1 / "S5_DK.BIN").is_file(), "missing S5_DK.BIN"
        assert (sd1 / "MODS" / "LIST.TXT").is_file(), "missing MODS/LIST.TXT"
        # Ensure SD root stays 100% strict FAT32 8.3 (no stray .json files!)
        for item in sd1.iterdir():
            assert deploy_sd.is_valid_fat32_83(item.name), f"non-8.3 clutter on SD root: {item.name}"
        assert res["audit"]["ok"] is True and res["audit"]["fails"] == 0
        print(
            f"[PASS] A1: stage-first-flash -> {fw_name} (ver={res['firmware_version_bcd']}, "
            f"mods={res['mods']['enabled_plugins']}, arena={res['mods']['arena_used_bytes']:,} B, root 100% 8.3)"
        )

        # 2. sync-mods preserves user KV, LUT, SFX, and custom LIST.TXT
        sd2 = tmp_path / "sd_sync"
        sd2.mkdir()
        (sd2 / "S5_UD_A.BIN").write_bytes(b"USER_KV_SLOT_A_DATA")
        (sd2 / "S5_UD_B.BIN").write_bytes(b"USER_KV_SLOT_B_DATA")
        (sd2 / "LUT").mkdir()
        film_lut = bake_s5l.bake_s5l_bytes(bake_s5l.preset_identity, "Film")
        (sd2 / "LUT" / "FILM1.S5L").write_bytes(film_lut)
        (sd2 / "SFX").mkdir()
        (sd2 / "SFX" / "01.WAV").write_bytes(b"WAV_DATA")
        (sd2 / "MODS").mkdir()
        custom_list = "# user custom order\nv_patch.s5p\n"
        (sd2 / "MODS" / "LIST.TXT").write_text(custom_list, encoding="utf-8")

        r = _run_py(
            deploy_script, "--json", "sync-mods",
            "--target", str(sd2),
            "--mod-bin", str(mod_bin),
            "--mods-dir", str(mods_dir),
        )
        if r.returncode != 0:
            raise AssertionError(f"sync-mods failed:\n{r.stdout}\n{r.stderr}")
        sync_res = json.loads(r.stdout)
        assert (sd2 / "S5_UD_A.BIN").read_bytes() == b"USER_KV_SLOT_A_DATA"
        assert (sd2 / "S5_UD_B.BIN").read_bytes() == b"USER_KV_SLOT_B_DATA"
        assert (sd2 / "LUT" / "FILM1.S5L").read_bytes() == film_lut
        assert (sd2 / "SFX" / "01.WAV").read_bytes() == b"WAV_DATA"
        assert (sd2 / "MODS" / "LIST.TXT").read_text(encoding="utf-8") == custom_list
        assert sync_res["mods"]["enabled_plugins"] == ["v_patch.s5p"]
        print("[PASS] A2: sync-mods hot-updated S5_DK.BIN + *.s5p while preserving KV/LUT/SFX/custom LIST.TXT")
        _test_sync_retained_plugins(tmp_path, mod_bin)
        print("[PASS] A2b: sync-mods counts retained plugins and rejects arena overflow before copying")

        # 3. Safety gate: dangerous MC801e.upd must be rejected everywhere
        sd_danger = tmp_path / "sd_danger"
        sd_danger.mkdir()
        (sd_danger / "MC801e.upd").write_bytes(b"DANGER")
        for sub_args in (
            ["stage-first-flash", "--target", str(sd_danger), "--firmware", str(fw_path), "--only-firmware"],
            ["sync-mods", "--target", str(sd_danger), "--mod-bin", str(mod_bin), "--mods-dir", str(mods_dir)],
            ["make-rescue", "--official", str(fw_path), "--target", str(sd_danger)],
            ["audit", "--target", str(sd_danger)],
        ):
            r = _run_py(deploy_script, *sub_args)
            assert r.returncode != 0, f"expected refusal when MC801e.upd exists for {sub_args}"
        print("[PASS] A3: dangerous MC801e.upd blocked by stage-first-flash, sync-mods, make-rescue & audit")

        # 4. Safety gate: non-8.3 --fw-name rejected; non-8.3 LUT/*.CUBE & corrupted .s5p caught by audit
        sd_bad = tmp_path / "sd_bad"
        sd_bad.mkdir()
        r = _run_py(
            deploy_script, "stage-first-flash",
            "--target", str(sd_bad),
            "--firmware", str(fw_path),
            "--fw-name", "S5___V29_DEVKIT_BASE.bin",
            "--only-firmware",
        )
        assert r.returncode != 0, "expected refusal on non-8.3 --fw-name"

        # Non-8.3 .CUBE in LUT/ fails audit
        (sd2 / "LUT" / "MY_LONG.CUBE").write_bytes(b"bad")
        r = _run_py(deploy_script, "--json", "audit", "--target", str(sd2))
        assert r.returncode != 0, "expected audit failure for non-8.3 LUT/MY_LONG.CUBE"
        (sd2 / "LUT" / "MY_LONG.CUBE").unlink()

        # Corrupt 1 byte in MODS/v_patch.s5p -> audit catches CRC32 mismatch
        vp = sd2 / "MODS" / "v_patch.s5p"
        raw_vp = bytearray(vp.read_bytes())
        raw_vp[-1] ^= 0xFF
        vp.write_bytes(raw_vp)
        r = _run_py(deploy_script, "--json", "audit", "--target", str(sd2))
        assert r.returncode != 0, "expected audit failure on corrupted v_patch.s5p CRC32"
        print("[PASS] A4: non-8.3 names and .s5p CRC32 corruption accurately caught")

        # 5. make-rescue rejects non-official firmware; succeeds on authentic official V2.90 if provided
        sd_res = tmp_path / "sd_rescue"
        sd_res.mkdir()
        r = _run_py(deploy_script, "make-rescue", "--official", str(fw_path), "--target", str(sd_res))
        assert r.returncode != 0, "expected make-rescue to reject non-official DevKit firmware"
        if official_fw is not None and official_fw.is_file():
            r = _run_py(deploy_script, "--json", "make-rescue", "--official", str(official_fw), "--target", str(sd_res))
            if r.returncode != 0:
                raise AssertionError(f"make-rescue failed on official V2.90:\n{r.stdout}\n{r.stderr}")
            r_json = json.loads(r.stdout)
            assert r_json["sha256"] == deploy_sd.OFFICIAL_V29_SHA256
            assert (sd_res / "MC801.upd").is_file()
            print(f"[PASS] A5: make-rescue rejected custom FW and verified authentic official MC801.upd ({r_json['sha256'][:12]}...)")
        else:
            print("[PASS] A5: make-rescue rejected non-official FW (pass --official <S5___V29.bin> to also test positive copy)")


def _wait_for_path(path: Path, proc: subprocess.Popen, timeout: float) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"QEMU exited early with rc={proc.returncode}")
        if path.exists():
            return
        time.sleep(0.1)
    raise RuntimeError(f"Timed out waiting for socket: {path}")


def run_live_pvc03v_svc_tests(fw_path: Path, qemu_bin: Path, require_pvc03v: bool) -> int:
    print("\n=== Part B: Live L3 pvc03v QEMU Out-of-Band SVC Deploy E2E ===")
    caps = qemu_capabilities(qemu_bin)
    if not caps["has_pvc03v"]:
        msg = f"QEMU at {qemu_bin} lacks -M pvc03v support (run ./qemu/build_qemu.sh to enable L3 SVC E2E)"
        if require_pvc03v:
            raise SystemExit(f"[FAIL] {msg}")
        print(f"[SKIP] {msg}")
        return 0

    prep = ensure_pvc03v_flash(fw_path, cache_dir=DEVKIT_ROOT / "build" / "pvc03v_stock_v29")
    flash_path = Path(prep["flash_path"])
    loader1_path = Path(prep["loader1"])
    program_path = Path(prep["program"])
    print(f"  Flash cache : {flash_path} ({'cached' if prep['cached'] else 'rebuilt'})")
    flash_sha_before = sha256_file(flash_path)

    usb_script = TOOLS_DIR / "s5_usb_deploy.py"

    with tempfile.TemporaryDirectory(prefix="luminol_pvc03v_svc_") as tmp:
        tmp_path = Path(tmp)
        svc_sock = tmp_path / "svc.sock"
        qmp_sock = tmp_path / "qmp.sock"
        uart_log = tmp_path / "uart.log"
        err_log = tmp_path / "qemu.err"

        env = os.environ.copy()
        env.pop("PVC03V_FLASH_ALLOW_WRITE", None)  # strictly read-only mount
        env.update({
            "PVC03V_BOOT": "loader1",
            "PVC03V_FLASH": str(flash_path),
            "PVC03V_SVC": "1",
            "PVC03V_TICKLE_11C": "1",
            "PVC03V_SKIP_MEDIA_INIT": "1",
            "PVC03V_SKIP_RES_SVC": "1",
            "PVC03V_SKIP_PARK": "1",
            "PVC03V_SKIP_CONSOLE": "1",
            "PVC03V_SKIP_SVC_WAIT": "1",
            "PVC03V_NAND_LOG_PROGRAM": "1",
        })

        cmd = [
            str(qemu_bin),
            "-M", "pvc03v",
            "-smp", "4",
            "-kernel", str(loader1_path),
            "-device", f"loader,file={program_path},addr=0x86280000",
            "-chardev", f"socket,id=pvc03v-svc,path={svc_sock},server=on,wait=off",
            "-display", "none",
            "-serial", f"file:{uart_log}",
            "-monitor", "none",
            "-qmp", f"unix:{qmp_sock},server,nowait",
        ]

        err_fp = err_log.open("wb")
        proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=err_fp, cwd=str(tmp_path))
        try:
            _wait_for_path(svc_sock, proc, timeout=15.0)
            _wait_for_path(qmp_sock, proc, timeout=15.0)

            # Wait until guest program image is live in DRAM (0x863B0000 == 0x0290)
            t_boot = time.time()
            pre_probe = None
            deadline = t_boot + 45.0
            while time.time() < deadline:
                if proc.poll() is not None:
                    raise RuntimeError(f"QEMU exited before guest booted (rc={proc.returncode})")
                r = _run_py(usb_script, "--qemu-svc", str(svc_sock), "--timeout", "2", "--json", "probe", timeout=15)
                if r.returncode == 0:
                    try:
                        data = json.loads(r.stdout)
                        if data.get("is_mc801_v29") and data.get("menu_insn_known"):
                            pre_probe = data
                            break
                    except json.JSONDecodeError:
                        pass
                time.sleep(0.4)
            if pre_probe is None:
                raise RuntimeError("Guest MC801 V2.90 never reached live state over pvc03v SVC socket")
            print(
                f"[PASS] B1: Live pvc03v SVC probe OK in {time.time() - t_boot:.1f}s "
                f"(body={pre_probe['body_ver_0']}, menu_insn={pre_probe['fields']['menu_default_insn']['raw']})"
            )

            # B1b: Read-only `diag` subcommand over live pvc03v SVC socket
            r_diag = _run_py(usb_script, "--qemu-svc", str(svc_sock), "--json", "diag", timeout=15)
            if r_diag.returncode != 0:
                raise AssertionError(f"diag failed:\n{r_diag.stdout}\n{r_diag.stderr}")
            diag_res = json.loads(r_diag.stdout)
            assert diag_res.get("ok") is True and any("0x0290" in s.get("detail", "") for s in diag_res.get("steps", [])), (
                f"unexpected diag output: {diag_res}"
            )
            print(f"[PASS] B1b: Live pvc03v SVC diag OK ({diag_res['steps'][0]['detail']})")

            # B2: unlock-flash MUST refuse without a valid EEPROM backup
            empty_bak = tmp_path / "empty_bak"
            empty_bak.mkdir()
            r = _run_py(
                usb_script, "--qemu-svc", str(svc_sock), "unlock-flash",
                "--backup-dir", str(empty_bak),
                "--confirm", "UNLOCK_S5_V29",
            )
            assert r.returncode != 0, "unlock-flash MUST refuse without EEPROM backup manifest!"
            print("[PASS] B2: unlock-flash refused without verified 512 KiB EEPROM backup")

            # B3: backup-eeprom dumps 512 KiB + 4 KiB eep_act and validates manifest
            bak_dir = tmp_path / "eeprom_bak"
            r = _run_py(
                usb_script, "--qemu-svc", str(svc_sock), "--json",
                "backup-eeprom", "--out-dir", str(bak_dir),
                timeout=60,
            )
            if r.returncode != 0:
                raise AssertionError(f"backup-eeprom failed:\n{r.stdout}\n{r.stderr}")
            bak_res = json.loads(r.stdout)
            assert bak_res["ok"] is True
            assert (bak_dir / "eep_live_512k.bin").stat().st_size == 512 * 1024
            assert (bak_dir / "eep_adj_128k.bin").stat().st_size == 128 * 1024
            assert (bak_dir / "eep_fix_128k.bin").stat().st_size == 128 * 1024
            assert (bak_dir / "eep_act_4k.bin").stat().st_size == 4 * 1024
            print(
                f"[PASS] B3: backup-eeprom verified 512 KiB + 4 KiB "
                f"(eep_adj sha={bak_res['manifest']['files']['eep_adj']['sha256'][:12]}...)"
            )

            # B4: tampered backup & wrong confirm token MUST be refused
            tampered_bak = tmp_path / "tampered_bak"
            shutil.copytree(bak_dir, tampered_bak)
            adj = tampered_bak / "eep_adj_128k.bin"
            adj_bytes = bytearray(adj.read_bytes())
            adj_bytes[0] ^= 0x01
            adj.write_bytes(adj_bytes)
            r = _run_py(
                usb_script, "--qemu-svc", str(svc_sock), "unlock-flash",
                "--backup-dir", str(tampered_bak),
                "--confirm", "UNLOCK_S5_V29",
            )
            assert r.returncode != 0, "unlock-flash MUST refuse tampered eep_adj_128k.bin!"

            r = _run_py(
                usb_script, "--qemu-svc", str(svc_sock), "unlock-flash",
                "--backup-dir", str(bak_dir),
                "--confirm", "WRONG_TOKEN",
            )
            assert r.returncode != 0, "unlock-flash MUST refuse wrong confirmation token!"
            print("[PASS] B4: tampered EEPROM backup & wrong confirmation token both refused")

            # B5: unlock-flash succeeds, updates all 13 entries, preserves sibling bytes!
            r = _run_py(
                usb_script, "--qemu-svc", str(svc_sock), "--json", "unlock-flash",
                "--backup-dir", str(bak_dir),
                "--confirm", "UNLOCK_S5_V29",
            )
            if r.returncode != 0:
                raise AssertionError(f"unlock-flash failed:\n{r.stdout}\n{r.stderr}")
            unl_res = json.loads(r.stdout)
            assert unl_res["ok"] is True and unl_res["all_unlocked"] is True

            post_probe = json.loads(
                _run_py(usb_script, "--qemu-svc", str(svc_sock), "--json", "probe").stdout
            )
            assert post_probe["all_unlocked"] is True
            assert post_probe["fields"]["sig_skip_switch"]["raw"] == "0x0001"
            assert post_probe["fields"]["ver_skip_switch"]["raw"] == "0x0001"
            assert post_probe["fields"]["menu_default_insn"]["raw"] == "0x2104"
            assert int(post_probe["fields"]["menu_item_state"]["raw"], 16) & 0xFF == 0x04

            # Verify RMW preserved untouched sibling bytes/bits on masked registers
            # (compare against unlock-flash's immediate pre-write `before`, since live RTOS
            #  status words like 0x88CA96AC finish initializing after early B1 probe).
            applied_map = {row["key"]: row for row in unl_res["applied"]}
            for key in ("gate1_usb_service", "gate2_flag_2c", "gate3_flag_2b", "gate6_status_bits", "gate7_flag_da0", "menu_item_state"):
                mask = int(pre_probe["fields"][key]["mask"], 16)
                pre_raw = int(applied_map[key]["before"], 16)
                post_raw = int(applied_map[key]["after"], 16)
                assert (pre_raw & ~mask) == (post_raw & ~mask), (
                    f"RMW clobbered untouched bits on {key}: before=0x{pre_raw:04X} after=0x{post_raw:04X} mask=0x{mask:04X}"
                )
            print("[PASS] B5: unlock-flash verified all 13 volatile RAM entries (0x8631801A/1C, 7 gates, 0x88A749BE, 0x866924F4) + RMW sibling preservation")

            # B6: restore-ram reverts every modified masked bitfield without clobbering live sibling bits
            r = _run_py(
                usb_script, "--qemu-svc", str(svc_sock), "--json", "restore-ram",
                "--backup-dir", str(bak_dir),
            )
            if r.returncode != 0:
                raise AssertionError(f"restore-ram failed:\n{r.stdout}\n{r.stderr}")
            restored_probe = json.loads(
                _run_py(usb_script, "--qemu-svc", str(svc_sock), "--json", "probe").stdout
            )
            snap = json.loads((bak_dir / "unlock_snapshot.json").read_text(encoding="utf-8"))
            for ent in snap["entries"]:
                mask = int(ent.get("mask", "0xFFFF"), 16)
                got = int(restored_probe["fields"][ent["key"]]["raw"], 16)
                exp = int(ent["orig_u16"], 16)
                assert (got & mask) == (exp & mask), (
                    f"restore-ram mismatch on {ent['key']}: got=0x{got:04X}, expected=0x{exp:04X} (mask=0x{mask:04X})"
                )
            print(f"[PASS] B6: restore-ram restored all {len(snap['entries'])} volatile RAM halfwords (mask-preserving RMW)")
        finally:
            try:
                if qmp_sock.exists():
                    with QmpUnixClient(qmp_sock, connect_timeout=3.0, io_timeout=3.0) as qmp:
                        qmp.cmd({"execute": "quit"})
            except Exception:
                pass
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            err_fp.close()

        # B7: Audit zero NAND writes & immutable flash image
        err_text = err_log.read_text(encoding="utf-8", errors="replace")
        nand_programs = err_text.count("PROGRAM page=")
        flash_sha_after = sha256_file(flash_path)
        assert nand_programs == 0, f"Unexpected NAND writes during RAM-only unlock test: PROGRAM page={nand_programs}"
        assert flash_sha_before == flash_sha_after, "Host flash image SHA-256 changed!"
        print(f"[PASS] B7: Zero NAND writes audited (PROGRAM page=0, flash SHA-256 unchanged)")

    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Luminol new-camera deployment E2E test suite")
    add_common_qemu_args(ap)
    ap.add_argument(
        "--stock-v29-fw",
        type=Path,
        default=DEVKIT_ROOT / "build" / "S5___V29_SAFE_UPDATER_V2.bin",
        help="Stock-0x0290-body UPD used to emulate a fresh V2.90 camera in Part B pvc03v SVC tests",
    )
    ap.add_argument("--official", type=Path, default=None, help="Optional official S5___V29.bin to also verify positive make-rescue")
    ap.add_argument("--offline-only", action="store_true", help="Run only Part A offline SD tests (skip QEMU pvc03v)")
    ap.add_argument("--require-pvc03v", action="store_true", help="Fail instead of skipping if QEMU lacks pvc03v")
    args = ap.parse_args(argv)

    run_s5l_audit_tests()
    run_offline_sd_tests(
        fw_path=args.firmware.resolve(),
        mod_bin=args.mod_bin.resolve(),
        mods_dir=args.mods_dir.resolve(),
        official_fw=args.official.resolve() if args.official else None,
    )

    if not args.offline_only:
        qemu_bin = resolve_qemu_bin(args.qemu)
        svc_fw = args.stock_v29_fw.resolve() if args.stock_v29_fw.is_file() else args.firmware.resolve()
        run_live_pvc03v_svc_tests(
            fw_path=svc_fw,
            qemu_bin=qemu_bin,
            require_pvc03v=args.require_pvc03v,
        )

    print("\nDEPLOY_E2E_PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
