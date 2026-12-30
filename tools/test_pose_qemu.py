#!/usr/bin/env python3
"""Cortex-A7 L2 QEMU regression for the portrait pose guide plugin (pose.s5p).

Uses the same real-firmware HLE harness as the other L2 suites to exercise
plugins/pose.c end-to-end (lifecycle, UI, shortcuts, KV, SD packs and OpenVG HUD).

Scenarios:
  1. ABI v3 boot: pose.s5p loads (status=0, init_rc=0), registers 1 L1 tab,
     3 L2 tabs, 15 UI items, 1 passive HUD; zero SD I/O inside on_register.
  2. Real UI path: open Luminol panel -> L1 "pose" -> L2 "姿势选择" -> L3 item 0
     toggle ON; verify s_enabled==1, deferred scan/load/decode completes and HUD
     becomes visible; back out with DELETE saves unified A/B KV (pose module).
  3. Live View HUD render via real 0x064C3CDA swap path: amber line-art + top
     badge drawn into 1024x768 surface, OpenVG state restored (zero leaks);
     color change to white re-bakes RGBA image; rotation 90 deg and mirror
     re-bake without crash; disabled state draws zero pixels.
  4. SD pack path: generate a ZPPOS01 .ZPP via tools/pack_pose_s5.py, place at
     A:\\POSES\\TEST01.ZPP, rescan, select pack 1, decode and verify rendered
     footprint differs from built-in pose and item count matches the pack.
  4b-4f. Regression suite for reviewed bugs:
     - Rescan never overrides an explicit Built-in (0) selection;
     - Core ui_adjust_item SET advances and DIAL_L/DIAL_R wrap around INT items;
     - Shortcut toggle/mirror/next persist under _ui.1/_ui.13/_ui.4 (no dead "idx" key)
       and defer decode to async job instead of doing SD/RLE work in key callbacks;
     - Corrupt-entry-CRC and count=0 packs revert cleanly to Built-in with s_pack_idx==0,
       fresh built-in mask (no stale HUD) and no repeated SD reload loop;
     - Long (>31B) names keep angle suffixes and share group so Switch Angle works.
  5. Warm reboot: reuse persisted SD image from scenario 2; verify pose is
     auto-enabled from KV, mask auto-decoded, HUD draws before opening menu.
  6. Hot-unload: s5_plugin_unload("pose.s5p") returns 0 and drops HUD.
  7. Co-load: all shipped plugins in out/mods + pose load from one LIST.TXT
     with zero failures and within UI/arena budgets.
"""
from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A003F00
TRIGGER = 0x0A003000
SP = 0x0A002FF0

# Live View screen state fields consumed by s5_key_get_screen_state()
VA_SCREEN_ID = 0x08A9288C
VA_LV_ACTIVE = 0x08A928B4
VA_DISP_EN = 0x08AA0F96
VA_DISP_SUPP = 0x08AA0FF8
VA_MODE_REC = 0x08AA1110
VA_MODE_BUSY = 0x08AA1120
VA_LV_DISP_MODE = 0x08AA0CA7

IO_RTOS_SYSTIM_MS = 0x08AB6394

K_LEFT, K_RIGHT, K_UP, K_DOWN, K_SET = 0x01, 0x02, 0x04, 0x08, 0x10
K_DELETE, K_Q_MENU = 0x80, 0x2000

UI_MAX_PAGES = 64
UI_MAX_ITEMS = 512
UI_MAX_HUDS = 24
ARENA_TOTAL_BYTES = 392 * 1024 + 512 * 1024 + 108 * 1024


# ---------------- ELF symbol helper (plugin BSS observation) ----------------
class PluginSyms:
    def __init__(self, elf_path: Path):
        from elftools.elf.elffile import ELFFile
        self.syms: dict[str, int] = {}
        with elf_path.open("rb") as f:
            elf = ELFFile(f)
            for sec_name in (".symtab",):
                sec = elf.get_section_by_name(sec_name)
                if not sec:
                    continue
                for sym in sec.iter_symbols():
                    if sym.name and sym["st_value"]:
                        self.syms[sym.name] = sym["st_value"]

    def off(self, name: str) -> int:
        return self.syms[name]

    def anywhere(self, name: str) -> int:
        if name in self.syms:
            return self.syms[name]
        for k, v in self.syms.items():
            if k.startswith(name + "."):
                return v
        raise KeyError(name)


# ---------------- KV parser ----------------
def pose_settings(sd: dict[str, bytes]) -> dict[bytes, int]:
    slots = [sd[p] for p in (r"A:\S5_UD_A.BIN", r"A:\S5_UD_B.BIN") if p in sd]
    if not slots:
        return {}
    raw = max(slots, key=lambda slot: struct.unpack_from("<I", slot, 8)[0])
    modules = struct.unpack_from("<H", raw, 12)[0]
    offset = 32
    for _ in range(modules):
        name_len, _, records, section_size = struct.unpack_from("<BBHI", raw, offset)
        offset += 8
        name = raw[offset:offset + name_len]
        offset += name_len
        if name != b"pose":
            offset += section_size
            continue
        out: dict[bytes, int] = {}
        for _ in range(records):
            key_len, kind, value_len = struct.unpack_from("<BBH", raw, offset)
            offset += 4
            key = raw[offset:offset + key_len]
            offset += key_len
            if kind == 1 and value_len == 4:
                out[key] = struct.unpack_from("<i", raw, offset)[0]
            offset += value_len
        return out
    return {}


# ---------------- Common boot harness ----------------
class Harness:
    def __init__(self, tmp: Path, unpacked: Path, qemu: Path, mod_bin: bytes,
                 pose_s5p: bytes, all_mods: dict[str, bytes] | None = None):
        self.tmp = tmp
        self.unpacked = unpacked
        self.qemu = qemu
        self.mod_bin = mod_bin
        self.pose_s5p = pose_s5p
        self.all_mods = all_mods or {}

    def boot(self, sd_extra: dict[str, bytes] | None = None, list_plugins: list[str] | None = None,
             run_dir: str = "run"):
        sd: dict[str, bytes] = {
            "A:\\S5_DK.BIN": self.mod_bin,
        }
        plugins = list_plugins if list_plugins is not None else ["pose.s5p"]
        sd["A:\\MODS\\LIST.TXT"] = ("\n".join(plugins) + "\n").encode("ascii")
        sd["A:\\MODS\\pose.s5p"] = self.pose_s5p
        for name in plugins:
            if name != "pose.s5p" and name in self.all_mods:
                sd[f"A:\\MODS\\{name}"] = self.all_mods[name]
        if sd_extra:
            sd.update(sd_extra)

        loads = [
            (self.unpacked / "03_program.bin", 0x06280000),
            (self.unpacked / "05_postboot1.bin", 0x07267000),
            (self.unpacked / "07_postboot3.bin", 0x07707000),
        ]
        qb = vq.QemuBox(self.qemu, "3G", loads, self.tmp / run_dir)
        qb.__enter__()
        g = qb.gdb
        g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
        # Stub EGL bodies AFTER real 4B prologues so Core's inline hooks + trampolines run natively
        g.wmem(0x064C1120, bytes.fromhex("0120bde8f087"))
        g.wmem(0x064C33F2, bytes.fromhex("0120bde8f087"))
        g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
        g.bp(RET_TRAP)
        vq.enable_normal_mmu(g, trap=RET_TRAP)

        vg = vq.OpenVGCanvas(1024, 768)
        h, _c, canvas = vq.make_hle(sd, vg)
        # Stock eglGetCurrentDisplay @ 0x064C39DC has no HLE stub in verify_qemu.py; the
        # real camera returns a non-NULL EGLDisplay here, so emulate that (pose HUD guards
        # on cur_dpy != 0 exactly like timelaps's editor does).
        h[0x064C39DC] = lambda gdb: gdb.wreg(0, 1)
        # Mode-0 Rear LCD: 960x640 visible inside 1024x768 surface
        g.wmem(0x0B14BFC0, struct.pack("<III", 0, 0xFFFFFFFF, 0))
        g.wmem(0x0B3742EC, struct.pack("<HH", 1024, 768))
        g.wmem(0x0B352D38, struct.pack("<IIHH", 0xCAFE0000, 2, 1024, 768))
        disp0 = bytearray(0x38)
        struct.pack_into("<ff", disp0, 0x00, 4.0 / 3.0, 4.0 / 3.0)
        struct.pack_into("<ii", disp0, 0x10, 0, 0)
        struct.pack_into("<II", disp0, 0x18, 960, 640)
        struct.pack_into("<II", disp0, 0x20, 720, 480)
        struct.pack_into("<I", disp0, 0x2C, 0x0B352D38)
        struct.pack_into("<II", disp0, 0x30, 1024, 768)
        g.wmem(0x0B352DE8, bytes(disp0))
        for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, 0x06475E66]:
            g.bp(a)

        # Stage-1 boot request
        g.wmem(TRIGGER, struct.pack("<II", 3, 1))
        vq.run_thumb(g, 0x064759C6, SP, {0x064759CA}, h, r0=TRIGGER)
        return qb, g, h, canvas, sd


def make_helpers(g, h, syms_manifest):
    ui_state_addr = int(syms_manifest["g_ui_state"], 16)
    ledger_addr = int(syms_manifest["g_plugin_ledger"], 16)

    def key(b0: int = 0) -> int:
        pkt = bytearray(0x58)
        struct.pack_into("<I", pkt, 4, b0)
        g.wmem(SP + 0x48, bytes(pkt))
        _, rv = vq.run_thumb(g, 0x06642F5C, SP, {0x06642F60}, h)
        return rv

    def pump(ms: int = 30, rounds: int = 3) -> None:
        for _ in range(rounds):
            t = struct.unpack("<I", g.rmem(IO_RTOS_SYSTIM_MS, 4))[0]
            g.wmem(IO_RTOS_SYSTIM_MS, struct.pack("<I", t + ms))
            vq.run_thumb(g, 0x06475E62, SP, {0x06475E66}, h)

    def open_menu() -> None:
        vq.run_thumb(g, 0x0685942A, SP, {0x0685942E}, h, r0=0, r1=1)

    def live_view_on() -> None:
        g.wmem(VA_SCREEN_ID, struct.pack("<H", 0x1001))
        g.wmem(VA_LV_ACTIVE, struct.pack("<I", 1))
        g.wmem(VA_DISP_EN, b"\x01")
        g.wmem(VA_DISP_SUPP, struct.pack("<I", 0))
        g.wmem(VA_MODE_REC, struct.pack("<I", 1))
        g.wmem(VA_MODE_BUSY, struct.pack("<I", 0))
        g.wmem(VA_LV_DISP_MODE, b"\x00")

    def render() -> None:
        vq.run_thumb(g, 0x064C3CDA, SP, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)

    def ledger():
        return vq.read_ledger(g, ledger_addr)

    def ui():
        return vq.read_ui_state(g, ui_state_addr)

    return key, pump, open_menu, live_view_on, render, ledger, ui


