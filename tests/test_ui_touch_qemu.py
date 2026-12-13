"""Check DC-S5 MC801 V2.90 touch routing with an in-memory SD and Cortex-A7 QEMU.

Run after building the ARM core and lut17:
    python tests/test_ui_touch_qemu.py --firmware <DEVKIT_NET.bin>

The real panel report decoder, uiTSK message switch, queue and replay loop
run on ARM. The RTOS pool endpoint poisons a message on release. A probe
records calls to the native gesture handler without executing hardware I/O.
Uses verify_qemu's usual peripheral, SD and OpenVG emulation.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from elftools.elf.elffile import ELFFile

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
import verify_qemu as vq  # noqa: E402


# Verified 03_program callsites, original packet length and pool release wrapper.
ENTRY, REPLAY = 0x06475BCC, 0x0686710E
STOCK = {
    ENTRY: bytes.fromhex("f0f3d6fe"),
    REPLAY: bytes.fromhex("fff71ffa"),
    0x0686697C: bytes.fromhex("10b51622"),
    0x0686698C: bytes.fromhex("8af720fa"),
    0x067F0DD0: bytes.fromhex("01465a48"),
    0x067F0DD4: bytes.fromhex("0068b1f5"),
    0x067F0DD6: bytes.fromhex("b1f507bf"),
}
UI_MESSAGE, DRAIN = 0x06475886, 0x068670EA
POOL_RETURN, NATIVE = 0x065A2BE8, 0x06866550
BUFFER, COUNT, BUSY = 0x08CDE228, 0x08AA6C53, 0x08AA117C
CLOCK, AFTER_RELEASE = 0x06814740, 0x066AE46E
KEY_BOOT, PHYS, OPEN, HEART, DRAW = 0x064759C6, 0x06642F5C, 0x0685942A, 0x06475E62, 0x064C3CDA
MONO = 0x08AB6394
TOUCH_MSG = 0x11F410

# Scratch addresses in the test machine.
SP, TRAP = 0x0A002FF0, 0x0A003F00
MSG, PACKET, POPUP, CALLBACK = 0x0A00A000, 0x0A00A100, 0x0A00A200, 0x0A00A300
STAMP = (0x1234AABB, 0xDEF00102)


def check(ok, why):
    if not ok:
        raise AssertionError(why)


def word(n):
    return struct.pack("<I", n)


class Camera:
    def __init__(self, box, card, syms, bad=0):
        self.g = g = box.gdb
        self.syms = syms
        self.releases = 0
        self.native = []
        self.answers = []
        self.post_release = 0
        self.pending = None
        self.ms = 1000
        g.wmem(TRAP, bytes.fromhex("00bf00bf"))
        g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
        g.bp(TRAP)
        vq.enable_normal_mmu(g, trap=TRAP)
        for addr, original in STOCK.items():
            check(g.rmem(addr, 4) == original, f"Wrong firmware signature at {addr:08X}")
        if bad:
            # Simulate a different instruction in QEMU before core initialization.
            g.wmem(bad, word(int.from_bytes(STOCK[bad], "little") ^ (1 << 16)))
        self.before = self.signatures()

        # Rear LCD on a 1024x768 tiled surface. Same fixture as verify_qemu.
        g.wmem(0x0B14BFC0, struct.pack("<III", 0, 0xFFFFFFFF, 0))
        g.wmem(0x0B3742EC, struct.pack("<HH", 1024, 768))
        g.wmem(0x0B352D38, struct.pack("<IIHH", 0xCAFE0000, 2, 1024, 768))
        disp = bytearray(0x38)
        struct.pack_into("<ff", disp, 0, 4 / 3, 4 / 3)
        struct.pack_into("<8I", disp, 0x18, 960, 640, 720, 480, 0, 0x0B352D38, 1024, 768)
        g.wmem(0x0B352DE8, disp)
        self.h, _, self.canvas = vq.make_hle(dict(card), vq.OpenVGCanvas(1024, 768))
        self.h[POOL_RETURN] = self.pool_return
        self.h[AFTER_RELEASE] = self.after_release
        self.h[NATIVE] = self.dispatch
        self.h[CALLBACK] = self.on_result
        self.h[CLOCK] = self.timestamp
        for addr in (0x066AD4AE, 0x066AE442):
            self.h[addr] = lambda cpu: cpu.wreg(0, 0)
        for addr in {*self.h, KEY_BOOT + 4, PHYS + 4, OPEN + 4, HEART + 4, 4, 8, 12, 16}:
            g.bp(addr)
        g.wmem(MONO, word(self.ms))
        g.wmem(MSG, struct.pack("<II", 3, 1))
        self.bl(KEY_BOOT, r0=MSG)
        self.heartbeat(12)
        ledger = vq.read_ledger(g, syms["g_plugin_ledger"])
        check(ledger["loaded_count"] == 1 and ledger["records"][0]["name"] == "lut17.s5p", "LUT load")
        g.wmem(BUSY, word(0))
        g.wmem(COUNT, b"\0")

    def signatures(self):
        return {a: self.g.rmem(a, 4) for a in STOCK}

    def bl(self, addr, **kw):
        return vq.run_thumb(self.g, addr, SP, {addr + 4}, self.h, **kw)[1]

    def call(self, addr, **kw):
        return vq.run_thumb(self.g, addr, SP, {TRAP}, self.h, lr=TRAP, **kw)[1]

    def heartbeat(self, elapsed):
        self.ms += elapsed
        self.g.wmem(MONO, word(self.ms))
        self.bl(HEART)

    @staticmethod
    def timestamp(g):
        g.wreg(0, STAMP[0])
        g.wreg(1, STAMP[1])

    def pool_return(self, g):
        check(g.rreg(1) == PACKET, "Wrong buffer returned")
        check(self.pending is not None and g.rmem(PACKET, 22) == self.pending, "Unexpected or double release")
        self.releases += 1
        self.pending = None
        g.wmem(PACKET, b"\xFF" * 22)
        g.wreg(0, 0)

    def after_release(self, g):
        check(self.pending is None, "Stock continuation before release")
        self.post_release += 1
        g.wreg(0, 1)

    def dispatch(self, g):
        self.native.append((g.rmem(g.rreg(0), 22), g.rreg(2), g.rreg(3)))
        g.wreg(0, 0)

    def on_result(self, g):
        check(g.rreg(0) == POPUP and self.pending is None, "Callback context or lifetime")
        self.answers.append(g.rreg(1))
        g.wreg(0, 0)

    def ui(self):
        return vq.read_ui_state(self.g, self.syms["g_ui_state"])

    def key(self, b0=0):
        pkt = bytearray(0x58)
        struct.pack_into("<I", pkt, 4, b0)
        self.g.wmem(SP + 0x48, pkt)
        return self.bl(PHYS)

    def menu(self, render=True):
        self.bl(OPEN, r1=1)
        self.key()
        check(self.ui()["visible"], "Menu failed to open")
        if render:
            self.call(DRAW, r0=1, r1=2)
            check(self.ui()["render_count"] and self.canvas.fdl_draws > 0, "Render missing")

    def nav(self):
        addr = self.syms["s_nav"] + (self.ui()["nav_depth"] - 1) * 12
        return struct.unpack("<iII", self.g.rmem(addr, 12))

    def focus(self):
        return tuple(self.g.rmem(self.syms[s], 1)[0] for s in ("s_focus_zone", "s_l1_sel", "s_l2_sel"))

    def dialog(self):
        spec = struct.pack("<7I", 0, 0, 0, POPUP + 28, 0, POPUP, CALLBACK | 1)
        self.g.wmem(POPUP, spec + b"OK\0")
        self.call(self.syms["s5_ui_show_dialog"], r0=POPUP)
        check(self.ui()["dialog_open"], "Dialog failed to open")

    def item(self, slot, expected):
        # ABI v3 S5UiItemSpec has item_id at +4 and ctx/get_val at +40/+44.
        ids = POPUP + 0x300
        count = self.call(self.syms["s5_ui_collect_visible_items"], r0=self.nav()[0], r1=ids, r2=24)
        check(count > slot, "Missing LUT row")
        handle = int.from_bytes(self.g.rmem(ids + slot * 4, 4), "little")
        spec = self.call(self.syms["s5_ui_get_item_spec"], r0=handle)
        check(spec and int.from_bytes(self.g.rmem(spec + 4, 2), "little") == expected, "Unexpected item")
        ctx, get = struct.unpack("<II", self.g.rmem(spec + 40, 8))
        return self.call(get, r0=ctx)

    def panel(self, phase, lcd_x, lcd_y, inverted=False, route="own"):
        # Decode raw contact reports on ARM before delivering the resulting
        # 22-byte message. Test both orientations and the 1/3/2 phase sequence.
        output, raw = POPUP + 0x400, POPUP + 0x500
        report = bytearray(32)
        report[2] = 1
        struct.pack_into("<HHH", report, 10, ((3 if phase == 2 else 1) << 13) | 0x100, lcd_x, lcd_y)
        self.ms += 25
        self.g.wmem(0x08AAA5F0, word(self.ms))
        self.g.wmem(raw, report)
        rc = self.call(0x0681CF2E, r0=output, r1=int(inverted), r2=raw)
        check(rc == 1, "Panel decoder dropped sample")
        data = self.g.rmem(output, 22)
        fields = struct.unpack("<11H", data)
        x, y = lcd_x * 2 // 3, lcd_y * 3 // 4
        if inverted:
            x, y = 639 - x, 479 - y
        check((fields[0], fields[1], fields[4], fields[9]) == (x, y, phase, 0), f"Bad panel data {fields}")
        self.send(phase, route=route, decoded=data)

    def send(self, phase, x=307, y=149, second=0, route="own", decoded=None):
        g = self.g
        msg = decoded or struct.pack("<11H", x, y, 0, 0, phase, 0, 0, 0, 0, second, 0)
        self.pending = msg
        g.wmem(MSG, struct.pack("<5I", 0x115, 0x11D, TOUCH_MSG, PACKET, 22))
        g.wmem(PACKET, msg)
        g.wmem(BUFFER, b"\xA5" * 22)
        g.wmem(BUSY, word(int(route == "queue")))
        sent, post, released = len(self.native), self.post_release, self.releases
        queued = g.rmem(COUNT, 1)[0]
        check(self.call(UI_MESSAGE, r0=MSG) == 1, "uiTSK did not recognize touch message")
        check(self.pending is None and self.releases == released + 1, "Expected one release")
        check(self.post_release - post == int(route != "own"), f"Bad route for {phase=} {route=}")
        check(g.rmem(BUFFER, 22) == (b"\xA5" * 22 if route == "own" else msg), "Wrong stock copy")
        check(len(self.native) - sent == int(route == "direct"), "Unexpected immediate propagation")
        check(g.rmem(COUNT, 1)[0] == queued + int(route == "queue"), "Unexpected queue count")
        if route == "direct":
            check(self.native[-1] == (msg, *STAMP), "Native data or timestamp mismatch")
        check(self.g.rmem(self.syms["s_ui_cb_depth"], 4) == bytes(4), "Callback depth did not unwind")
        return msg

    def tap(self, x, y):
        self.send(1, x, y)
        self.send(2, x, y)

    def drain(self, expected):
        sent, released = len(self.native), self.releases
        self.g.wmem(BUSY, word(0))
        self.call(DRAIN)
        check(self.g.rmem(COUNT, 1) == bytes(1), "Replay left queued entries")
        check(self.native[sent:] == [(m, *STAMP) for m in expected], "Replay leak or altered timestamp")
        check(self.releases == released, "Replay released a borrowed packet")


def check_step_icons(c: Camera, y: int, choice: bool):
    """Check the two glyphs in the amber selection using the 960x640 LCD."""
    c.heartbeat(150)
    c.call(DRAW, r0=1, r1=2)
    # Count dark pixels only in the icon boxes, independent of font rendering.
    left, right = (c.canvas.fb[y-12:y+13, x-12:x+13, 0] < 0.5 for x in (836, 900))
    if choice:
        # The tips point outward, with the ends of the strokes facing inward.
        check(left[11:14, 4:10].any() and left[:6, 14:].any() and left[19:, 14:].any(), "Missing <")
        check(right[11:14, 15:21].any() and right[:6, :11].any() and right[19:, :11].any(), "Missing >")
    else:
        check(left[12].sum() >= 18 and not left[:6].any(), "Missing minus")
        check(right[12].sum() >= 18 and right[:, 12].sum() >= 18, "Missing plus")


def exercise(c: Camera, baseline: bool):
    if baseline:
        check(c.signatures() == STOCK, "Control build already hooks touch")
    else:
        hooks = {a for a, b in c.signatures().items() if b != STOCK[a]}
        check(hooks == {ENTRY, REPLAY} and c.call(c.syms["s5_ui_touch_ready"]), "Hook installation")

    for phase in (1, 3, 2):
        c.panel(phase, 0 if phase == 1 else 959, 0 if phase == 1 else 639, route="direct")
    queued = [c.send(p, 320, 240, route="queue") for p in (1, 3, 2)]
    c.drain(queued)
    print("[PASS] Stock forwarding, original ARM decoder, copy, release, queue and replay")
    if baseline:
        c.menu()
        for phase in (1, 2):
            c.send(phase, route="direct")
        print("[CONTROL] Click-through reproduced on pre-touch core")
        return

    # Events queued behind a busy display before opening the menu must
    # activate neither the new menu nor the underlying Panasonic UI.
    for phase in (1, 3, 2):
        c.send(phase, 602, 199, route="queue")
    c.menu()
    original = c.nav()
    check(original[1:] == (0, 0) and c.focus() == (2, 0, 0), "Initial LUT menu")
    old = c.item(2, 3)
    c.drain([])
    check(c.nav() == original and c.item(2, 3) == old, "Stale queue activated Luminol")
    print("[PASS] Dropped stale replay while open, no duplicate releases")

    c.tap(315, 148)
    check_step_icons(c, 197, choice=True)  # Current LUT is an integer index.
    for phase in (1, 2):
        c.panel(phase, 450, 267)
    check(c.nav()[1:] == (2, 0) and c.item(2, 3) == old, "LUT strength focus")
    check_step_icons(c, 267, choice=False)
    print("[PASS] Rendered previous/next for LUT selection and minus/plus for strength")
    for phase in (1, 2):
        c.panel(phase, 126, 372, inverted=True)
    check(c.item(2, 3) == old - 5, "LUT decrement")
    c.tap(600, 200)
    check(c.item(2, 3) == old, "LUT increment")
    on = c.item(0, 1)
    c.tap(330, 95)
    check(c.item(0, 1) == (on ^ 1), "Toggle failed")
    c.tap(330, 95)
    check(c.item(0, 1) == on, "Toggle restore failed")
    print("[PASS] Rotated panel, 960x640 scanout, focus, real lut17.s5p +/- and toggle")

    c.panel(1, 600, 411)
    c.panel(3, 600, 327)
    c.panel(2, 600, 272)
    check(c.nav()[1:] == (2, 2), "Two-row swipe")
    c.send(1, 390, 202)
    c.send(2, 390, 410)
    check(c.nav()[1:] == (0, 0), "Swipe clamp at top")
    c.tap(60, 146)
    check(c.focus()[:2] == (0, 1), "Settings tab")
    c.tap(222, 95)
    check(c.focus() == (1, 1, 0), "Secondary tab")
    c.tap(60, 95)
    check(c.focus()[:2] == (0, 0), "Back to LUT tab")
    print("[PASS] Vertical swipe, clamp, primary and secondary tabs")

    before = (c.nav(), c.focus())
    c.send(1, 60, 146)
    c.heartbeat(1000)
    c.send(2, 60, 146)
    c.send(1, 60, 146)
    c.send(3, 60, 146, second=1)
    c.send(2, 60, 146)
    c.send(1, 60, 146)
    c.send(2, 680, 146)
    c.send(1, 60, 146)
    c.send(3, 250, 146)
    c.send(2, 60, 146)
    c.send(2, 60, 146)
    check(before == (c.nav(), c.focus()), "Invalid gesture activated menu")
    c.send(1, 60, 146)
    c.key(2)
    c.send(2, 60, 146)
    check(c.focus() == (2, 0, 0), "Physical key did not cancel pending touch")
    print("[PASS] Invalid coordinates, long press, multitouch, horizontal drag, orphan UP and key conflict")

    c.send(1, 350, 95)
    c.dialog()
    c.send(2, 350, 95)
    c.tap(18, 24)
    check(c.ui()["dialog_open"] and not c.answers, "Dialog scrim leaked")
    c.tap(410, 329)
    check(not c.ui()["dialog_open"] and c.answers == [1], "Modal right button")
    c.tap(18, 24)
    check(not c.ui()["visible"], "Back tap")
    c.dialog()
    check(not c.ui()["visible"] and c.ui()["dialog_open"], "Standalone dialog")
    c.tap(219, 327)
    check(c.answers == [1, 0] and not c.ui()["dialog_open"], "Standalone modal left button")
    print("[PASS] Modal changes, scrim, dialog buttons, back and standalone dialog")

    c.menu(render=False)
    c.send(1, 60, 146)
    check(c.key(0x100) == 0 and not c.ui()["visible"], "Half shutter must exit and forward")
    c.send(3, 62, 147)
    c.send(2, 62, 147)
    for phase in (1, 2):
        c.send(phase, 62, 147, route="direct")
    c.menu(render=False)
    c.send(1, 320, 233)
    c.key(0x2000)
    check(not c.ui()["visible"], "Q exit")
    for phase in (1, 2):
        c.send(phase, 150, 70, route="direct")
    print("[PASS] Half shutter, trailing events after close, new DOWN after missing UP")

    # The camera can keep DRAM powered over a switch cycle. Close in mid-touch
    # and verify both sites are restored, then reinstalled with no stale tap.
    for _ in range(2):
        c.menu()
        c.send(1, 60, 146)
        c.call(0x0644F9BE)
        check(c.signatures() == STOCK, "Power-off left a touch hook behind")
        c.key()
        c.heartbeat(20)
        check(c.call(c.syms["s5_ui_touch_ready"]) == 1, "Warm boot lost touch hooks")
        c.send(1, 100, 120, route="direct")
        c.send(2, 100, 120, route="direct")
        c.menu()
        c.send(2, 60, 146)
        check(c.focus() == (2, 0, 0), "Stale tap survived reboot")
        c.tap(60, 146)
        check(c.focus()[:2] == (0, 1), "Warm boot touch failed")
        c.tap(18, 24)
        check(not c.ui()["visible"], "Warm boot touch exit failed")
    print("[PASS] Two DRAM-retained warm reboots during DOWN, fresh gestures and original routing")
    check(c.call(c.syms["core_shutdown"]) == 0, "Shutdown failed")
    check(c.signatures() == STOCK, "Shutdown did not restore stock instructions")
    for phase in (1, 2):
        c.send(phase, route="direct")
    print(f"[PASS] Stock routing restored, {c.releases} pool releases, {len(c.native)} forwarded")


def reject(c: Camera, bad: int):
    check(c.before == c.signatures(), f"Partial installation after mismatch at {bad:X}")
    check(not c.call(c.syms["s5_ui_touch_ready"]), "Signature refusal not indicated")
    c.menu(render=False)
    c.key(8)
    check(c.nav()[1] == 1, "Keys lost after rejection")
    print(f"[PASS] Signature mismatch {bad:08X} refused both hooks, keys retained")


def main():
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__))
    ap.add_argument("--baseline", action="store_true", help="Confirm click-through with a pre-touch core")
    ap.add_argument("--core-elf", type=Path, help="Defaults to s5_devkit_core.elf beside --mod-manifest")
    args = ap.parse_args()
    qemu = vq.resolve_qemu_bin(args.qemu)
    core = args.mod_bin.read_bytes()
    data = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    check(hashlib.sha256(core).hexdigest() == data["sha256"], "Core manifest mismatch")
    print("S5_DK.BIN", data["sha256"])
    elf = args.core_elf or args.mod_manifest.with_name("s5_devkit_core.elf")
    with elf.open("rb") as stream:
        syms = {s.name: s.entry.st_value for s in ELFFile(stream).get_section_by_name(".symtab").iter_symbols()}
    exports = data["exported_symbols"]
    check(all(syms[k] == int(v, 16) for k, v in exports.items()), "ELF symbol mismatch")
    card = {
        r"A:\S5_DK.BIN": core,
        r"A:\MODS\LIST.TXT": b"lut17.s5p\n",
        r"A:\MODS\lut17.s5p": (args.mods_dir / "lut17.s5p").read_bytes(),
    }
    with tempfile.TemporaryDirectory(prefix="s5-touch-") as tmp:
        td = Path(tmp)
        subprocess.run([
            "node", str(TOOLS / "pack_from_safe_updater.mjs"), "--unpack",
            "--in", str(args.firmware), "--out-dir", str(td), "--indices", "3,5,7,9",
        ], check=True)
        loads = [
            (td / "03_program.bin", 0x06280000),
            (td / "05_postboot1.bin", 0x07267000),
            (td / "07_postboot3.bin", 0x07707000),
            (td / "09_postboot5.bin", 0x07F07000),
        ]
        with vq.QemuBox(qemu, "3G", loads, td / "test") as qb:
            exercise(Camera(qb, card, syms), args.baseline)
        if not args.baseline:
            for bad in STOCK:
                with vq.QemuBox(qemu, "3G", loads, td / f"bad-{bad:x}") as qb:
                    reject(Camera(qb, card, syms, bad), bad)


if __name__ == "__main__":
    main()
