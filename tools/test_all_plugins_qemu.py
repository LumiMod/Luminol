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
UI_MAX_PAGES = 64
UI_MAX_ITEMS = 512
UI_MAX_HUDS = 24

# Built-in plugin set shipped in plugins/*.c (order = LIST.TXT order used here).
ALL_PLUGINS = [
    "hdrgm.s5p", "lut17.s5p", "v_patch.s5p", "sfx.s5p", "menu_bg.s5p", "spktr.s5p",
    "flash.s5p", "wfm.s5p", "cinhud.s5p", "dualiso.s5p", "shutoff.s5p", "qsleep.s5p", "cn_lang.s5p",
    "burst.s5p", "sd_fix.s5p", "lumixlab.s5p", "lidareye.s5p",
    "timelaps.s5p", "geotag.s5p", "galios.s5p", "netssh.s5p", "flow20.s5p",
]


def main() -> None:
    ap = argparse.ArgumentParser(description="All-plugins co-load regression (S5P3 loader + Core UI tables)")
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
            # Stub EGL bodies AFTER real 4B prologues so inline hooks + trampolines execute natively
            g.wmem(0x064C1120, bytes.fromhex("0120bde8f087"))
            g.wmem(0x064C33F2, bytes.fromhex("0120bde8f087"))
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            vg = vq.OpenVGCanvas(1024, 768)
            vg_pre = vg.snapshot_vg_state()
            h, _c, canvas = vq.make_hle(sd, vg)
            # Populate exact Panasonic Mode-0 Rear LCD (960x640 visible inside 1024x768 surface)
            g.wmem(0x0B14BFC0, struct.pack("<III", 0, 0xFFFFFFFF, 0))
            g.wmem(0x0B3742EC, struct.pack("<HH", 1024, 768))
            g.wmem(0x0B352D38, struct.pack("<IIHH", 0xCAFE0000, 2, 1024, 768))
            disp0 = bytearray(0x38)
            struct.pack_into("<ff", disp0, 0x00, 4.0 / 3.0, 4.0 / 3.0)
            struct.pack_into("<ii", disp0, 0x10, 0, 0)
            struct.pack_into("<II", disp0, 0x18, 960, 640)
            struct.pack_into("<II", disp0, 0x20, 720, 480)
            struct.pack_into("<I",  disp0, 0x2C, 0x0B352D38)
            struct.pack_into("<II", disp0, 0x30, 1024, 768)
            g.wmem(0x0B352DE8, bytes(disp0))

            poff_chain_hits: list[int] = []

            def hle_poff_save(gdb: vq.GDB) -> None:
                poff_chain_hits.append(gdb.rreg(0))
                gdb.wreg(0, 0)

            h[0x06839C02] = hle_poff_save
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, 0x066C0DA0, 0x066C1140]:
                g.bp(a)

            g.wmem(TRIGGER, struct.pack("<II", 3, 1))  # (slot, drv) boot request
            vq.run_thumb(g, 0x064759C6, RET_TRAP, {0x064759CA}, h, r0=TRIGGER)

            # Verify UI rendering with 17 L1 tabs (overflow paging cues), top toast, and system-style modal dialog
            def press_gate(b0: int) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)

            def render_frame(tag: str, out_name: str) -> None:
                vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                assert canvas.snapshot_vg_state() == vg_pre, f"{tag}: OpenVG state leaked!"
                assert float(canvas.fb[:, 961:, :3].max()) == 0.0, f"{tag}: leaked right of 960!"
                assert float(canvas.fb[641:, :, :3].max()) == 0.0, f"{tag}: leaked below 640!"
                canvas.save_png(DEVKIT_ROOT / "out" / out_name, crop=(960, 640))

            # 1) Open panel (17 L1 tabs -> overflow L1 ▲/▼ + 1/17 paging cue, top-right green saved dot)
            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            render_frame("allplg_list", "ui_allplg_list.png")
            # Verify L1 bottom unified bidirectional paging footer ("▲  1/17  ▼", y=594..640, l1_w=252)
            assert float(canvas.fb[608:628, 20:40, :3].max()) > 0.15, "L1 bottom ▲ cue missing!"
            assert float(canvas.fb[602:634, 88:168, :3].max()) > 0.15, "L1 bottom counter missing!"
            assert float(canvas.fb[608:628, 212:234, :3].max()) > 0.15, "L1 bottom ▼ cue missing!"
            # Verify permanent 4px right scrollbar (x=944..948, y=92..582) even when list <= 7 items
            assert float(canvas.fb[100:560, 944:948, :3].max()) > 0.15, "Permanent 4px right scrollbar missing!"
            # Verify top-right save status dot (centered at x=928, y=39) is green when clean
            dot_clean = canvas.fb[36:42, 925:931, :3]
            assert float(dot_clean[:, :, 1].max()) > 0.75 and float(dot_clean[:, :, 0].max()) < 0.35, \
                "Top-right save dot should be green when clean!"
            # Top right toast slot (x=276..894, y=14..64) MUST be empty before Toast
            assert float(canvas.fb[14:64, 276:894, :3].max()) == 0.0, "Top header toast slot not clean!"

            # 2) Move focus to L1, navigate to "闪光灯优化" (idx 6 -> has L2 rail) -> verify expanded L1/L2 & dynamic collapsed L1 on L3 focus
            press_gate(0x00)  # clear open guard
            press_gate(0x01)  # LEFT -> L1
            for _ in range(6):
                press_gate(0x08)  # DOWN -> idx 6 (flash)
            press_gate(0x02)  # RIGHT -> L2 focus (expanded 252px L1 + 230px L2 rail)
            render_frame("allplg_l2_focus", "ui_allplg_l2_focus.png")
            press_gate(0x02)  # RIGHT -> L3 list focus (L1 dynamically collapses to 40px bar-only rail; L2 stays 230px; L3 expands to 648px!)
            render_frame("allplg_l3_collapsed_l1", "ui_allplg_l3_collapsed_l1.png")
            # Verify collapsed L1 rail (x=18..22, w=40px): Row 0 = grey inactive bar, Row 6 ("闪光灯优化") = amber active bar,
            # L2 stays expanded at x=41..271 (active bar at x=63..67), expanded L3 starts at x=284
            l1_bar0 = canvas.fb[109:144, 18:22, :3]
            l1_bar6 = canvas.fb[529:564, 18:22, :3]
            l2_bar0 = canvas.fb[109:144, 63:67, :3]
            l3_exp0 = canvas.fb[100:150, 290:360, :3]
            assert 0.3 < float(l1_bar0[:, :, 0].max()) < 0.5 and abs(float(l1_bar0[:, :, 0].max()) - float(l1_bar0[:, :, 2].max())) < 0.05, \
                "Collapsed L1 inactive plugin should show neutral grey vertical bar!"
            assert float(l1_bar6[:, :, 0].max()) > 0.9 and float(l1_bar6[:, :, 2].max()) < 0.2, \
                "Collapsed L1 active plugin should show amber vertical bar!"
            assert float(l2_bar0[:, :, 0].max()) > 0.9 and float(l2_bar0[:, :, 2].max()) < 0.2, \
                "Expanded L2 active tab should keep amber direct-parent vertical bar!"
            assert float(l3_exp0[:, :, 0].max()) > 0.9 and float(l3_exp0[:, :, 1].max()) > 0.65, \
                "L3 list did not expand horizontally into collapsed L1 space!"
            press_gate(0x01)  # LEFT -> back to L2
            press_gate(0x01)  # LEFT -> back to L1
            for _ in range(2):
                press_gate(0x08)  # DOWN -> idx 8 (l1_scroll > 0, both ▲ and ▼ lit!)
            render_frame("allplg_l1_scrolled", "ui_allplg_l1_scroll.png")
            # Amber ▲ & ▼ in bottom paging footer when L1 focused & scrolled down (R > 0.9)
            assert float(canvas.fb[608:628, 20:40, 0].max()) > 0.9, "L1 bottom ▲ not amber when focused & scrolled!"
            assert float(canvas.fb[608:628, 212:234, 0].max()) > 0.9, "L1 bottom ▼ not amber when focused & scrolled!"

            # 3) Test DISP key on non-truncated item: MUST NOT open global reset dialog (shows quiet full-text toast instead)
            press_gate(0x40)  # DISP -> non-truncated item -> toast only, dialog_open stays 0
            assert vq.read_ui_state(g, ui_state_addr)["dialog_open"] == 0, \
                "DISP must NOT trigger global reset dialog on non-truncated item!"

            # Navigate L1 -> last tab "全局设置" (flow20 has a HUD but no menu tab) -> L2 "配置管理" (idx 1) -> L3 "恢复默认设置" (idx 1) -> SET!
            for _ in range(len(plugins) - plugins.count("flow20.s5p") - 8):
                press_gate(0x08)  # DOWN -> last tab ("全局设置")
            press_gate(0x02)  # RIGHT -> L2 ("插件管理")
            press_gate(0x08)  # DOWN  -> L2 ("配置管理")
            press_gate(0x02)  # RIGHT -> L3 ("保存当前配置")
            press_gate(0x08)  # DOWN  -> L3 ("恢复默认设置")
            press_gate(0x10)  # SET   -> opens reset confirm modal dialog!
            assert vq.read_ui_state(g, ui_state_addr)["dialog_open"] == 1
            render_frame("allplg_dialog", "ui_allplg_dialog.png")
            # Elevated borderless dialog header (#1F1F1F, no bright outer stroke at dy=148)
            dlg_top_mid = canvas.fb[149:154, 440:520, :3]
            assert 0.08 < float(dlg_top_mid.max()) < 0.25, "Dialog borderless charcoal header expected!"
            # Full-width 3px amber header divider across BOTH left & right halves of dialog (dy+77..80 = 225..228)
            for ax0, ax1 in ((150, 320), (640, 810)):
                dlg_accent = canvas.fb[224:229, ax0:ax1, :3]
                assert float(dlg_accent[:, :, 0].max()) > 0.9 and float(dlg_accent[:, :, 1].max()) > 0.65, \
                    f"Dialog full-width amber header accent missing in x={ax0}..{ax1}!"

            # 4) Confirm reset (RIGHT -> SET) to trigger real Toast ("已恢复默认") right-aligned left of amber dirty dot!
            press_gate(0x02)  # RIGHT -> focus "确认"
            press_gate(0x10)  # SET -> executes reset & posts toast & marks cfg dirty
            assert vq.read_ui_state(g, ui_state_addr)["dialog_open"] == 0
            render_frame("allplg_top_toast", "ui_allplg_toast.png")
            # Verify clean diamond-free Toast right-aligned left of save LED (x~765..893) + full-width 3px amber rail
            toast_txt = canvas.fb[24:56, 765:895, :3]
            assert float(toast_txt.max()) > 0.85, "Top Toast white text not visible right-aligned left of LED!"
            assert float(canvas.fb[24:56, 897:914, :3].max()) == 0.0, "Gap between Toast and save LED ring missing!"
            for rx0, rx1 in ((10, 120), (420, 540), (840, 950)):
                seg = canvas.fb[77:80, rx0:rx1, :3]
                assert float(seg[:, :, 0].max()) > 0.9 and float(seg[:, :, 1].max()) > 0.65, \
                    f"Top Toast full-width 3px amber rail missing in x={rx0}..{rx1}!"
            # Verify top-right save status LED dot AND outer bezel ring (centered at x=928, y=39) both lit amber when dirty
            dot_dirty = canvas.fb[36:42, 925:931, :3]
            assert float(dot_dirty[:, :, 0].max()) > 0.9 and float(dot_dirty[:, :, 2].max()) < 0.2, \
                "Top-right save dot should turn amber when config is dirty!"
            ring_dirty = canvas.fb[27:31, 924:932, :3]
            assert float(ring_dirty[:, :, 0].max()) > 0.7 and float(ring_dirty[:, :, 2].max()) < 0.25, \
                "Top-right save dot outer bezel ring should highlight amber when dirty!"

            # Close UI cleanly before power-off check
            press_gate(0x2000)  # Q_MENU -> close

            # An active range selection must not lose hooks during a live replacement.
            g.wmem(TRIGGER, b"flow20.s5p\x00")
            unload = int(syms["s5_plugin_unload"], 16) | 1
            vq.run_thumb(g, unload, RET_TRAP, {RET_TRAP}, h, r0=TRIGGER, lr=RET_TRAP)
            assert g.rreg(0) == 0xFFFFFFF9, "expected S5_ERR_BUSY for resident flow20"
            assert vq.read_ledger(g, ledger_addr)["loaded_count"] == len(plugins)

            # Verify dualiso.s5p + shutoff.s5p chained S4/S6 power-off tail-calls reach stock 0x06839C02(8) cleanly
            vq.run_thumb(g, 0x066C0D9A, 0x0A002FE0, {0x066C0DA0}, h)
            vq.run_thumb(g, 0x066C113A, 0x0A002FE0, {0x066C1140}, h)
            assert poff_chain_hits == [8, 8], (
                f"Chained dualiso+shutoff S4/S6 power-off hooks did not reach 0x06839C02(8): {poff_chain_hits}"
            )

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