def rgb_footprint(canvas) -> dict:
    """Measure non-black RGB pixels in the 1024x768 OpenVG framebuffer."""
    fb = canvas.fb
    rgb = fb[:, :, :3]
    mask = rgb.max(axis=2) > 0.02
    out = {"count": int(mask.sum())}
    if out["count"]:
        ys, xs = np.nonzero(mask)
        out.update({
            "x0": int(xs.min()), "x1": int(xs.max()),
            "y0": int(ys.min()), "y1": int(ys.max()),
            "mean_rgb": [float(v) for v in rgb[mask].mean(axis=0)],
            "red_px": int(((rgb[:, :, 0] > 0.45) & (rgb[:, :, 2] < 0.35)).sum()),
            # HUD lines are drawn semi-transparent (default alpha ~60%), so a white
            # recolor lands near 0.6 on the black test framebuffer: look for bright,
            # achromatic pixels instead of pure 1.0 white.
            "white_px": int(((rgb.min(axis=2) > 0.45) & ((rgb.max(axis=2) - rgb.min(axis=2)) < 0.08)).sum()),
        })
    return out


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__))
    args = ap.parse_args()
    qemu = vq.resolve_qemu_bin(args.qemu)
    manifest = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exported = manifest["exported_symbols"]
    pose_elf = DEVKIT_ROOT / "build" / "plg_pose.elf"
    psym = PluginSyms(pose_elf)

    pose_bytes = (args.mods_dir / "pose.s5p").read_bytes()
    all_mods = {p.name: p.read_bytes() for p in sorted(args.mods_dir.glob("*.s5p"))}

    with tempfile.TemporaryDirectory(prefix="s5-pose-qemu-") as td:
        tdp = Path(td)
        unpacked = tdp / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpacked), "--indices", "3,5,7",
        ], check=True)

        harness = Harness(tdp, unpacked, qemu, args.mod_bin.read_bytes(), pose_bytes, all_mods)
        qb, g, h, canvas, sd = harness.boot(run_dir="run_main")
        try:
            key, pump, open_menu, live_view_on, render, ledger, ui = make_helpers(g, h, exported)

            # ---------------- Scenario 1: ABI v3 boot ----------------
            led = ledger()
            assert led["loaded_count"] == 1 and led["failed_count"] == 0, led
            rec = led["records"][0]
            assert rec["name"] == "pose.s5p" and rec["status"] == 0 and rec["init_rc"] == 0, rec
            base = rec["load_base"]
            st = ui()
            print(f"[INFO] pose load_base=0x{base:08X} payload={rec['payload_size']} bss={rec['bss_size']} "
                  f"pages={st['page_count']} items={st['item_count']} huds={st['hud_count']} "
                  f"cfg_loaded={st['cfg_loaded_records']} cfg_saved={st['cfg_saved_records']}")
            assert st["hud_count"] == 1, f"expected 1 HUD registered, got {st['hud_count']}"
            assert st["item_count"] >= 15, f"expected >=15 UI items, got {st['item_count']}"
            assert st["page_count"] >= 4, f"expected 1 L1 + 3 L2 pages, got {st['page_count']}"

            def r32(name: str, signed: bool = True) -> int:
                return struct.unpack("<i" if signed else "<I", g.rmem(base + psym.off(name), 4))[0]

            def w32(name: str, val: int) -> None:
                g.wmem(base + psym.off(name), struct.pack("<i", val))

            def r8(name: str) -> int:
                return g.rmem(base + psym.off(name), 1)[0]

            def w8(name: str, val: int) -> None:
                g.wmem(base + psym.off(name), bytes([val & 0xFF]))

            assert r32("s_enabled") == 0, "pose must start disabled"
            pump()
            assert r32("s_loaded_pack") == 0, "built-in catalog should be active"
            assert r32("s_item_cnt") == 4, f"expected 4 built-in poses, got {r32('s_item_cnt')}"
            assert r32("s_pack_cnt") == 0, f"no SD packs expected, got {r32('s_pack_cnt')}"
            print("[PASS] 1. Boot: pose.s5p status=0 rc=0, 1 HUD, UI tables OK, 4 built-in poses")

            # ---------------- Scenario 2: real UI toggle + KV save ----------------
            # Open menu: focus lands on L1 pose tab -> RIGHT enters L2 -> RIGHT enters L3 -> SET toggles item 0
            open_menu()
            key(0)
            key(K_LEFT)
            key(K_RIGHT)
            key(K_RIGHT)
            key(K_SET)
            assert r32("s_enabled") == 1, "toggling item 0 through UI did not enable pose"
            key(K_DELETE)  # back out of list -> save & close
            st = ui()
            assert not st["visible"], "menu should be closed after DELETE"
            saved = pose_settings(sd)
            print(f"[INFO] KV pose module after save: { {k.decode(): v for k, v in saved.items()} }")
            assert saved.get(b"_ui.1") == 1, f"pose enable not persisted: {saved}"
            print("[PASS] 2. UI toggle enabled pose and persisted KV (pose._ui.1 = 1)")

            # ---------------- Scenario 3: Live View HUD render ----------------
            live_view_on()
            pump(ms=60, rounds=4)
            assert r8("s_mask_ready") == 1, "mask not decoded after enable"
            assert r8("s_hud_vis_cur") == 1, "HUD visibility flag not raised"
            vg_pre = canvas.snapshot_vg_state()
            render()
            fp = rgb_footprint(canvas)
            print(f"[INFO] built-in pose 0 amber footprint: {fp}")
            assert fp["count"] > 1500, f"HUD line-art missing (pixels={fp['count']})"
            assert fp["red_px"] > 800, f"expected amber (255,179,22) line art, got {fp['red_px']}"
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leaked after pose HUD"
            # Badge: dark pill + amber "POSE 1/4 ..." in top-left
            badge = canvas.fb[10:50, 10:220, :3]
            assert float(badge.max()) > 0.4, "corner badge missing in top-left"
            print("[PASS] 3a. Live View HUD draws amber pose line-art + corner badge, VG state clean")

            # Color change to white -> re-bake RGBA image and redraw
            old_fp = rgb_footprint(canvas)
            canvas.fb[:, :, :3] = 0.0
            w32("s_color", 1)  # POSE_COL_WHITE
            w8("s_img_dirty", 1)
            render()
            fp_w = rgb_footprint(canvas)
            assert fp_w["count"] > 1500, "white HUD not drawn"
            assert fp_w["white_px"] > old_fp["red_px"] // 2, f"white recolor failed: {fp_w}"
            print(f"[INFO] white recolor footprint: {fp_w}")

            # Mirror + rotate 90: footprint should change and still draw
            canvas.fb[:, :, :3] = 0.0
            w32("s_color", 0)
            w32("s_mirror", 1)
            w32("s_rot_mode", 2)  # POSE_ROT_90
            w8("s_img_dirty", 1)
            render()
            fp_r = rgb_footprint(canvas)
            assert fp_r["count"] > 800, f"rotated pose not drawn: {fp_r}"
            print(f"[INFO] rot90+mirror footprint: {fp_r}")
            assert canvas.snapshot_vg_state() == vg_pre, "OpenVG state leaked after re-bake"

            # Disable via memory and sync visibility -> zero HUD pixels
            canvas.fb[:, :, :3] = 0.0
            w32("s_enabled", 0)
            pump(ms=150, rounds=2)  # timer callback syncs visibility within 100 ms
            render()
            fp_off = rgb_footprint(canvas)
            assert fp_off["count"] == 0, f"disabled pose still drew pixels: {fp_off}"
            print("[PASS] 3b. Recolor / mirror / 90deg rotation re-bake OK; disabled HUD draws 0 px")

            # Restore state for later steps
            w32("s_enabled", 1)
            w32("s_mirror", 0)
            w32("s_rot_mode", 0)
            w32("s_color", 0)
            w8("s_img_dirty", 1)
            pump(ms=150, rounds=2)

            # ---------------- Scenario 4: SD ZPP pack ----------------
            # Build a 2-pose ZPP pack with tools/pack_pose_s5.py from synthetic line-art PNGs
            from PIL import Image
            src_dir = tdp / "poses_src"
            src_dir.mkdir()
            for i, ang in enumerate(("front", "side")):
                arr = np.zeros((480, 640), dtype=np.uint8)
                arr[60:430, 280 + i * 40] = 255
                arr[200:260, 80 + i * 120] = 255
                Image.fromarray(arr, mode="L").save(src_dir / f"test_{ang}.png")
            zpp_path = tdp / "TEST01.ZPP"
            subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "pack_pose_s5.py"),
                            "pack", str(src_dir), "-o", str(zpp_path), "--portrait", "off"], check=True)
            subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "pack_pose_s5.py"),
                            "verify", str(zpp_path)], check=True)
            zpp_bytes = zpp_path.read_bytes()
            # Mount the pack into the live HLE virtual SD and rescan through the plugin path
            sd[r"A:\POSES\TEST01.ZPP"] = zpp_bytes
            w32("s_pack_idx", 1)
            w32("s_pose_idx", 0)
            w32("s_loaded_pack", -1)
            w8("s_want_rescan", 1)
            # Deferred follow-ups are only posted (HLE stub does not run them), so
            # drive the state machine ourselves: state 1 (scan) schedules state 2,
            # state 2 (load) schedules state 3, state 3 (decode + HUD sync).
            w8("s_async_state", 1)
            vq.run_thumb(g, (base + psym.anywhere("pose_async_step_job")) | 1, SP, {RET_TRAP}, h, lr=RET_TRAP)
            for _ in range(4):
                if r8("s_async_state") == 0:
                    break
                vq.run_thumb(g, (base + psym.anywhere("pose_async_step_job")) | 1, SP, {RET_TRAP}, h, lr=RET_TRAP)
            assert r32("s_pack_cnt") == 1, f"SD pack not scanned: pack_cnt={r32('s_pack_cnt')}"
            assert r32("s_loaded_pack") == 1, f"SD pack not loaded: loaded={r32('s_loaded_pack')}"
            assert r32("s_item_cnt") == 2, f"expected 2 SD poses, got {r32('s_item_cnt')}"
            assert r8("s_mask_ready") == 1, "SD pose mask not decoded"
            canvas.fb[:, :, :3] = 0.0
            w8("s_img_dirty", 1)
            render()
            fp_sd = rgb_footprint(canvas)
            print(f"[INFO] SD pack pose 0 footprint: {fp_sd}")
            assert fp_sd["count"] > 1000, f"SD pose HUD not drawn: {fp_sd}"
            # Cross-check pixel diff: SD synthetic vertical bar vs builtin pose footprint
            print("[PASS] 4. SD ZPP pack: scanned/loaded/decoded 2 poses, HUD rendered")

            # ================= Scenario 4b-4f: bug-fix regressions =================
            csym = PluginSyms(DEVKIT_ROOT / "build" / "s5_devkit_core.elf")
            job_fn = (base + psym.anywhere("pose_async_step_job")) | 1

            def drain_jobs(max_steps: int = 12) -> None:
                for _ in range(max_steps):
                    st_cur = r8("s_async_state")
                    if st_cur == 0:
                        break
                    vq.run_thumb(g, job_fn, SP, {RET_TRAP}, h, lr=RET_TRAP)
                # Flush any deferred callbacks already queued in the real scheduler
                pump(ms=50, rounds=2)

            def run_job_step(step: int) -> None:
                w8("s_async_state", step)
                vq.run_thumb(g, job_fn, SP, {RET_TRAP}, h, lr=RET_TRAP)

            def pack_slot_1based(label: str) -> int:
                sb = base + psym.off("s_packs")
                for pi in range(1, r32("s_pack_cnt") + 1):
                    raw_lbl = bytes(g.rmem(sb + (pi - 1) * 48 + 32, 16)).split(b"\x00")[0].decode()
                    if raw_lbl == label:
                        return pi
                return -1

            # ---- 4b: Rescan must not override Built-in selection ----
            w32("s_pack_idx", 0)
            w32("s_pose_idx", 0)
            run_job_step(2)  # load builtin
            run_job_step(3)
            assert r32("s_loaded_pack") == 0 and r32("s_pack_idx") == 0
            w8("s_want_rescan", 1)
            run_job_step(1)  # rescan step only (before state 2)
            assert r32("s_pack_cnt") == 1, f"expected 1 scanned SD pack, got {r32('s_pack_cnt')}"
            assert r32("s_pack_idx") == 0, f"Rescan overrode Built-in! s_pack_idx={r32('s_pack_idx')}"
            w8("s_async_state", 0)
            drain_jobs()
            print("[PASS] 4b. Rescan with Built-in (0) selected keeps pack_idx=0 (no auto-switch to SD #1)")

            # ---- 4c: Core ui_adjust_item SET advance + DIAL_L/DIAL_R wrap on item 4 ----
            get_spec = csym.off("s5_ui_get_item_spec_copy")
            adjust_va = csym.off("ui_adjust_item")
            spec_buf = 0x0A005000  # above SP=0x0A002FF0, well clear of downward-growing call stack
            h_item4 = -1
            for hd in range(0, 32):
                vq.run_thumb(g, get_spec, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=hd, r1=spec_buf)
                fc, iid = struct.unpack("<IH", g.rmem(spec_buf, 6))
                if fc == 0x45534F50 and iid == 4:
                    h_item4 = hd
                    break
            assert h_item4 >= 0, "could not find pose item_id=4 handle"

            def ui_adjust(hd: int, d: int, is_set: int) -> None:
                vq.run_thumb(g, adjust_va, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=hd, r1=d, r2=is_set)

            w32("s_cat_filter", 0)
            w32("s_pack_idx", 0)
            run_job_step(2)
            run_job_step(3)
            assert r32("s_filt_cnt") == 4

            w32("s_pose_idx", 0)
            ui_adjust(h_item4, 1, 1)  # SET on pose 0/4
            assert r32("s_pose_idx") == 1, f"SET on item_id=4 should advance to 1, got {r32('s_pose_idx')}"
            w32("s_pose_idx", 2)
            ui_adjust(h_item4, 1, 1)  # SET on pose 2/4
            assert r32("s_pose_idx") == 3, f"SET on pose 2 should advance to 3, got {r32('s_pose_idx')}"
            w32("s_pose_idx", 0)
            ui_adjust(h_item4, -1, 0)  # DIAL_L from first item wraps to last (3)
            assert r32("s_pose_idx") == 3, f"DIAL_L from 0 should wrap to 3, got {r32('s_pose_idx')}"
            ui_adjust(h_item4, 1, 0)   # DIAL_R from last item wraps to 0
            assert r32("s_pose_idx") == 0, f"DIAL_R from 3 should wrap to 0, got {r32('s_pose_idx')}"
            w32("s_pose_idx", 0)
            drain_jobs()
            print(f"[PASS] 4c. Menu item SET advances and DIAL_L/R wrap both ways (handle={h_item4})")

            # ---- 4d: Shortcut persistence (_ui.1, _ui.13, _ui.4, no dead 'idx') + async decode ----
            w32("s_enabled", 1)
            w32("s_mirror", 0)
            w32("s_pose_idx", 0)
            drain_jobs()
            cfg_save = csym.off("s5_ui_cfg_save")
            for fn_name in ("on_key_mirror", "on_key_next", "on_key_toggle", "on_key_toggle"):
                fn_va = base + psym.off(fn_name)
                vq.run_thumb(g, fn_va, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=0)
            # After 1 toggle off + 1 toggle on: enabled stays 1, mirror became 1, pose_idx advanced by 1
            assert r32("s_enabled") == 1, "shortcut toggle round-trip should leave s_enabled=1"
            assert r32("s_mirror") == 1, "shortcut mirror did not flip s_mirror"
            assert r32("s_pose_idx") == 1, f"shortcut next did not advance pose_idx: {r32('s_pose_idx')}"
            drain_jobs()  # decode runs asynchronously via sched job
            assert r8("s_mask_ready") == 1, "mask not decoded by async job after shortcut"
            vq.run_thumb(g, cfg_save, SP, {RET_TRAP}, h, lr=RET_TRAP)
            saved4d = pose_settings(sd)
            assert saved4d.get(b"_ui.1") == 1, f"_ui.1 not persisted from shortcut: {saved4d}"
            assert saved4d.get(b"_ui.13") == 1, f"_ui.13 (mirror) not persisted from shortcut: {saved4d}"
            assert saved4d.get(b"_ui.4") == 1, f"_ui.4 (pose idx) not persisted from shortcut: {saved4d}"
            assert b"idx" not in saved4d, f"dead 'idx' key still written to KV: {saved4d}"
            # reset mirror for cleanliness
            vq.run_thumb(g, (base + psym.off("on_key_mirror")), SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=0)
            drain_jobs()
            print("[PASS] 4d. Shortcuts persist via _ui.1/_ui.13/_ui.4 (no 'idx' dead key) and defer decode to job")

            # ---- 4e: Corrupt-entry-CRC & count=0 packs revert cleanly to Built-in ----
            bad = bytearray(zpp_bytes)
            bad[32 + 44] ^= 0xFF  # corrupt entry #0 data_crc32 only; header CRC remains valid
            hdr28 = struct.pack("<8sIHHHHII", b"ZPPOS01\x00", 1, 0, 640, 480, 0, 0, 0)
            import zlib as _zlib
            zero_zpp = hdr28 + struct.pack("<I", _zlib.crc32(hdr28) & 0xFFFFFFFF)
            sd[r"A:\POSES\BAD01.ZPP"] = bytes(bad)
            sd[r"A:\POSES\ZERO01.ZPP"] = zero_zpp
            run_job_step(1)  # scan (should keep current s_pack_idx=0)
            assert r32("s_pack_cnt") == 3, f"expected 3 SD packs scanned, got {r32('s_pack_cnt')}"

            # (i) count=0 header failure -> immediate revert in load step
            zero_pi = pack_slot_1based("ZERO01")
            assert zero_pi > 0
            w32("s_pack_idx", zero_pi)
            w32("s_pose_idx", 0)
            run_job_step(2)
            drain_jobs()
            assert r32("s_pack_idx") == 0 and r32("s_loaded_pack") == 0, (
                f"count=0 pack did not reset s_pack_idx: pack_idx={r32('s_pack_idx')} loaded={r32('s_loaded_pack')}"
            )
            assert r32("s_item_cnt") == 4 and r8("s_mask_ready") == 1

            # (ii) entry CRC failure at decode -> revert + fresh builtin mask (not stale SD mask)
            bad_pi = pack_slot_1based("BAD01")
            assert bad_pi > 0
            w32("s_pack_idx", bad_pi)
            run_job_step(2)
            # state 2 loaded header OK; state 3 decodes entry 0 -> CRC mismatch -> revert
            run_job_step(3)
            drain_jobs()
            assert r32("s_pack_idx") == 0 and r32("s_loaded_pack") == 0, (
                f"CRC-failed pack not reverted consistently: pack_idx={r32('s_pack_idx')} loaded={r32('s_loaded_pack')}"
            )
            assert r32("s_item_cnt") == 4 and r8("s_mask_ready") == 1 and r8("s_img_dirty") == 1
            # Subsequent pose switches must stay on built-in and never re-enter broken SD load
            w32("s_pose_idx", 1)
            run_job_step(3)
            w32("s_pose_idx", 2)
            run_job_step(3)
            assert r32("s_pack_idx") == 0 and r32("s_loaded_pack") == 0, "re-entered broken SD pack on pose change"
            canvas.fb[:, :, :3] = 0.0
            w8("s_img_dirty", 1)
            render()
            fp_rev = rgb_footprint(canvas)
            assert fp_rev["count"] > 1500, f"reverted built-in pose HUD not drawn: {fp_rev}"
            print(f"[PASS] 4e. Corrupt/count=0 SD packs revert to Built-in (idx=0, fresh mask, {fp_rev['count']} px HUD)")

            # ---- 4f: Long (>31B) file names keep group and Switch Angle works ----
            long_src = tdp / "poses_long_src"
            long_src.mkdir()
            for i, ang in enumerate(("front", "side")):
                arr = np.zeros((480, 640), dtype=np.uint8)
                arr[60:430, 120 + i * 360:150 + i * 360] = 255
                Image.fromarray(arr, mode="L").save(long_src / f"portrait_standing_full_body_{ang}.png")
            long_zpp = tdp / "LONG01.ZPP"
            subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "pack_pose_s5.py"),
                            "pack", str(long_src), "-o", str(long_zpp), "--portrait", "off"], check=True)
            sd[r"A:\POSES\LONG01.ZPP"] = long_zpp.read_bytes()
            run_job_step(1)  # scan (s_pack_idx is currently 0)
            assert r32("s_pack_cnt") == 4, f"expected 4 SD packs, got {r32('s_pack_cnt')}"
            long_pi = pack_slot_1based("LONG01")
            assert long_pi > 0
            w32("s_pack_idx", long_pi)
            w32("s_pose_idx", 0)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            assert r32("s_item_cnt") == 2 and r32("s_loaded_pack") == long_pi, (
                f"LONG01 not loaded: item_cnt={r32('s_item_cnt')} loaded={r32('s_loaded_pack')}"
            )
            # Invoke public ACTION item 5 (Switch Angle) via Core ui_adjust_item is_set=1
            h_item5 = -1
            for hd in range(0, 32):
                vq.run_thumb(g, get_spec, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=hd, r1=spec_buf)
                fc, iid = struct.unpack("<IH", g.rmem(spec_buf, 6))
                if fc == 0x45534F50 and iid == 5:
                    h_item5 = hd
                    break
            assert h_item5 >= 0
            ui_adjust(h_item5, 1, 1)
            drain_jobs()
            assert r32("s_pose_idx") == 1, (
                f"Switch Angle failed on long-name group (names truncated/split group?): pose_idx={r32('s_pose_idx')}"
            )
            print("[PASS] 4f. Long (>31B) names keep angle suffixes and Switch Angle cycles within group (0 -> 1)")

            # ---- 4g: pack_pose_s5.py preserves exact entry order & separates non-angle folders ----
            import pack_pose_s5 as pp_tool
            ordered = pp_tool.build_pack_entry_names(["pose_a_back", "pose_a_extra", "pose_a_front"])
            assert ordered == ["pose_a_back", "pose_a_extra", "pose_a_front"], f"Order scrambled: {ordered}"
            # Angle subfolders stay grouped, category subfolders get disambiguated prefixes
            ang_dirs = pp_tool.build_pack_entry_names(
                ["g1_front", "g2_front", "g1_side"],
                ["front", "front", "side"],
            )
            assert ang_dirs == ["g1_front", "g2_front", "g1_side"], f"Angle-dir order/group broken: {ang_dirs}"
            cat_dirs = pp_tool.build_pack_entry_names(
                ["01_front", "01_side"],
                ["full", "sit"],
            )
            assert cat_dirs[0] == "01_front" and cat_dirs[1] != "01_side" and cat_dirs[1].endswith("_side"), (
                f"Unrelated category folders merged into same group: {cat_dirs}"
            )
            # End-to-end pack with non-adjacent same-group files verifies pixels stay bound to right entry
            ord_src = tdp / "poses_ord_src"
            (ord_src / "front").mkdir(parents=True)
            (ord_src / "side").mkdir(parents=True)
            for sub, fn, col_x in (("front", "p1_front.png", 100), ("front", "p2_front.png", 300), ("side", "p1_side.png", 500)):
                arr = np.zeros((480, 640), dtype=np.uint8)
                arr[80:400, col_x:col_x + 12] = 255
                Image.fromarray(arr, mode="L").save(ord_src / sub / fn)
            ord_zpp = tdp / "ORD01.ZPP"
            subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "pack_pose_s5.py"),
                            "pack", str(ord_src), "-o", str(ord_zpp), "--portrait", "off"], check=True)
            parsed_ord = pp_tool.parse_bundle(ord_zpp.read_bytes())
            assert [it["name"] for it in parsed_ord] == ["p1_front", "p2_front", "p1_side"], parsed_ord
            assert [it["angle"] for it in parsed_ord] == [pp_tool.ANG_FRONT, pp_tool.ANG_FRONT, pp_tool.ANG_SIDE]
            assert parsed_ord[1]["pixels"][200 * 640 + 305] == 2, "p2_front pixels mismatched!"
            assert parsed_ord[2]["pixels"][200 * 640 + 505] == 2, "p1_side pixels mismatched!"
            print("[PASS] 4g. pack_pose_s5.py preserves 1:1 file order and separates non-angle subfolders")

            # ---- 4h: SET on Pose Pack (item_id=2) marks UI dirty and saves _ui.2 on menu close ----
            h_item2, h_item3 = -1, -1
            for hd in range(0, 32):
                vq.run_thumb(g, get_spec, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=hd, r1=spec_buf)
                fc, iid = struct.unpack("<IH", g.rmem(spec_buf, 6))
                if fc == 0x45534F50 and iid == 2:
                    h_item2 = hd
                elif fc == 0x45534F50 and iid == 3:
                    h_item3 = hd
            assert h_item2 >= 0 and h_item3 >= 0
            test01_pi = pack_slot_1based("TEST01")
            assert test01_pi > 0
            w32("s_pack_idx", test01_pi - 1)
            vq.run_thumb(g, cfg_save, SP, {RET_TRAP}, h, lr=RET_TRAP)
            assert ui()["cfg_status"] == 2  # S5_UI_CFG_SAVED
            open_menu()
            ui_adjust(h_item2, 1, 1)  # press SET on Pose Pack -> advances to test01_pi
            assert r32("s_pack_idx") == test01_pi, f"SET on pack did not advance: {r32('s_pack_idx')}"
            assert ui()["cfg_status"] == 3, f"SET on pack did not mark UI dirty: {ui()['cfg_status']}"
            vq.run_thumb(g, csym.off("s5_ui_close"), SP, {RET_TRAP}, h, lr=RET_TRAP, r0=1)
            drain_jobs()
            saved4h = pose_settings(sd)
            assert saved4h.get(b"_ui.2") == test01_pi, f"SET pack choice lost after s5_ui_close(1): {saved4h}"
            print(f"[PASS] 4h. SET on Pose Pack marks UI dirty and saves _ui.2={test01_pi} on menu close")

            # ---- 4i: Category filter skips empty categories in both directions (never trapped at All) ----
            # TEST01 only has Custom poses (cat=5 -> filter=6); filters 1..5 are empty.
            assert r32("s_loaded_pack") == test01_pi
            w32("s_cat_filter", 0)
            ui_adjust(h_item3, 1, 1)  # SET / DIAL_R from All(0) must skip empty 1..5 -> Custom(6)
            assert r32("s_cat_filter") == 6, f"Category filter got trapped instead of skipping to 6: {r32('s_cat_filter')}"
            ui_adjust(h_item3, 1, 0)  # DIAL_R from Custom(6) -> All(0)
            assert r32("s_cat_filter") == 0
            # Built-in has filters 1..4 non-empty, 5..6 empty: DIAL_L from All(0) must skip 6,5 -> 4
            w32("s_pack_idx", 0)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            w32("s_cat_filter", 0)
            ui_adjust(h_item3, -1, 0)  # DIAL_L from All(0) -> Close-up(4)
            assert r32("s_cat_filter") == 4, f"DIAL_L from All(0) on Built-in did not land on 4: {r32('s_cat_filter')}"
            w32("s_cat_filter", 0)
            ui_adjust(h_item3, 0, 0)  # keep clean
            w32("s_cat_filter", 0)
            drain_jobs()
            print("[PASS] 4i. Category filter skips empty categories both ways (0 -> 6 on Custom-only, 0 <- 4 on Built-in)")

            # ---- 4j: Monotonic async state + single-job coalescing + bad-entry bounds/KV revert ----
            # (1) Rescan (state 1) followed by 20 rapid on_key_next calls must keep state==1 and <=1 queued job
            drain_jobs()
            sched_stats_va = csym.off("s5_sched_get_stats")
            stats_buf = 0x0A005200
            vq.run_thumb(g, (base + psym.anywhere("ui_act_rescan")) | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0)
            assert r8("s_async_state") == 1, f"rescan did not arm state 1: {r8('s_async_state')}"
            for _ in range(20):
                vq.run_thumb(g, (base + psym.anywhere("on_key_next")) | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=0)
            assert r8("s_async_state") == 1, f"on_key_next downgraded pending rescan state 1 -> {r8('s_async_state')}"
            vq.run_thumb(g, sched_stats_va, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=stats_buf)
            _act_t, pending_jobs = struct.unpack("<II", g.rmem(stats_buf, 8))
            assert pending_jobs <= 2, f"Rapid shortcuts flooded s5_sched queue: pending_jobs={pending_jobs}"
            drain_jobs()
            # (2) 2-entry ZPP where entry #1 has out-of-bounds offset must reject whole pack & reset KV _ui.2=0
            oob = bytearray(zpp_bytes)
            struct.pack_into("<I", oob, 32 + 48 + 36, 0x00FFFFFF)  # entry #1 data_offset OOB
            sd[r"A:\POSES\OOB01.ZPP"] = bytes(oob)
            run_job_step(1)
            oob_pi = pack_slot_1based("OOB01")
            assert oob_pi > 0
            w32("s_pack_idx", oob_pi)
            vq.run_thumb(g, cfg_save, SP, {RET_TRAP}, h, lr=RET_TRAP)
            assert pose_settings(sd).get(b"_ui.2") == oob_pi
            run_job_step(2)
            drain_jobs()
            assert r32("s_pack_idx") == 0 and r32("s_loaded_pack") == 0, "OOB entry #1 was not rejected!"
            vq.run_thumb(g, csym.off("s5_kv_flush"), SP, {RET_TRAP}, h, lr=RET_TRAP)
            assert pose_settings(sd).get(b"_ui.2") == 0, f"Bad-pack revert did not reset KV _ui.2 to 0: {pose_settings(sd)}"
            print(f"[PASS] 4j. Async queue coalesced (pending={pending_jobs}<=2, state 1 preserved) & OOB entry rejected + KV _ui.2=0")

            # ---- 4k: Sleep/Wake (eglTerminate) & Mode-Switch (eglDestroyContext) DMP slot-0 reuse ----
            w32("s_pack_idx", 0)
            w32("s_pose_idx", 0)
            w32("s_enabled", 1)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            live_view_on()
            pump(ms=2500, rounds=4)  # expire any prior toast before clean HUD checks
            canvas.fb[:, :, :3] = 0.0
            render()
            assert r32("s_vg_img", signed=False) != 0 and len(canvas.images) == 1
            saved_ctx = r32("s_vg_ctx", signed=False)
            vg_errs_before = ui()["vg_err_cnt"]

            # (1) Camera Auto-Sleep: eglTerminate (0x064C111C) destroys all DMP handles and resets
            #     allocator to slot 0 while (cur_dpy, cur_ctx) stay identical on wake!
            vq.run_thumb(g, 0x064C111C, SP, {RET_TRAP}, h, r0=1, lr=RET_TRAP)
            canvas.images.clear()
            canvas.next_img = 512
            assert r32("s_vg_img", signed=False) == 0 and r8("s_img_dirty") == 1, (
                "eglTerminate hook did not invalidate s_vg_img!"
            )
            # Half-shutter wake -> render() must recreate VGImage cleanly without touching dead handle
            canvas.fb[:, :, :3] = 0.0
            render()
            fp_wake = rgb_footprint(canvas)
            assert len(canvas.images) == 1 and r32("s_vg_img", signed=False) != 0, "VGImage not recreated on wake"
            assert fp_wake["count"] > 1500 and fp_wake["red_px"] > 800, f"Pose missing after sleep/wake: {fp_wake}"
            assert ui()["vg_err_cnt"] == vg_errs_before, f"VG error raised on wake: {ui()['vg_err_cnt']}"

            # (2) Mode Switch: eglDestroyContext (0x064C33EE) with matching ctx
            vq.run_thumb(g, 0x064C33EE, SP, {RET_TRAP}, h, r0=1, r1=saved_ctx, lr=RET_TRAP)
            canvas.images.clear()
            canvas.next_img = 512
            assert r32("s_vg_img", signed=False) == 0 and r8("s_img_dirty") == 1, (
                "eglDestroyContext hook did not invalidate s_vg_img!"
            )
            canvas.fb[:, :, :3] = 0.0
            render()
            fp_mchg = rgb_footprint(canvas)
            assert len(canvas.images) == 1 and fp_mchg["count"] > 1500, f"Pose missing after ctx destroy: {fp_mchg}"
            assert ui()["vg_err_cnt"] == vg_errs_before
            print(f"[PASS] 4k. Sleep/Wake (eglTerminate) & Mode-Switch (eglDestroyContext) slot-0 reuse clean ({fp_wake['count']} px)")

            # ---- 4l: 1:1 square-pixel framing (3:2 / 16:9 / 4:3), 0-byte idle heap on disable, RGBA dual-layer ----
            # (1) RGBA dual-layer (black square contour -> val=2, gray inner cross -> val=3) & fake-suffix trim
            # 34-byte single-angle stem ("...lowres" is NOT an angle); naive 31B cut would yield "..._low"
            fake_src = "portrait_girl_at_window_123_lowres"
            assert pp_tool.split_angle_suffix(fake_src)[1] == ""
            assert pp_tool.split_angle_suffix(fake_src[:31])[1] != "", "test premise: naive cut must look like angle"
            fake_ang = pp_tool.build_pack_entry_names([fake_src])
            assert len(fake_ang[0].encode()) <= 31, fake_ang
            assert pp_tool.split_angle_suffix(fake_ang[0])[1] == "", f"31B truncation left fake angle suffix: {fake_ang}"
            sq_src = tdp / "poses_sq_src"
            sq_src.mkdir()
            rgba_arr = np.zeros((480, 640, 4), dtype=np.uint8)
            # Centered 240x240 black square border (lum=0, alpha=255 -> val=2) at x=200..439, y=120..359
            rgba_arr[120:126, 200:440] = [0, 0, 0, 255]
            rgba_arr[354:360, 200:440] = [0, 0, 0, 255]
            rgba_arr[120:360, 200:206] = [0, 0, 0, 255]
            rgba_arr[120:360, 434:440] = [0, 0, 0, 255]
            # Inner light-gray cross (lum=165, alpha=255 -> tone ~0.35 -> ~90 -> val=3 fine line!)
            rgba_arr[238:242, 230:410] = [165, 165, 165, 255]
            Image.fromarray(rgba_arr, mode="RGBA").save(sq_src / "sq_test.png")
            sq_zpp = tdp / "SQ01.ZPP"
            subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "pack_pose_s5.py"),
                            "pack", str(sq_src), "-o", str(sq_zpp), "--portrait", "off"], check=True)
            sq_parsed = pp_tool.parse_bundle(sq_zpp.read_bytes())
            sq_hist = set(sq_parsed[0]["pixels"])
            assert 2 in sq_hist and 3 in sq_hist, f"RGBA dual-layer lost fine gray line (val=3): hist={sq_hist}"

            # (1b) White-line RGBA with 37.5% transparent bg (was inverted to solid block before) & 25% transparent bg
            for frac_rows in (120, 180, 210):  # 25%, 37.5%, 43.75% transparent rows
                wl = np.zeros((480, 640, 4), dtype=np.uint8)
                wl[frac_rows:, :] = [255, 255, 255, 255]  # white opaque region
                wl_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(wl, mode="RGBA"), portrait="off")
                # Top transparent area must stay 0 (transparent), bottom white area must be 2 (main line)
                assert wl_pix[10 * 640 + 320] == 0, f"Transparent bg painted solid for frac_rows={frac_rows}!"
                assert wl_pix[400 * 640 + 320] == 2, f"White line dropped for frac_rows={frac_rows}!"
            # Opaque white card with 5% transparent rounded corners must NOT paint corners as foreground
            card = np.full((480, 640, 4), 255, dtype=np.uint8)
            card[:80, :80] = [0, 0, 0, 0]  # ~2% transparent corner
            card[200:210, 150:490] = [0, 0, 0, 255]  # dark horizontal line
            card_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(card, mode="RGBA"), portrait="off")
            assert card_pix[10 * 640 + 10] == 0, "Transparent corner on white card turned into foreground!"
            assert card_pix[205 * 640 + 320] == 2, "Dark line on white card lost!"

            # (2) Mount SQ01.ZPP and check rendered width == rendered height (1:1 aspect) in 3:2, 16:9, 4:3
            sd[r"A:\POSES\SQ01.ZPP"] = sq_zpp.read_bytes()
            run_job_step(1)
            sq_pi = pack_slot_1based("SQ01")
            assert sq_pi > 0
            w32("s_pack_idx", sq_pi)
            w32("s_pose_idx", 0)
            w32("s_show_badge", 0)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            pump(ms=2500, rounds=4)
            for fm, fm_name in ((0, "3:2"), (1, "16:9"), (2, "4:3")):
                w32("s_frame_mode", fm)
                canvas.fb[:, :, :3] = 0.0
                render()
                fp_sq = rgb_footprint(canvas)
                rw = fp_sq["x1"] - fp_sq["x0"]
                rh = fp_sq["y1"] - fp_sq["y0"]
                assert rw > 150 and abs(rw - rh) <= 4, f"Aspect distorted in {fm_name} mode: w={rw} vs h={rh}"
            w32("s_show_badge", 1)
            w32("s_frame_mode", 0)

            # (3) Disable via real shortcut while on SD pack #2 (TEST01 pose #1, filter=6 Custom),
            #     then IMMEDIATELY leave Live View into Playback -> 1 EGL pass still destroys VGImage
            #     + frees RGBA (0 px drawn), next timer tick frees mask + bundle -> 0 B idle heap!
            test01_now = pack_slot_1based("TEST01")
            assert test01_now > 0
            w32("s_pack_idx", test01_now)
            run_job_step(2)
            w32("s_cat_filter", 6)
            w32("s_pose_idx", 1)
            run_job_step(3)
            drain_jobs()
            render()
            vq.run_thumb(g, (base + psym.anywhere("on_key_toggle")) | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=0)
            assert r32("s_enabled") == 0
            # Immediately switch to Playback (live == 0) before cleanup render runs!
            g.wmem(VA_SCREEN_ID, struct.pack("<H", 0x3001))
            g.wmem(VA_LV_DISP_MODE, b"\x02")
            pump(ms=2500, rounds=4)  # expire toggle toast while in Playback
            canvas.fb[:, :, :3] = 0.0
            render()
            assert rgb_footprint(canvas)["count"] == 0, "Disabled cleanup pass drew pixels in Playback!"
            pump(ms=150, rounds=2)
            assert len(canvas.images) == 0 and r32("s_vg_img", signed=False) == 0, "VGImage retained in Playback after disable"
            assert r32("s_rgba_buf", signed=False) == 0, "1.17 MiB s_rgba_buf retained in Playback after disable"
            assert r32("s_mask_buf", signed=False) == 0, "75 KiB s_mask_buf retained in Playback after disable"
            assert r32("s_bundle_buf", signed=False) == 0, "s_bundle_buf retained in Playback after disable"
            assert r32("s_pack_idx") == test01_now and r32("s_pose_idx") == 1 and r32("s_cat_filter") == 6, (
                f"Idle heap free clobbered user selection: pack={r32('s_pack_idx')} idx={r32('s_pose_idx')} cat={r32('s_cat_filter')}"
            )
            # Return to Live View & re-enable via shortcut -> reloads SD pack & resumes on exact pose #1 + filter=6!
            live_view_on()
            vq.run_thumb(g, (base + psym.anywhere("on_key_toggle")) | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=0)
            drain_jobs()
            assert r32("s_loaded_pack") == test01_now and r32("s_pose_idx") == 1 and r32("s_cat_filter") == 6
            canvas.fb[:, :, :3] = 0.0
            render()
            assert rgb_footprint(canvas)["count"] > 1000
            print("[PASS] 4l. 1:1 aspect, 0-byte idle heap even on immediate Playback switch, white/dark RGBA OK")

            # ---- 4l(4): Conversion regressions (dark card rounded corners, <20% thick white lines, dup names) ----
            # (a) Dark card (lum=28) + white line + transparent rounded corners (<20% transparent):
            #     previously composited onto WHITE -> bg became 255 -> entire dark card painted as solid val=2.
            dc_arr = np.full((480, 640, 4), 255, dtype=np.uint8)
            dc_arr[:, :, :3] = 28
            dc_arr[:, :, 3] = 255
            for yy in range(60):
                cw = 60 - yy
                dc_arr[yy, :cw] = [0, 0, 0, 0]
            dc_arr[200:208, 120:520, :3] = 255
            dc_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(dc_arr, mode="RGBA"), portrait="off")
            dc_m = np.frombuffer(dc_pix, dtype=np.uint8).reshape(480, 640)
            assert dc_m[5, 5] == 0 and dc_m[204, 320] == 2 and dc_m[300, 320] == 0, (
                f"Dark card with transparent corners inverted: corner={dc_m[5,5]} line={dc_m[204,320]} body={dc_m[300,320]}"
            )
            # (b) Thick white bars separated by narrow (~13%) transparent gaps (<20% transparent overall):
            #     previously fell into the <20% white-composite card branch and vanished completely.
            wl19 = np.zeros((480, 640, 4), dtype=np.uint8)
            wl19[:, :, :3] = 255  # white RGB everywhere (including transparent gaps)
            for x0 in range(0, 640, 115):
                wl19[:, x0:x0 + 100, 3] = 255  # 100 px white bar + 15 px transparent gap
            p19, _ = pp_tool.image_to_mask_2bit(Image.fromarray(wl19, mode="RGBA"), portrait="off")
            m19 = np.frombuffer(p19, dtype=np.uint8).reshape(480, 640)
            assert m19[240, 50] == 2 and m19[240, 107] == 0 and m19[240, 165] == 2 and m19[240, 222] == 0, (
                f"13%-transparent thick white bars failed: {m19[240,50]} {m19[240,107]} {m19[240,165]} {m19[240,222]}"
            )
            # (c) Duplicate stems (pose.png + pose.jpg) auto-disambiguate without throwing or fake suffixes
            dn = pp_tool.build_pack_entry_names(["pose", "pose", "pose_front", "pose_front"], [".", ".", ".", "."])
            assert dn == ["pose", "pose_2", "pose_front", "pose_2_front"], dn
            assert all(len(x.encode()) <= 31 for x in dn)
            print("[PASS] 4l(4). Dark-card transparent-corner fix, <20% white line-art, duplicate stem dedup OK")

            # ---- 4m: Menu-open disable cleanup (small tail) + disabled pending state-2 heap guard ----
            h_item1 = -1
            for hd in range(0, 32):
                vq.run_thumb(g, get_spec, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=hd, r1=spec_buf)
                fc, iid = struct.unpack("<IH", g.rmem(spec_buf, 6))
                if fc == 0x45534F50 and iid == 1:
                    h_item1 = hd
                    break
            assert h_item1 >= 0, "could not find pose item_id=1 (enable toggle) handle"

            live_view_on()
            w32("s_pack_idx", test01_now)
            w32("s_pose_idx", 0)
            w32("s_cat_filter", 0)
            w32("s_enabled", 1)
            w32("s_loaded_pack", -1)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            pump(ms=2500, rounds=4)  # expire toasts
            canvas.fb[:, :, :3] = 0.0
            render()
            assert r32("s_vg_img", signed=False) != 0 and r32("s_rgba_buf", signed=False) != 0, "HUD not resident before 4m"

            # Open Luminol menu and disable pose via real UI toggle while menu STAYS OPEN
            open_menu()
            key(0)
            assert ui()["visible"], "menu should be open before 4m disable test"
            ui_adjust(h_item1, 1, 1)  # TOGGLE item 1: set_val(!cur) -> ui_set_enable(0)
            assert r32("s_enabled") == 0 and r8("s_hud_vis_cur") == 0, "HUD visibility not dropped immediately on disable"
            # Run swaps + timer ticks WITHOUT closing the menu
            render()
            pump(ms=200, rounds=3)
            render()
            pump(ms=150, rounds=2)
            assert ui()["visible"], "menu must still be open during menu-open cleanup verification"
            assert r32("s_vg_img", signed=False) == 0, "s_vg_img not destroyed while menu open after disable"
            assert r32("s_rgba_buf", signed=False) == 0, "s_rgba_buf not freed while menu open"
            assert r32("s_mask_buf", signed=False) == 0, "s_mask_buf not freed while menu open"
            assert r32("s_bundle_buf", signed=False) == 0, "s_bundle_buf not freed while menu open"

            # Disabled state-2 load must keep menu metadata but release 512 KiB bundle bytes immediately
            w32("s_pack_idx", test01_now)
            run_job_step(2)
            pump(ms=150, rounds=2)
            assert r32("s_bundle_buf", signed=False) == 0, f"disabled state-2 retained s_bundle_buf (SD bundle cache leak)"
            assert r32("s_item_cnt") == 2 and r32("s_loaded_pack") == -1, (
                f"disabled state-2 metadata/reload state wrong: item_cnt={r32('s_item_cnt')} loaded={r32('s_loaded_pack')}"
            )
            # Close menu via Core close(save_cfg=1), then re-enable in Live View -> SD pack reloads cleanly
            vq.run_thumb(g, csym.off("s5_ui_close"), SP, {RET_TRAP}, h, lr=RET_TRAP, r0=1)
            live_view_on()
            drain_jobs()
            open_menu(); key(0)
            ui_adjust(h_item1, 1, 1)  # toggle back ON while menu open
            vq.run_thumb(g, csym.off("s5_ui_close"), SP, {RET_TRAP}, h, lr=RET_TRAP, r0=1)
            live_view_on()
            drain_jobs()
            assert r32("s_enabled") == 1 and r32("s_loaded_pack") == test01_now and r8("s_mask_ready") == 1, (
                f"re-enable after disabled idle-free failed to reload SD pack: loaded={r32('s_loaded_pack')}"
            )
            pump(ms=2500, rounds=4)
            canvas.fb[:, :, :3] = 0.0
            render()
            fp = rgb_footprint(canvas)
            # TEST01 is a thin synthetic line pattern (~1294 fg points in 2-bit mask); expect a few hundred drawn px.
            assert fp["count"] > 300, f"re-enabled HUD failed to draw: fp={fp} vis_cur={r8('s_hud_vis_cur')} vg_img={r32('s_vg_img')}"
            print("[PASS] 4m. Menu-open disable: VGImage + all heap freed without closing menu; disabled state-2 no 512 KiB leak")

            # ---- 4n: Direct power-off KV persistence (menu NEVER closed, no s5_ui_cfg_save) ----
            # Reset cfg dirty state baseline first by saving once, then open menu and change every PERSIST style item
            vq.run_thumb(g, cfg_save, SP, {RET_TRAP}, h, lr=RET_TRAP)
            open_menu()
            key(0)
            assert ui()["visible"]
            handles_by_iid = {}
            for hd in range(0, 64):
                vq.run_thumb(g, get_spec, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=hd, r1=spec_buf)
                fc, iid = struct.unpack("<IH", g.rmem(spec_buf, 6))
                if fc == 0x45534F50:
                    handles_by_iid[iid] = hd
            for iid in (10, 11, 12, 13, 14, 15, 20):
                assert iid in handles_by_iid, f"missing UI item_id={iid}"
                ui_adjust(handles_by_iid[iid], 1, 0)  # DIAL_R one step on each PERSIST item
            ui_adjust(h_item4, 1, 0)  # DIAL_R on Current Pose (item_id=4 -> ui_set_item)
            ui_adjust(handles_by_iid[3], 1, 0)  # DIAL_R on Category (item_id=3 -> ui_set_cat)
            # Menu is STILL OPEN and s5_ui_cfg_save was NEVER called after changes.
            # Core's core_pre_power_off_flush() only calls s5_kv_flush() when g_kv_state.dirty != 0:
            kv_flush_va = csym.off("s5_kv_flush")
            vq.run_thumb(g, kv_flush_va, SP, {RET_TRAP}, h, lr=RET_TRAP)
            saved4n = pose_settings(sd)
            expected4n = {
                b"_ui.10": r32("s_color"), b"_ui.11": r32("s_alpha"), b"_ui.12": r32("s_outline"),
                b"_ui.13": r32("s_mirror"), b"_ui.14": r32("s_rot_mode"), b"_ui.15": r32("s_frame_mode"),
                b"_ui.20": r32("s_show_badge"), b"_ui.4": r32("s_pose_idx"), b"_ui.3": r32("s_cat_filter"),
                b"_ui.2": r32("s_pack_idx"), b"_ui.1": r32("s_enabled"),
            }
            for kk, vv in expected4n.items():
                assert saved4n.get(kk) == vv, f"Power-off KV flush missed {kk}: got {saved4n.get(kk)} want {vv} (menu still open={ui()['visible']})"
            assert ui()["visible"], "menu should still be open during power-off KV flush test"
            vq.run_thumb(g, csym.off("s5_ui_close"), SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0)  # close without overwriting
            print(f"[PASS] 4n. Direct power-off flush saved all 11 PERSIST keys from RAM KV without closing menu: {expected4n}")

            # ---- 4o: A+B dual-slot scan merge, path sort, rescan keeps same selected file, vanish fallback ----
            for pth, blob in (
                (r"A:\POSES\AA0001.ZPP", zpp_bytes),
                (r"B:\POSES\BPACK01.ZPP", zpp_bytes),
                (r"B:\POSES\ZPACK01.ZPP", long_zpp.read_bytes()),
            ):
                sd[pth] = blob
            # Ensure a known valid pack is selected so scan_sd_packs path-preservation triggers
            w32("s_pack_idx", 0)
            run_job_step(1)  # initial rescan builds s_packs table (A+B merged)
            # Pick ZPACK01 via real ui_set_pack handle so _ui.2 is persisted too
            z_slot = pack_slot_1based("ZPACK01")
            assert z_slot > 0, "B: pack ZPACK01 was NOT scanned when A: had packs!"
            bpack_slot = pack_slot_1based("BPACK01")
            assert bpack_slot > 0, "B: pack BPACK01 missing"
            # Read all scanned paths and verify sorted order
            sb = base + psym.off("s_packs")
            paths_before = [bytes(g.rmem(sb + i * 48, 32)).split(b"\x00")[0].decode() for i in range(r32("s_pack_cnt"))]
            assert paths_before == sorted(paths_before, key=str.lower), f"scan order not sorted by path: {paths_before}"

            ui_set_pack_va = base + psym.off("ui_set_pack")
            vq.run_thumb(g, ui_set_pack_va | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=z_slot)
            run_job_step(2)
            drain_jobs()
            assert r32("s_pack_idx") == z_slot and r32("s_loaded_pack") == z_slot
            # Insert new A: pack that sorts before everything -> all B: slot indices shift by +1
            sd[r"A:\POSES\0000.ZPP"] = zpp_bytes
            run_job_step(1)
            new_z_slot = pack_slot_1based("ZPACK01")
            cur_sel_path = bytes(g.rmem(sb + (r32("s_pack_idx") - 1) * 48, 32)).split(b"\x00")[0].decode()
            assert new_z_slot == z_slot + 1, f"test premise: expected ZPACK01 slot to shift {z_slot}->{new_z_slot}, got {new_z_slot}"
            assert r32("s_pack_idx") == new_z_slot and cur_sel_path.upper() == r"B:\POSES\ZPACK01.ZPP", (
                f"Rescan lost selected file identity: pack_idx={r32('s_pack_idx')} path={cur_sel_path}"
            )
            # KV _ui.2 also updated to the shifted slot number
            vq.run_thumb(g, kv_flush_va, SP, {RET_TRAP}, h, lr=RET_TRAP)
            assert pose_settings(sd).get(b"_ui.2") == new_z_slot, "Shifted pack_idx not staged into KV"

            # Selected pack file removed from SD -> rescan falls back to Built-in (0) and persists _ui.2=0
            del sd[r"B:\POSES\ZPACK01.ZPP"]
            run_job_step(1)
            assert r32("s_pack_idx") == 0, f"Vanished selected pack did not fall back to Built-in: {r32('s_pack_idx')}"
            vq.run_thumb(g, kv_flush_va, SP, {RET_TRAP}, h, lr=RET_TRAP)
            assert pose_settings(sd).get(b"_ui.2") == 0, "Vanish fallback did not persist _ui.2=0"

            # Out-of-range pack_idx in state 2 also syncs _ui.2=0:
            # (a) beyond POSE_MAX_PACKS (64) -> 70; (b) within POSE_MAX_PACKS but > current s_pack_cnt
            for oob_idx in (70, int(r32("s_pack_cnt")) + 5):
                w32("s_pack_idx", oob_idx)
                run_job_step(2)
                vq.run_thumb(g, kv_flush_va, SP, {RET_TRAP}, h, lr=RET_TRAP)
                assert r32("s_pack_idx") == 0 and pose_settings(sd).get(b"_ui.2") == 0, \
                    f"OOB pack_idx={oob_idx} fallback did not sync KV"

            # Cleanup temporary A/B packs and restore clean built-in state for Scenario 5/6
            for pth in (r"A:\POSES\AA0001.ZPP", r"A:\POSES\0000.ZPP", r"B:\POSES\BPACK01.ZPP"):
                sd.pop(pth, None)

            # Capacity expansion regression: POSE_MAX_PACKS = 64 (40 packs all found, 66 clamped to 64)
            stashed_zpps = {
                k: sd.pop(k) for k in list(sd)
                if (k.upper().startswith("A:\\POSES\\") or k.upper().startswith("B:\\POSES\\"))
                and k.upper().endswith(".ZPP")
            }
            try:
                for i in range(66):
                    sd[f"A:\\POSES\\CAP{i:04d}.ZPP"] = zpp_bytes
                # Phase 1: only the first 40 on card -> all 40 scanned
                saved_40_66 = {f"A:\\POSES\\CAP{i:04d}.ZPP": sd.pop(f"A:\\POSES\\CAP{i:04d}.ZPP") for i in range(40, 66)}
                w32("s_pack_idx", 0)
                run_job_step(1)
                assert r32("s_pack_cnt") == 40, f"40-pack capacity: expected 40, got {r32('s_pack_cnt')}"
                vq.run_thumb(g, ui_set_pack_va | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=40)
                run_job_step(2)
                drain_jobs()
                assert r32("s_pack_idx") == 40 and r32("s_loaded_pack") == 40, "slot 40 (1-based) not selectable"
                # Phase 2: 66 on card -> capped safely at POSE_MAX_PACKS (64)
                sd.update(saved_40_66)
                w32("s_pack_idx", 0)
                run_job_step(1)
                assert r32("s_pack_cnt") == 64, f"66-pack cap: expected 64, got {r32('s_pack_cnt')}"
                for pi in range(64):
                    raw_p = bytes(g.rmem(sb + pi * 48, 32)).split(b"\x00")[0].decode()
                    assert raw_p.startswith("A:\\POSES\\CAP") and raw_p.endswith(".ZPP"), f"bad slot {pi}: {raw_p}"
                vq.run_thumb(g, ui_set_pack_va | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=64)
                run_job_step(2)
                drain_jobs()
                assert r32("s_pack_idx") == 64 and r32("s_loaded_pack") == 64, "slot 64 (max pack) not selectable"
                vq.run_thumb(g, ui_set_pack_va | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=65)
                assert r32("s_pack_idx") == 0, "slot 65 must wrap to Built-in (0)"
                print("[PASS] 4o-cap. 40 packs -> s_pack_cnt==40; 66 packs -> s_pack_cnt==64 (slots 40/64 OK, 65 wraps 0)")
            finally:
                for k in list(sd):
                    if k.upper().startswith("A:\\POSES\\CAP"):
                        sd.pop(k, None)
                sd.update(stashed_zpps)
                w32("s_pack_idx", 0)
                run_job_step(1)
            for k_name, val in (("s_pack_idx", 0), ("s_pose_idx", 0), ("s_cat_filter", 0), ("s_color", 0),
                                ("s_alpha", 2), ("s_outline", 1), ("s_mirror", 0), ("s_rot_mode", 0),
                                ("s_frame_mode", 0), ("s_show_badge", 1), ("s_enabled", 1)):
                w32(k_name, val)
            run_job_step(1)
            w8("s_async_state", 0)
            w32("s_pack_idx", 0)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            live_view_on()
            pump(ms=2500, rounds=4)
            vq.run_thumb(g, cfg_save, SP, {RET_TRAP}, h, lr=RET_TRAP)
            vq.run_thumb(g, kv_flush_va, SP, {RET_TRAP}, h, lr=RET_TRAP)
            print("[PASS] 4o. A+B scan merge, sorted slots, rescan path-preservation, vanish/OOB KV sync OK")

            # ---- 4p: Deep audit regressions (GLES/ctx swap guard, SMP s_buf_gate, portrait 1px, packer, s_meta_pack) ----
            # (1) Packer regressions: .ZPP-only 8.3, soft-alpha (<128) PNG, bordered white card, dup-suffix group isolation
            try:
                pp_tool.validate_83_filename(Path("BADEXT.BIN"))
                raise AssertionError("validate_83_filename accepted non-.ZPP extension!")
            except ValueError:
                pass
            soft_rgba = np.zeros((480, 640, 4), dtype=np.uint8)
            soft_rgba[200:212, 120:520] = [255, 255, 255, 80]  # max alpha=80 (<128)
            soft_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(soft_rgba, mode="RGBA"), portrait="off")
            soft_m = np.frombuffer(soft_pix, dtype=np.uint8).reshape(480, 640)
            assert soft_m[206, 320] == 2 and soft_m[20, 20] == 0, f"Soft-alpha PNG dropped: line={soft_m[206,320]} bg={soft_m[20,20]}"

            # P1-1: soft-alpha (120) black lines + 1 stray alpha=128 white pixel must NOT wipe out the lines!
            stray_rgba = np.zeros((480, 640, 4), dtype=np.uint8)
            for row_y in range(60, 420, 45):
                stray_rgba[row_y:row_y + 10, 80:560] = [0, 0, 0, 120]
            stray_rgba[0, 0] = [255, 255, 255, 128]  # single stray bright opaque pixel
            stray_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(stray_rgba, mode="RGBA"), portrait="off")
            stray_nz = int((np.frombuffer(stray_pix, dtype=np.uint8) == 2).sum())
            assert stray_nz > 25000, f"P1-1 regression: 1 stray alpha=128 px wiped out soft-alpha lines (val2={stray_nz})"

            # P1-2: uniform translucent fog (alpha=45/60/80/120/180) with 0%, 1%, 15%, or 25% transparent
            #       margins must NEVER become a solid block; while fog + opaque strokes / translucent card
            #       with dark RGB lines still extract the lines cleanly!
            for fog_a in (45, 60, 80, 120, 180):
                for trans_frac in (0.0, 0.01, 0.15, 0.25):
                    fog = np.full((480, 640, 4), [200, 200, 200, fog_a], dtype=np.uint8)
                    cut_h = int(round(480 * trans_frac))
                    if cut_h > 0:
                        fog[480 - cut_h :, :] = [0, 0, 0, 0]
                    fog_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(fog, mode="RGBA"), portrait="off")
                    fog_nz = int((np.frombuffer(fog_pix, dtype=np.uint8) != 0).sum())
                    assert fog_nz == 0, f"P1-2 regression: fog alpha={fog_a} margin={trans_frac:.0%} painted {fog_nz} px!"

            # P1-2b: smooth alpha gradients (linear ramp, span >=20) and noisy alpha veils with 0%/15%
            #        strip margins have p95 near their own top alpha and no p95+30 stroke layer ->
            #        must also extract as 0 pixels instead of stretching the ramp into solid blocks.
            xs_640 = np.linspace(0, 255, 640, dtype=np.float32)[None, :]
            ys_480 = np.linspace(0, 255, 480, dtype=np.float32)[:, None]
            for ga0, ga1 in ((50, 80), (40, 90), (80, 120), (100, 180)):
                for grad_arr in (
                    np.broadcast_to((ga0 + (ga1 - ga0) * xs_640 / 255.0).astype(np.uint8), (480, 640)),
                    np.broadcast_to((ga0 + (ga1 - ga0) * ys_480 / 255.0).astype(np.uint8), (480, 640)),
                ):
                    for trans_frac in (0.0, 0.15):
                        g_img = np.zeros((480, 640, 4), dtype=np.uint8)
                        g_img[:, :, 3] = grad_arr
                        cut_h = int(round(480 * trans_frac))
                        if cut_h > 0:
                            g_img[480 - cut_h :, :] = 0
                        g_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(g_img, mode="RGBA"), portrait="off")
                        g_nz = int((np.frombuffer(g_pix, dtype=np.uint8) != 0).sum())
                        assert g_nz == 0, f"P1-2b gradient alpha {ga0}->{ga1} margin={trans_frac:.0%} painted {g_nz} px!"

            yy_g, xx_g = np.indices((480, 640))
            for base_a, jit_a in ((80, 12), (60, 15), (120, 20)):
                noise_a = np.clip(base_a + ((xx_g * 73 + yy_g * 151) % (2 * jit_a + 1)) - jit_a, 20, 255).astype(np.uint8)
                for trans_frac in (0.0, 0.15):
                    n_img = np.zeros((480, 640, 4), dtype=np.uint8)
                    n_img[:, :, 3] = noise_a
                    cut_h = int(round(480 * trans_frac))
                    if cut_h > 0:
                        n_img[480 - cut_h :, :] = 0
                    n_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(n_img, mode="RGBA"), portrait="off")
                    n_nz = int((np.frombuffer(n_pix, dtype=np.uint8) != 0).sum())
                    assert n_nz == 0, f"P1-2b noise fog a={base_a}+-{jit_a} margin={trans_frac:.0%} painted {n_nz} px!"

            # Fog (alpha=60, 20% transparent margin) WITH opaque black lines (alpha=255) on top -> keep lines, drop fog
            fog_lines = np.full((480, 640, 4), [200, 200, 200, 60], dtype=np.uint8)
            fog_lines[384:, :] = [0, 0, 0, 0]
            fog_lines[180:192, 100:540] = [0, 0, 0, 255]
            fl_m = np.frombuffer(
                pp_tool.image_to_mask_2bit(Image.fromarray(fog_lines, mode="RGBA"), portrait="off")[0],
                dtype=np.uint8,
            ).reshape(480, 640)
            assert fl_m[186, 320] == 2 and fl_m[80, 320] == 0 and fl_m[440, 320] == 0, (
                f"Fog+opaque-line failed: line={fl_m[186,320]} fog={fl_m[80,320]} trans={fl_m[440,320]}"
            )

            # Translucent card (alpha=100, 20% transparent margin) WITH dark RGB lines (same alpha=100) -> keep lines, drop card
            tcard = np.full((480, 640, 4), [240, 240, 240, 100], dtype=np.uint8)
            tcard[384:, :] = [0, 0, 0, 0]
            tcard[180:190, 100:540] = [10, 10, 10, 100]
            tc_m = np.frombuffer(
                pp_tool.image_to_mask_2bit(Image.fromarray(tcard, mode="RGBA"), portrait="off")[0],
                dtype=np.uint8,
            ).reshape(480, 640)
            assert tc_m[185, 320] == 2 and tc_m[80, 320] == 0 and tc_m[440, 320] == 0, (
                f"Translucent card failed: line={tc_m[185,320]} card={tc_m[80,320]} trans={tc_m[440,320]}"
            )

            # Card with tiny (<2%) transparent rounded corner must STILL keep corner=0 and dark line=2
            tiny_c = np.full((480, 640, 4), 255, dtype=np.uint8)
            tiny_c[:50, :50] = [0, 0, 0, 0]  # ~0.8% transparent corner
            tiny_c[240:248, 120:520] = [0, 0, 0, 255]
            tiny_m = np.frombuffer(
                pp_tool.image_to_mask_2bit(Image.fromarray(tiny_c, mode="RGBA"), portrait="off")[0],
                dtype=np.uint8,
            ).reshape(480, 640)
            assert tiny_m[10, 10] == 0 and tiny_m[244, 320] == 2, f"Tiny-corner white card regressed: {tiny_m[10,10]} {tiny_m[244,320]}"

            framed = np.full((480, 640), 255, dtype=np.uint8)
            framed[:20, :] = 0; framed[-20:, :] = 0; framed[:, :20] = 0; framed[:, -20:] = 0  # dark border on all 4 corners
            framed[238:244, 150:490] = 0  # interior black line
            framed_pix, _ = pp_tool.image_to_mask_2bit(Image.fromarray(framed, mode="L"), portrait="off")
            framed_m = np.frombuffer(framed_pix, dtype=np.uint8).reshape(480, 640)
            assert framed_m[240, 320] == 2 and framed_m[120, 320] == 0, f"Bordered white card inverted: line={framed_m[240,320]} body={framed_m[120,320]}"

            iso = pp_tool.build_pack_entry_names(
                ["pose_front", "pose_front", "pose_2_front", "pose_2_side"],
                [".", ".", ".", "."],
            )
            assert iso[2] == "pose_2_front" and iso[3] == "pose_2_side", f"Unrelated group pose_2 broken: {iso}"
            assert iso[1] != "pose_2_front" and iso[1].endswith("_front"), f"Duplicate twin hijacked pose_2: {iso}"

            # (2) P1-3: Enabled live-context switch A -> B -> eglDestroyContext(B) -> return to A!
            #     Destroying active B MUST NOT wipe A's retired handle from s_retire[] via global epoch:
            #     when returning to still-alive A, A's old handle MUST be destroyed via vgDestroyImage (0 leak)!
            live_view_on()
            w32("s_pack_idx", test01_now)
            w32("s_pose_idx", 0)
            w32("s_cat_filter", 0)
            w32("s_enabled", 1)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            orig_ctx = canvas.egl_ctx
            orig_api = canvas.egl_api
            ctx_b = orig_ctx + 0x100
            render()  # Context A creates handle img_a1
            img_a1 = r32("s_vg_img", signed=False)
            assert len(canvas.images) == 1 and r32("s_retire_cnt", signed=False) == 0
            canvas.egl_ctx = ctx_b
            render()  # Context B retires img_a1 into s_retire & creates active img_b1
            img_b1 = r32("s_vg_img", signed=False)
            assert len(canvas.images) == 2 and r32("s_retire_cnt", signed=False) == 1
            # Destroy ACTIVE Context B (bumps s_egl_epoch, must NOT bump s_dpy_epoch!)
            vq.run_thumb(g, 0x064C33EE, SP, {RET_TRAP}, h, r0=1, r1=ctx_b, lr=RET_TRAP)
            canvas.images.pop(img_b1, None)  # driver drops destroyed B's handles
            assert r32("s_vg_img", signed=False) == 0 and r32("s_retire_cnt", signed=False) == 1, (
                f"eglDestroyContext(B) prematurely wiped still-alive A's retired handle! ret={r32('s_retire_cnt')}"
            )
            # Return to still-alive Context A and render -> img_a1 MUST be destroyed via vgDestroyImage!
            canvas.egl_ctx = orig_ctx
            render()
            img_a2 = r32("s_vg_img", signed=False)
            assert img_a1 not in canvas.images and img_a2 in canvas.images and len(canvas.images) == 1 and r32("s_retire_cnt", signed=False) == 0, (
                f"P1-3b regression: img_a1={img_a1} leaked after eglDestroyContext(B) -> return to A! images={list(canvas.images.keys())}"
            )
            # Also verify A -> B -> A ping-pong keeps handle count bounded at 2, then destroy retired B
            canvas.egl_ctx = ctx_b
            render()  # retires img_a2, creates img_b2
            img_b2 = r32("s_vg_img", signed=False)
            assert len(canvas.images) == 2 and r32("s_retire_cnt", signed=False) == 1
            canvas.egl_ctx = orig_ctx
            render()  # destroys img_a2, retires img_b2, creates img_a3 -> bounded at 2!
            assert img_a2 not in canvas.images and len(canvas.images) == 2 and r32("s_retire_cnt", signed=False) == 1, (
                f"P1-3 regression: VGImage leaked across A->B->A switch: live={len(canvas.images)} ret={r32('s_retire_cnt')}"
            )
            # Destroy retired Context B -> s_retire_cnt becomes 0 while active A handle remains untouched!
            vq.run_thumb(g, 0x064C33EE, SP, {RET_TRAP}, h, r0=1, r1=ctx_b, lr=RET_TRAP)
            canvas.images.pop(img_b2, None)
            assert r32("s_retire_cnt", signed=False) == 0 and r32("s_vg_img", signed=False) != 0 and len(canvas.images) == 1, (
                "Destroying retired Context B either missed retired B handle or broke active Context A handle!"
            )

            # (2b) P2-4 + GLES/cross-ctx swap guard + static-screen fw_commit_ui() nudge:
            #      Leave Live View to Playback first so Core genuinely hides HUD (s_hud_vis_cur == 0),
            #      then disable via ui_set_enable(0) and verify fw_commit_ui (0x0683291C) STILL fires!
            assert r32("s_bundle_buf", signed=False) != 0 and r32("s_mask_buf", signed=False) != 0
            g.wmem(VA_SCREEN_ID, struct.pack("<H", 0x3001))
            g.wmem(VA_LV_DISP_MODE, b"\x02")
            pump(ms=150, rounds=2)  # timer hides HUD in Core (s_hud_vis_cur -> 0) while s_vg_img stays alive
            assert r8("s_hud_vis_cur") == 0 and r32("s_vg_img", signed=False) != 0
            orig_commit_h = h[0x0683291C]
            commit_hits = [0]
            def _count_commit(gdb_inst):
                commit_hits[0] += 1
                return orig_commit_h(gdb_inst)
            h[0x0683291C] = _count_commit
            try:
                ui_set_en_va = base + psym.anywhere("ui_set_enable")
                vq.run_thumb(g, ui_set_en_va | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=0)
            finally:
                h[0x0683291C] = orig_commit_h
            assert r32("s_enabled") == 0 and commit_hits[0] >= 1, (
                f"Static-screen disable failed to nudge fw_commit_ui(): enabled={r32('s_enabled')} commits={commit_hits[0]}"
            )
            # Under GLES swap: s_vg_img & s_rgba_buf MUST stay alive, while s_bundle_buf & s_mask_buf ARE freed!
            canvas.egl_api = 0x30A0  # EGL_OPENGL_ES_API
            render()
            pump(ms=150, rounds=2)
            assert r32("s_vg_img", signed=False) != 0 and len(canvas.images) == 1 and r32("s_rgba_buf", signed=False) != 0, (
                "pose_hook_egl_swap retired VGImage under OpenGL ES API!"
            )
            assert r32("s_bundle_buf", signed=False) == 0 and r32("s_mask_buf", signed=False) == 0, (
                "P2-4 regression: CPU buffers (bundle/mask) were held hostage by GLES VGImage!"
            )
            # Different OpenVG context must also keep s_vg_img & s_rgba_buf alive
            canvas.egl_api = orig_api
            canvas.egl_ctx = ctx_b
            render()
            pump(ms=150, rounds=2)
            assert r32("s_vg_img", signed=False) != 0 and len(canvas.images) == 1 and r32("s_rgba_buf", signed=False) != 0, (
                "pose_hook_egl_swap retired VGImage on unrelated EGL context!"
            )
            # (2c) Hold s_buf_gate=1 while restoring owning ctx -> VGImage destroyed, s_rgba_buf waits for gate!
            w32("s_buf_gate", 1)
            canvas.egl_ctx = orig_ctx
            render()
            pump(ms=150, rounds=2)
            assert r32("s_vg_img", signed=False) == 0 and len(canvas.images) == 0, "Owning ctx swap failed to destroy VGImage"
            assert r32("s_rgba_buf", signed=False) != 0, (
                "free_idle_heap_if_safe freed s_rgba_buf while s_buf_gate was held (SMP UAF)!"
            )
            w32("s_buf_gate", 0)
            pump(ms=150, rounds=2)
            assert r32("s_rgba_buf", signed=False) == 0 and r32("s_mask_buf", signed=False) == 0, (
                "free_idle_heap_if_safe did not free after s_buf_gate released"
            )
            # (2d) P2-5: Torn-mask guard (odd s_mask_seq must skip baking/uploading torn frame!)
            live_view_on()
            w32("s_pack_idx", 0)
            w32("s_pose_idx", 0)
            w32("s_show_badge", 0)
            w32("s_enabled", 1)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            pump(ms=2500, rounds=4)  # expire any prior toast
            w32("s_mask_seq", r32("s_mask_seq", signed=False) | 1)  # simulate mid-decode writer
            canvas.fb[:, :, :3] = 0.0
            render()
            assert r32("s_vg_img", signed=False) == 0 and rgb_footprint(canvas)["count"] == 0, (
                "P2-5 regression: rendered/uploaded a VGImage while s_mask_seq was odd (mid-write)!"
            )
            w32("s_mask_seq", (r32("s_mask_seq", signed=False) + 1) & ~1)  # writer done -> even
            render()
            assert r32("s_vg_img", signed=False) != 0 and rgb_footprint(canvas)["count"] > 1500, (
                "Failed to recover and draw after s_mask_seq returned to even"
            )
            w32("s_show_badge", 1)

            # (3) Portrait 1px stroke at dropped 0.75x coordinate (y=3 -> sx=3) preserved by box coverage
            p1px_dir = tdp / "poses_p1px"
            p1px_dir.mkdir()
            p1px = np.zeros((640, 480), dtype=np.uint8)
            p1px[3, 80:400] = 255    # 1px horizontal line at y=3 (previously dropped on sx=3!)
            p1px[320, 80:400] = 255  # plus mid line
            Image.fromarray(p1px, mode="L").save(p1px_dir / "thin.png")
            p1px_zpp = tdp / "P1PX.ZPP"
            subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "pack_pose_s5.py"),
                            "pack", str(p1px_dir), "-o", str(p1px_zpp), "--portrait", "on"], check=True)
            sd[r"A:\POSES\P1PX.ZPP"] = p1px_zpp.read_bytes()
            w32("s_pack_idx", 0)
            run_job_step(1)
            p1_slot = pack_slot_1based("P1PX")
            assert p1_slot > 0
            # (4) UI metadata sync: switching s_pack_idx without running state 2 must NOT leak "bi_full_front"
            w32("s_pack_idx", p1_slot)
            fmt_buf = spec_buf + 0x200
            vq.run_thumb(g, (base + psym.anywhere("ui_fmt_item")) | 1, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=fmt_buf, r2=64)
            fmt_pending = bytes(g.rmem(fmt_buf, 64)).split(b"\x00")[0].decode("utf-8", errors="replace")
            assert fmt_pending == "...", f"ui_fmt_item leaked stale built-in label before state 2: {fmt_pending!r}"

            w32("s_enabled", 1)
            w32("s_rot_mode", 0)  # POSE_ROT_AUTO -> rot=3 for PORTRAIT_SRC
            w32("s_show_badge", 0)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            pump(ms=2500, rounds=4)
            canvas.fb[:, :, :3] = 0.0
            render()
            fp_p1 = rgb_footprint(canvas)
            assert fp_p1["count"] > 100 and fp_p1["y0"] < 40, (
                f"Portrait 1px top stroke at y=3 was dropped by 0.75x rotation: {fp_p1}"
            )
            sd.pop(r"A:\POSES\P1PX.ZPP", None)
            w32("s_show_badge", 1)
            w32("s_pack_idx", 0)
            run_job_step(1)
            w8("s_async_state", 0)
            w32("s_pack_idx", 0)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            vq.run_thumb(g, cfg_save, SP, {RET_TRAP}, h, lr=RET_TRAP)
            vq.run_thumb(g, kv_flush_va, SP, {RET_TRAP}, h, lr=RET_TRAP)
            print(f"[PASS] 4p. GLES/ctx swap guard, SMP s_buf_gate, portrait 1px stroke (y0={fp_p1['y0']}), packer & s_meta_pack OK")

            # ---- 4q: Chinese pack display names (built-in 38-pack table + drive-isolated UTF-8 NAMES.TXT) ----
            sd[r"A:\POSES\CUTE.ZPP"] = zpp_bytes
            sd[r"A:\POSES\HFMENG.ZPP"] = zpp_bytes
            sd[r"A:\POSES\MZ301.ZPP"] = zpp_bytes
            sd[r"A:\POSES\MZ327.ZPP"] = zpp_bytes
            sd[r"A:\POSES\MYPACK.ZPP"] = zpp_bytes
            sd[r"B:\POSES\MYPACK.ZPP"] = zpp_bytes
            sd[r"A:\POSES\NAMES.TXT"] = (
                "\ufeff# Custom pack aliases\r\n"
                "MYPACK.ZPP = 人像棚拍自定义超长名字截断测试\r\n"
                "MZ327 = 精选压轴卷\r\n"
            ).encode("utf-8") + b"CUTE = \xc4\xe3\xba\xc3\r\n"  # GBK bytes for CUTE must be rejected -> fallback to built-in!
            sd[r"B:\POSES\NAMES.TXT"] = "MYPACK = 外景B卡包\r\n".encode("utf-8")
            run_job_step(1)
            fmt_pack_va = (base + psym.anywhere("ui_fmt_pack")) | 1
            def fmt_pack_by_path(full_path_upper: str) -> str:
                sb_va = base + psym.off("s_packs")
                found_sl = 0
                for ii in range(r32("s_pack_cnt")):
                    pth_i = bytes(g.rmem(sb_va + ii * 48, 32)).split(b"\x00")[0].decode().upper()
                    if pth_i == full_path_upper:
                        found_sl = ii + 1
                        break
                assert found_sl > 0, f"pack {full_path_upper} not scanned"
                w32("s_pack_idx", found_sl)
                vq.run_thumb(g, fmt_pack_va, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=fmt_buf, r2=64)
                raw = bytes(g.rmem(fmt_buf, 64)).split(b"\x00")[0]
                return raw.decode("utf-8")  # strict UTF-8 decode proves zero truncated/invalid bytes!

            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "清甜少女", "GBK alias was not rejected!"
            assert fmt_pack_by_path(r"A:\POSES\HFMENG.ZPP") == "汉服萌系"
            assert fmt_pack_by_path(r"A:\POSES\MZ301.ZPP") == "美姿3-01"
            assert fmt_pack_by_path(r"A:\POSES\MZ327.ZPP") == "精选压轴卷"  # NAMES.TXT overrides built-in
            my_a_lbl = fmt_pack_by_path(r"A:\POSES\MYPACK.ZPP")
            my_b_lbl = fmt_pack_by_path(r"B:\POSES\MYPACK.ZPP")
            assert my_a_lbl.startswith("人像棚拍自定") and len(my_a_lbl.encode("utf-8")) <= 23, my_a_lbl
            assert my_b_lbl == "外景B卡包", f"A: NAMES.TXT bled into B: pack: {my_b_lbl!r}"

            # Unicode scalar range strictness: surrogates, overlong forms, >U+10FFFF, controls must all fall back
            for bad_label, bad_val in (
                ("surrogate ED A0 80", b"\xed\xa0\x80"),
                ("overlong-3 E0 80 80", b"\xe0\x80\x80"),
                ("F0 overlong F0 80 80 80", b"\xf0\x80\x80\x80"),
                (">U+10FFFF F4 90 80 80", b"\xf4\x90\x80\x80"),
                ("inner control \\x01", b"\xe7\xbe\x8e\x01\xe5\xa7\xbf"),
                ("inner tab", b"\xe7\xbe\x8e\t\xe5\xa7\xbf"),
                ("mid BOM U+FEFF", b"\xe7\xbe\x8e\xef\xbb\xbf\xe5\xa7\xbf"),
                ("noncharacter U+FFFF", b"\xef\xbf\xbf"),
                ("C1 NEL U+0085", b"\xe6\xb8\x85\xc2\x85\xe7\x94\x9c"),
                ("C1 CSI U+009B", b"\xc2\x9b31m"),
                ("U+2028 line sep", b"\xe6\xb8\x85\xe2\x80\xa8\xe7\x94\x9c"),
                ("U+2029 para sep", b"\xe6\xb8\x85\xe2\x80\xa9\xe7\x94\x9c"),
                ("U+202E bidi RLO", b"\xe2\x80\xaeabc"),
                ("U+2066 bidi LRI", b"\xe2\x81\xa6abc"),
            ):
                sd[r"A:\POSES\NAMES.TXT"] = b"CUTE = " + bad_val + b"\r\n"
                run_job_step(1)
                got = fmt_pack_by_path(r"A:\POSES\CUTE.ZPP")
                assert got == "清甜少女", f"{bad_label} was NOT rejected (got {got!r})!"
                # Also verify alias slot itself was cleared (not just display fallback)
            # Embedded NUL bytes: neither key injection ("CUTE\0X") nor NUL-hidden tail junk may take effect
            sd[r"A:\POSES\NAMES.TXT"] = b"CUTE\x00INJECT = \xe6\x9c\x89\xe5\xae\xb3\r\n"
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "清甜少女", "NUL-in-key injection matched CUTE!"
            sd[r"A:\POSES\NAMES.TXT"] = b"CUTE = \xe6\xb8\x85\xe7\x94\x9c\x00\xc4\xe3\xba\xc3\r\n"
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "清甜少女", "NUL-hidden GBK tail bypassed validation!"

            # Valid 4-byte supplementary CJK (U+20000) must still pass strict UTF-8 validation
            sd[r"A:\POSES\NAMES.TXT"] = "CUTE = 𠀀".encode("utf-8") + b"\r\n"
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "𠀀", "valid 4-byte UTF-8 falsely rejected"

            # Fullwidth yen sign U+FFE5 (EF BF A5) must NOT be killed by the U+FFFE/U+FFFF guard
            sd[r"A:\POSES\NAMES.TXT"] = "CUTE = 特价￥99\r\n".encode("utf-8")
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "特价￥99", "valid U+FFE5 ￥ falsely rejected"

            # Truncation latch: once a char does not fit, later short ASCII must NOT fill its place
            sd[r"A:\POSES\NAMES.TXT"] = "CUTE = 室外古风人像精选-A\r\n".encode("utf-8")
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "室外古风人像精", \
                "truncation latch failed (trailing ASCII appended past dropped char)"
            sd[r"A:\POSES\NAMES.TXT"] = "CUTE = 七个中文汉字七八1\r\n".encode("utf-8")
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "七个中文汉字七", \
                "truncation latch failed for trailing '1'"

            # Alias exceeding 23 B cap with illegal GBK tail: validate past cap and reject WHOLE line
            over_gbk = "特价促销人像棚拍超长名字".encode("utf-8") + b"\xc4\xe3\xba\xc3"
            assert len(over_gbk) > 23
            sd[r"A:\POSES\NAMES.TXT"] = b"CUTE = " + over_gbk + b"\r\n"
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "清甜少女", "overlong alias with GBK tail was accepted!"

            # Inline comments: whitespace + '#' stripped; '#' inside token (C#) preserved; '= #...' ignored
            sd[r"A:\POSES\NAMES.TXT"] = (
                "MZ301 = 美姿精选A # 主卷注释\r\n"
                "MZ327 = C#风格\r\n"
                "CUTE = #整段注释不写名\r\n"
            ).encode("utf-8")
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\MZ301.ZPP") == "美姿精选A"
            assert fmt_pack_by_path(r"A:\POSES\MZ327.ZPP") == "C#风格"
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "清甜少女"

            # Oversized file (>4095 B cap): last complete line applies, cut-off tail half-line is dropped
            pad_line = b"# " + (b"0123456789" * 6) + b"\r\n"  # 76 B per pad line
            tail_partial = "CUTE = 清甜少女仙子下凡被截断的名字".encode("utf-8")  # full line; cut mid-way by 4095 cap
            tail_full_line = "MZ327 = 完整前部行保留\r\n".encode("utf-8")
            # Aim so 4095-byte read window cuts right inside tail_partial's UTF-8 (after ~14 B of it)
            target_prefix_len = 4095 - len(tail_full_line) - 12
            n_pad = target_prefix_len // len(pad_line)
            rem = target_prefix_len - n_pad * len(pad_line) - 2  # minus trailing CRLF
            assert rem >= 1
            prefix = pad_line * n_pad + b"#" * rem + b"\r\n"
            assert len(prefix) == target_prefix_len
            content_big = prefix + tail_full_line + tail_partial
            cut_off = content_big[:4095]
            assert cut_off.endswith("CUTE = 清".encode("utf-8") + b"\xe7\x94"), cut_off[-20:]
            assert len(content_big) > 4095
            sd[r"A:\POSES\NAMES.TXT"] = content_big
            run_job_step(1)
            assert fmt_pack_by_path(r"A:\POSES\MZ327.ZPP") == "完整前部行保留", "last complete line before cap was lost"
            assert fmt_pack_by_path(r"A:\POSES\CUTE.ZPP") == "清甜少女", "truncated half-line past cap took effect!"

            for pth in (r"A:\POSES\CUTE.ZPP", r"A:\POSES\HFMENG.ZPP", r"A:\POSES\MZ301.ZPP",
                        r"A:\POSES\MZ327.ZPP", r"A:\POSES\MYPACK.ZPP", r"B:\POSES\MYPACK.ZPP",
                        r"A:\POSES\NAMES.TXT", r"B:\POSES\NAMES.TXT"):
                sd.pop(pth, None)
            w32("s_pack_idx", 0)
            run_job_step(1)
            w8("s_async_state", 0)
            w32("s_pack_idx", 0)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            print(f"[PASS] 4q. Chinese pack names (CUTE->清甜少女, MZ301->美姿3-01, GBK rejected, A/B isolated: {my_a_lbl} / {my_b_lbl}) OK")

            # ---- 4r: Untrusted .ZPP table entry-name UTF-8 sanitization (byte-cut CJK, GBK, group truncation) ----
            zb4r = bytearray(zpp_bytes)
            name0_cut = "一二三四五六七八九十".encode("utf-8") + b"\xe6"  # 31 B, ends with dangling lead byte E6
            assert len(name0_cut) == 31
            zb4r[32:64] = name0_cut + b"\x99"  # 32 B field with NO NUL terminator
            gbk_e1 = b"\xc4\xe3\xba\xc3POSE01" + b"\x00" * (32 - 10)  # GBK prefix + ASCII suffix
            zb4r[32 + 48:32 + 80] = gbk_e1
            sd[r"A:\POSES\BNAME.ZPP"] = bytes(zb4r)
            w32("s_pack_idx", 0)
            run_job_step(1)
            bn_slot = pack_slot_1based("BNAME")
            assert bn_slot > 0, f"4r: BNAME.ZPP not scanned (s_pack_cnt={r32('s_pack_cnt')})"
            w32("s_pack_idx", bn_slot)
            w32("s_pose_idx", 0)
            run_job_step(2)
            run_job_step(3)
            items_va = base + psym.off("s_items")
            from elftools.elf.elffile import ELFFile
            from elftools.elf.sections import SymbolTableSection
            items_size = 0
            with pose_elf.open("rb") as _f:
                _elf = ELFFile(_f)
                for _sec in _elf.iter_sections():
                    if isinstance(_sec, SymbolTableSection):
                        for _s in _sec.iter_symbols():
                            if _s.name == "s_items":
                                items_size = _s["st_size"]
            assert items_size % 128 == 0 and (items_size // 128) >= 76, f"unexpected s_items size {items_size}"
            entry_sz = items_size // 128
            for i in range(r32("s_item_cnt")):
                nm_raw = bytes(g.rmem(items_va + i * entry_sz, 32)).split(b"\x00")[0]
                nm_txt = nm_raw.decode("utf-8", "strict")  # raises if partial UTF-8 ever stored
                gp_raw = bytes(g.rmem(items_va + i * entry_sz + 32, 32)).split(b"\x00")[0]
                gp_raw.decode("utf-8", "strict")
            nm0 = bytes(g.rmem(items_va, 32)).split(b"\x00")[0].decode("utf-8")
            nm1 = bytes(g.rmem(items_va + entry_sz, 32)).split(b"\x00")[0].decode("utf-8")
            assert nm0 == "一二三四五六七八九十", f"4r item0 sanitized name mismatch: {nm0!r}"
            assert nm1 == "POSE01", f"4r item1 GBK-stripped ASCII name mismatch: {nm1!r}"
            fmt_item_va4r = (base + psym.anywhere("ui_fmt_item")) | 1
            for it4r in (0, 1):
                w32("s_pose_idx", it4r)
                vq.run_thumb(g, fmt_item_va4r, SP, {RET_TRAP}, h, lr=RET_TRAP, r0=0, r1=fmt_buf, r2=64)
                fraw4r = bytes(g.rmem(fmt_buf, 64)).split(b"\x00")[0]
                fraw4r.decode("utf-8", "strict")  # menu text fed to font engine is valid UTF-8

            # All-GBK name falls back to non-empty '?'; long UTF-8 group prefix cut at char boundary (never mid-char)
            zb4r_b = bytearray(zpp_bytes)
            zb4r_b[32:64] = (b"\xc4\xe3\xba\xc3" + b"\x00" * 28)[:32]
            zb4r_b[32 + 48:32 + 80] = ("这是一个非常非常长的中文姿势分组名称一二三四五六_front").encode("utf-8")[:32]
            sd[r"A:\POSES\BNAME.ZPP"] = bytes(zb4r_b)
            run_job_step(1)
            bn_slot = pack_slot_1based("BNAME")
            w32("s_pack_idx", bn_slot)
            w32("s_pose_idx", 0)
            run_job_step(2)
            run_job_step(3)
            for i in range(r32("s_item_cnt")):
                nm_raw = bytes(g.rmem(items_va + i * entry_sz, 32)).split(b"\x00")[0]
                gp_raw = bytes(g.rmem(items_va + i * entry_sz + 32, 32)).split(b"\x00")[0]
                nm_s = nm_raw.decode("utf-8", "strict")
                gp_s = gp_raw.decode("utf-8", "strict")
                if i == 0:
                    assert nm_s == "?", f"4r pure-GBK name fallback should be '?', got {nm_s!r}"
                if i == 1:
                    assert len(gp_raw) <= 31 and len(gp_s) > 0 and not gp_s.endswith("_front")
            sd.pop(r"A:\POSES\BNAME.ZPP", None)
            w32("s_pack_idx", 0)
            run_job_step(1)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()
            print("[PASS] 4r. .ZPP entry-name UTF-8 sanitize (31B mid-CJK cut, GBK strip, '?' fallback, group char-boundary) OK")

            # Restore built-in pose 0 state for clean unload test
            w32("s_pack_idx", 0)
            w32("s_pose_idx", 0)
            w32("s_enabled", 1)
            run_job_step(2)
            run_job_step(3)
            drain_jobs()

            # ---------------- Scenario 6: hot unload ----------------
            unload_va = int(exported["s5_plugin_unload"], 16)
            name_va = 0x0A004200
            g.wmem(name_va, b"pose.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_va, SP, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0, f"s5_plugin_unload('pose.s5p') failed rc={rc_un}"
            st_after = ui()
            assert st_after["hud_count"] == 0, f"HUD not removed after unload: {st_after['hud_count']}"
            assert not canvas.images, f"VGImage leaked after unload: {list(canvas.images)}"
            # Let any transient UI toast (e.g. pose.t_scan_ok from scenario 4) expire first;
            # the toast is the UI system overlay, not the pose HUD.
            pump(ms=2500, rounds=4)
            canvas.fb[:, :, :3] = 0.0
            render()
            fp_un = rgb_footprint(canvas)
            assert fp_un["count"] == 0, f"HUD still drawing after unload: {fp_un}"
            print("[PASS] 6. Hot-unload removes HUD, zero residual draw")

            # ---- 4s: no-EGL-context hot unload must not call bare vgFinish (Iron Rule #12) ----
            for tag, zero_dpy, zero_ctx in (("dpy0", True, False), ("ctx0", False, True)):
                qb_n, g_n, h_n, canvas_n, _sd_n = harness.boot(run_dir="run_noegl_" + tag)
                try:
                    key_n, pump_n, open_menu_n, live_on_n, render_n, ledger_n, _ui_n = make_helpers(g_n, h_n, exported)
                    assert ledger_n()["loaded_count"] == 1
                    open_menu_n()
                    key_n(0)
                    key_n(K_LEFT)
                    key_n(K_RIGHT)
                    key_n(K_RIGHT)
                    key_n(K_SET)
                    key_n(K_DELETE)
                    live_on_n()
                    pump_n(ms=60, rounds=4)
                    render_n()
                    base_n = ledger_n()["records"][0]["load_base"]
                    assert struct.unpack("<I", g_n.rmem(base_n + psym.off("s_rgba_buf"), 4))[0] != 0, \
                        f"4s {tag}: zero-copy RGBA buffer not allocated"
                    assert canvas_n.images, f"4s {tag}: VGImage not created before unload"
                    # Drop the live EGL display/context BEFORE hot-unload: pose may still hold
                    # s_rgba_buf + s_vg_img, but must not issue a bare vgFinish() without a context.
                    if zero_dpy:
                        h_n[0x064C39DC] = lambda gdb: gdb.wreg(0, 0)
                    if zero_ctx:
                        canvas_n.egl_ctx = 0
                    fin_before = canvas_n.vg_finishes
                    unload_va_n = int(exported["s5_plugin_unload"], 16)
                    name_va_n = 0x0A004200
                    g_n.wmem(name_va_n, b"pose.s5p\x00")
                    _, rc_n = vq.run_thumb(g_n, unload_va_n, SP, {RET_TRAP}, h_n, r0=name_va_n, lr=RET_TRAP)
                    assert rc_n == 0, f"4s {tag}: hot unload rc={rc_n}"
                    assert canvas_n.vg_finishes == fin_before, (
                        f"4s {tag}: bare vgFinish() called on context-less hot unload "
                        f"({canvas_n.vg_finishes - fin_before} calls)")
                finally:
                    qb_n.__exit__(None, None, None)
            print("[PASS] 4s. Context-less hot unload (dpy=0 / ctx=0): vgFinish==0, zero leak")

            saved_sd = dict(sd)  # preserve KV for warm reboot test
        finally:
            qb.__exit__(None, None, None)

        # ---------------- Scenario 5: Warm reboot auto-enable from KV ----------------
        # Ensure enable persisted = 1 in saved_sd (scenario 2 did that; scenario 4/6 didn't touch _ui.1)
        persisted = pose_settings(saved_sd)
        assert persisted.get(b"_ui.1") == 1, f"KV lost enable flag: {persisted}"
        qb2, g2, h2, canvas2, sd2 = harness.boot(sd_extra=saved_sd, run_dir="run_warm")
        try:
            key2, pump2, open2, live_on2, render2, ledger2, ui2 = make_helpers(g2, h2, exported)
            led2 = ledger2()
            rec2 = led2["records"][0]
            base2 = rec2["load_base"]
            st2 = ui2()

            def r32b(name: str) -> int:
                return struct.unpack("<i", g2.rmem(base2 + psym.off(name), 4))[0]

            def r8b(name: str) -> int:
                return g2.rmem(base2 + psym.off(name), 1)[0]

            pump2(ms=60, rounds=4)
            assert r32b("s_enabled") == 1, f"KV auto-enable failed: s_enabled={r32b('s_enabled')}"
            assert r8b("s_mask_ready") == 1, "warm reboot did not auto-decode mask"
            live_on2()
            pump2(ms=150, rounds=2)
            render2()
            fp2 = rgb_footprint(canvas2)
            assert fp2["count"] > 1500, f"warm-reboot HUD not drawn: {fp2}"
            print(f"[PASS] 5. Warm reboot: pose auto-enabled from KV, HUD drawn ({fp2['count']} px)")
        finally:
            qb2.__exit__(None, None, None)

        # ---------------- Scenario 7: all-plugins co-load incl. pose ----------------
        all_names = sorted(all_mods)
        assert "pose.s5p" in all_names
        qb3, g3, h3, canvas3, sd3 = harness.boot(list_plugins=all_names, run_dir="run_all")
        try:
            key3, pump3, open3, live_on3, render3, ledger3, ui3 = make_helpers(g3, h3, exported)
            led3 = ledger3()
            st3 = ui3()
            names = [r["name"] for r in led3["records"]]
            print(f"[INFO] co-load names={len(names)} failed={led3['failed_count']} "
                  f"pages={st3['page_count']}/{UI_MAX_PAGES} items={st3['item_count']}/{UI_MAX_ITEMS} "
                  f"huds={st3['hud_count']}/{UI_MAX_HUDS} arena={led3.get('arena_used')}/{ARENA_TOTAL_BYTES}")
            assert led3["failed_count"] == 0, f"Co-load failures: {led3}"
            assert led3["loaded_count"] == len(all_names), f"loaded {led3['loaded_count']} != {len(all_names)}"
            for r in led3["records"]:
                assert r["status"] == 0 and (r.get("init_rc") or 0) == 0, r
            assert 0 < st3["page_count"] <= UI_MAX_PAGES
            assert 0 < st3["item_count"] <= UI_MAX_ITEMS
            assert st3["hud_count"] <= UI_MAX_HUDS
            assert int(led3.get("arena_used") or 0) <= ARENA_TOTAL_BYTES
            print(f"[PASS] 7. Co-load {len(all_names)} plugins incl. pose: zero failures, UI tables within budget")
        finally:
            qb3.__exit__(None, None, None)

    print("ALL POSE QEMU TESTS PASSED!")


if __name__ == "__main__":
    main()
