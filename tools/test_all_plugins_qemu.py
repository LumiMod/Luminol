#!/usr/bin/env python3
"""L2 regression: every shipped built-in plugin must co-load from one LIST.TXT.

Why this suite exists
---------------------
The plugin loader is driven by `A:\\MODS\\LIST.TXT`, and each plugin allocates UI
pages / items through `S5CoreApi` (`ui_add_l1_tab`, `ui_add_l2_tab`,
`ui_create_page`, `ui_register_item`). Those live in fixed-size tables sized by
`S5_UI_MAX_PAGES` / `S5_UI_MAX_ITEMS` / `S5_UI_MAX_HUDS`.

When the shipped plugin set grows past those tables, the *later* plugins in
LIST.TXT fail inside `s5_plugin_init()` and are recorded as
`S5_PLG_ERR_INIT (6)` with a negative init return -- silently: the core logs it
but the camera menu merely lacks the page. That regression is invisible to every
single-plugin suite, so it is checked here in one shot.

Covered:
  1. All built-in plugins load from a single LIST.TXT (status == 0, rc == 0).
  2. `g_plugin_ledger` reports zero failures and the expected load order.
  3. Total arena consumption stays inside the 3-segment budget.
  4. UI tables are not saturated (`page_count` / item count below their caps).

No external assets are required: `spktr.s5p` initialises fine without `A:\\SPK\\`.
"""
from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import verify_qemu as vq  # noqa: E402

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
RET_TRAP = 0x0A002FF0
TRIGGER = 0x0A003000
ARENA_TOTAL_BYTES = 392 * 1024 + 512 * 1024 + 108 * 1024  # 1,012 KiB across 3 segments (0x071C0000..0x07200000 is devlink_stage)
UI_MAX_PAGES = 40
UI_MAX_ITEMS = 240
UI_MAX_HUDS = 16

# Built-in plugin set shipped in plugins/*.c (order = LIST.TXT order used here).
ALL_PLUGINS = [
    "lut17.s5p", "v_patch.s5p", "sfx.s5p", "menu_bg.s5p", "spktr.s5p",
    "flash.s5p", "wfm.s5p", "cinhud.s5p", "dualiso.s5p", "shutoff.s5p", "lvcnd.s5p",
    "netssh.s5p", "lumixlab.s5p", "lidareye.s5p", "neontst.s5p",
]


def main() -> None:
    ap = argparse.ArgumentParser(description="All-plugins co-load regression (S5P1 loader + Core UI tables)")
    ap.add_argument("--firmware", type=Path, required=True)
    ap.add_argument("--mod-bin", type=Path, required=True)
    ap.add_argument("--mods-dir", type=Path, required=True)
    ap.add_argument("--mod-manifest", type=Path, required=True)
    ap.add_argument("--qemu", type=Path, default=None)
    args = ap.parse_args()

    manifest = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    syms = manifest["exported_symbols"]
    ledger_addr = int(syms["g_plugin_ledger"], 16)
    ui_state_addr = int(syms["g_ui_state"], 16)

    plugins = [p for p in ALL_PLUGINS if (args.mods_dir / p).is_file()]
    missing = [p for p in ALL_PLUGINS if p not in plugins]
    if missing:
        print(f"[SKIP] suite needs the full shipped set; missing in {args.mods_dir}: {', '.join(missing)}")
        return

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    with tempfile.TemporaryDirectory(prefix="s5-allplg-qemu-") as td:
        tdp = Path(td)
        unpacked = tdp / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpacked), "--indices", "3,5,7",
        ], check=True)

        loads = [
            (unpacked / "03_program.bin", 0x06280000),
            (unpacked / "05_postboot1.bin", 0x07267000),
            (unpacked / "07_postboot3.bin", 0x07707000),
        ]
        sd = {
            "A:\\S5_DK.BIN": args.mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": ("\n".join(plugins) + "\n").encode("ascii"),
        }
        for p in plugins:
            sd[f"A:\\MODS\\{p}"] = (args.mods_dir / p).read_bytes()

        with vq.QemuBox(qemu_bin, "3G", loads, tdp / "run") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            h, _c, _cv = vq.make_hle(sd, None)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            g.wmem(TRIGGER, struct.pack("<II", 3, 1))  # (slot, drv) boot request
            vq.run_thumb(g, 0x064759C6, RET_TRAP, {0x064759CA}, h, r0=TRIGGER)

            led = vq.read_ledger(g, ledger_addr)
            ui = vq.read_ui_state(g, ui_state_addr)

    names = [r["name"] for r in led["records"]]
    print(f"[INFO] loaded={led['loaded_count']} failed={led['failed_count']} "
          f"arena_used={led.get('arena_used')} trace={led.get('trace')!r} "
          f"ui=({ui['page_count']}/{UI_MAX_PAGES} pages, {ui['item_count']}/{UI_MAX_ITEMS} items, {ui['hud_count']}/{UI_MAX_HUDS} huds)")
    for r in led["records"]:
        print(f"       {r['name']:<14} status={r['status']:<3} rc={r.get('init_rc')}")

    assert led["failed_count"] == 0, f"Plugin load failures: {led}"
    assert led["loaded_count"] == len(plugins), f"Expected {len(plugins)} plugins, got {led['loaded_count']}: {led}"
    assert names == plugins, f"Unexpected load order: {names}"
    for r in led["records"]:
        assert r["status"] == 0, f"{r['name']} status={r['status']} (S5_PLG_ERR_INIT means init rejected it)"
        assert (r.get("init_rc") or 0) == 0, f"{r['name']} init_rc={r.get('init_rc')}"

    arena_used = int(led.get("arena_used") or 0)
    assert arena_used <= ARENA_TOTAL_BYTES, f"Arena overflow: {arena_used} > {ARENA_TOTAL_BYTES}"
    assert 0 < ui["page_count"] <= UI_MAX_PAGES, f"UI page_count out of range: {ui['page_count']}/{UI_MAX_PAGES}"
    assert 0 < ui["item_count"] <= UI_MAX_ITEMS, f"UI item_count out of range: {ui['item_count']}/{UI_MAX_ITEMS}"
    assert ui["hud_count"] <= UI_MAX_HUDS, f"UI hud_count out of range: {ui['hud_count']}/{UI_MAX_HUDS}"

    print(f"[PASS] All-plugins co-load: {len(plugins)} plugins, arena_used={arena_used}/{ARENA_TOTAL_BYTES} B, "
          f"UI={ui['page_count']}/{UI_MAX_PAGES} pages, {ui['item_count']}/{UI_MAX_ITEMS} items, {ui['hud_count']}/{UI_MAX_HUDS} huds")


if __name__ == "__main__":
    main()
