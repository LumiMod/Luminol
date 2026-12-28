#!/usr/bin/env python3
"""DC-S5 V2.90 L2. Rebuild the EI 800 curve, then exercise the real S5P3
and stock gamma packer. Simulated GUI inputs and 120 control bytes only.
No proof of recorded pixels, gamut, latitude or absolute exposure calibration.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import statistics
import struct
import subprocess
import tempfile
from bisect import bisect_right
from itertools import accumulate
from pathlib import Path

from elftools.elf.elffile import ELFFile

import verify_qemu as vq
from lc3curve_g28 import reference_g28

ROOT = Path(__file__).resolve().parents[1]
SITE, STOCK, SHADOW = 0x0651544C, 0x06ECC01C, 0x08AB3370
RECORD, DIAL, LV, STYLE, SELECTED = 0x0B3939D8, 0x08CA96BA, 0x08AA0CA7, 0x08CC1864, 0x08CC185A
RET, TRIGGER, BUF = 0x0A002FF0, 0x0A003000, 0x10120000
NAME = "lc3curve.s5p"
BLACK = 4096
STOCK_SITES = {SITE: 0xFAF0F255, 0x068B6488: 0xFEB4F7FF, 0x0734CBD8: 0x41F0E92D,
                0x068A7470: 0xF8F8F7FE, 0x068A57F0: 0xFEF7F7FF, 0x068A584C: 0xFEB0F7FF,
                0x0733A39C: 0xFF67F7FF, 0x072EB7EC: 0x41FCE92D, 0x0673C680: 0xFD4DF5EC}


def pack(record: bytes) -> bytes:
    """48 nibble widths and 48 little-endian halfword increments."""
    return bytes(a | (b << 4) for a, b in zip(record[12:60:2], record[13:60:2])) + record[60:156]


def reference(stock: bytes) -> bytes:
    """Calculate the target from the local V-Log grid, independent of the C array.

    ARRI, ALEXA Log C Curve - Usage in VFX (2017), p.9, SUP 3.x,
    relative scene exposure, EI 800. Panasonic V-Log/V-Gamut manual p.4.
    Assume a 17-bit axis, a 4096 offset and quarter-code linear interpolation.
    """
    x = [0, *accumulate(1 << w for w in stock[12:60])]
    y = [0, *accumulate(struct.unpack_from("<48H", stock, 60))]
    assert x[6] == BLACK and x[-1] == 139008

    def inv_vlog(v):
        return (v - .125) / 5.6 if v < .181 else 10 ** ((v - .598206) / .241514) - .00873

    # Fit alternate positive knots. Check the other half separately.
    scales = [(i - BLACK) / inv_vlog(j / 4096) for i, j in zip(x[7:], y[7:])]
    scale = statistics.median(scales[::2])
    for i, j in zip(x[8::2], y[8::2]):
        e = (i - BLACK) / scale
        v = 5.6 * e + .125 if e < .01 else .241514 * math.log10(e + .00873) + .598206
        assert abs(4096 * v - j) < 4

    def target(i):
        e = (i - BLACK) / scale
        v = (.247190 * math.log10(5.555556 * e + .052272) + .385537
             if e > .010591 else 5.367655 * e + .092809)
        return min(4092, max(0, v * 4092))

    def interpolate(i):
        k = min(len(x) - 2, bisect_right(x, i) - 1)
        return y[k] + (i - x[k]) * (y[k + 1] - y[k]) / (x[k + 1] - x[k])

    def valid(k):
        # Bound the error at endpoints, the toe and where the slopes coincide.
        lo, hi = x[k:k + 2]
        slope = (y[k + 1] - y[k]) / (hi - lo)
        if slope <= 0:
            return False
        toe = BLACK + scale * .010591
        critical = BLACK - scale * .052272 / 5.555556 + 4092 * .247190 / (math.log(10) * slope)
        return all(abs(target(i) - interpolate(i)) <= 7.00000001
                   for i in (lo, hi, toe, max(toe, critical)) if lo <= i <= hi)

    y = [math.floor(target(i) + (.5 if i < BLACK else 7)) for i in x]
    y[6] = 380
    anchors = [BLACK + scale * e for e in (.01, .18, .90)]
    for _ in range(3):
        for k in range(7, len(x)):
            lo, hi = x[k - 1], x[min(k + 1, len(x) - 1)]
            probes = [(lo + (hi - lo) * j / 128, 1) for j in range(129)]
            probes += [(i, 256) for i in anchors if lo <= i <= hi]
            best = (math.inf, y[k])
            ideal = target(x[k])
            for val in range(math.ceil(ideal - 7), math.floor(ideal + 7) + 1):
                y[k] = val
                if valid(k - 1) and (k == len(x) - 1 or valid(k)):
                    score = sum(w * (target(i) - interpolate(i)) ** 2 for i, w in probes)
                    best = min(best, (score, val))
            y[k] = best[1]

    errors = [(interpolate(i) - target(i)) / 4 for i in range(BLACK, 1 << 17)]
    rms = math.sqrt(statistics.fmean(e * e for e in errors))
    peak = max(map(abs, errors))
    assert rms < .11 and peak < 1.67
    assert [round(interpolate(i) / 4) for i in (BLACK, *anchors[1:])] == [95, 400, 572]
    result = pack(stock)[:24] + struct.pack("<48H", *(b - a for a, b in zip(y, y[1:])))
    assert hashlib.sha256(result).hexdigest() == "ecd4914771ee1d03cb440cda347fb1f34551d36726a24855d628ebcc72d17178"
    print(f"[PASS] EI 800 model, {len(errors)} nonnegative inputs: RMS {rms:.4f}, peak {peak:.4f} codes")
    return result


def symbols(path):
    with path.open("rb") as f:
        names = {}
        for sym in ELFFile(f).get_section_by_name(".symtab").iter_symbols():
            if sym.name:
                names[sym.name] = sym["st_value"]
                if sym.name == "gamma_call":
                    names["gamma_size"] = sym["st_size"]
        return names


def exercise(g, h, ledger_addr, core, plg, binary, canvas, vg_pre, out, route=None, unload=False):
    def call(pc, r0=0, r1=0, r2=0):
        return vq.run_thumb(g, pc, RET, {RET}, h, r0=r0, r1=r1, r2=r2, lr=RET)[1]

    def put(addr, value):
        g.wmem(addr, bytes([value]))

    def word(addr):
        return int.from_bytes(g.rmem(addr, 4), "little")

    sleep = 0x0644F9BE
    before_boot = word(sleep)
    g.wmem(0x08AB6394, struct.pack("<I", 1000))
    g.wmem(TRIGGER, struct.pack("<II", 3, 1))
    vq.run_thumb(g, 0x064759C6, RET, {0x064759CA}, h, r0=TRIGGER)
    ledger = vq.read_ledger(g, ledger_addr)
    assert ledger["loaded_count"] == 1 and not ledger["failed_count"], ledger
    assert ledger["records"][0]["name"] == NAME
    base = ledger["records"][0]["load_base"]
    stock = g.rmem(STOCK, 156)
    source = stock + struct.pack("<II", 0, 0x06EDA3FC)
    orig, target = pack(stock), reference(stock)
    g.wmem(BUF, source)

    def toggle(value):
        call(base + plg["set_enabled"], 0, value)
        return call(base + plg["get_enabled"])

    def label(name="fingerprint", cap=24):
        dst = BUF + 512
        g.wmem(dst, b"!" * (cap + 1))
        call(base + plg[name], 0, dst, cap)
        assert g.rmem(dst + cap, 1) == b"!"
        return g.rmem(dst, cap).split(b"\0")[0].decode() if cap else ""

    consumer = 0x0676AA30

    def resume(stop):
        return vq.run_thumb(g, g.rreg(15), g.rreg(13), {stop, RET}, h,
                            *(g.rreg(i) for i in range(4)), lr=g.rreg(14))[0]

    def publish(expected):
        before = g.rmem(BUF, len(source))
        # Let the plugin see the previous receipt intact. Only after reaching
        # the actual OEM consumer, invert every destination byte. Skipping an
        # identical publication must fail even when both packets are equal.
        assert consumer not in h and len(expected) == 120
        g.bp(consumer)
        try:
            pc, _ = vq.run_thumb(g, 0x06515328, RET, {consumer, RET}, h, r0=BUF, lr=RET)
            assert pc == consumer, "no stock consumer call"
        finally:
            g.unbp(consumer)
        g.wmem(SHADOW, bytes(v ^ 255 for v in expected))
        assert resume(RET) == RET
        assert g.rmem(BUF, len(source)) == before and g.rmem(STOCK, 156) == stock
        assert g.rmem(SHADOW, 120) == expected
        assert word(base + plg["in_flight"]) == 0

    translations = re.findall(
        r'TRANSLATION\("([^"]+)", S5_LANG_(EN|ZH), "([^"]+)"\)',
        (ROOT / "plugins" / "lc3curve.c").read_text(encoding="utf-8"),
    )
    assert len(translations) == 28
    for key, lang, text in translations:
        g.wmem(BUF + 512, key.encode() + b"\0")
        ptr = call(core["s5_ui_tr_lang"], BUF + 512, int(lang == "ZH"))
        assert g.rmem(ptr, len(text.encode()) + 1) == text.encode() + b"\0"

    # Check both the published firmware label and the decoded selector getter.
    table = 0x06F1003C
    labels = {g.rmem(word(table + i * 8 + 4), 32).split(b"\0")[0]: word(table + i * 8)
              for i in range(72, 84)}
    assert labels[b"MODE_DIAL_MOVIE"] == 13 and labels[b"MODE_DIAL_M"] == 18
    pasm = tuple(labels[b"MODE_DIAL_" + k] for k in (b"P", b"A", b"S", b"M"))
    assert pasm == (11,16,17,18)
    for dial in (*pasm, 13):
        put(DIAL, dial)
        assert call(0x066411D0) == dial
    qturn, qmap, strip = 0x068B6488, 0x068B64F8, 0x0734CBD8
    expected = STOCK_SITES
    linked = {pc: word(pc) for pc in expected}
    assert all(linked[p] != expected[p] for p in linked)
    site = linked[SITE]
    assert word(base + plg["armed"]) == 0

    def store(p, v, length=4):
        g.wmem(p, v.to_bytes(length, "little"))

    def state(key):
        return word(base + plg[key])

    def hooked(pc, r0):
        g.bp(pc + 4)
        try:
            return vq.run_thumb(g, pc, RET, {pc + 4}, h, r0=r0, lr=RET)[1]
        finally:
            g.unbp(pc + 4)

    def tick():
        call(base + plg["tick"], 0, word(0x08AB6394))

    def seed():
        # Stable control snapshot modelled on the physical Q slot. No image assets.
        store(0x08A928B4, 0xBB)
        store(0x08A9288C, 0x70C5, 2)
        store(0x08CC5514, 0x36, 2)
        store(0x08CC4872, 3, 2)
        store(0x08CC4874, 10, 2)
        store(0x08CC487C, 0x08A6DC6C)
        store(0x08CC4A40, 92)
        store(0x08CC4A4C, 0xFFFFFF16)
        store(0x08CC557C, 0x32, 2)
        put(0x08CB0EF6, 0xE9)
        put(0x08A9322A, 0)
        put(0x08CC4A55, 0)
        put(0x08CA8504, 0)
        put(0x090C9462, 10)
        put(0x062AF0FB, 10)
        put(0x08A6DC86, 4)
        store(0x08A6DC88, 0x08A6AF54)
        rows = (0, 1, 2, 28, 14, 5, 6, 3, 4, 13, 29, 15, 16, 9, 10, 17, 23, 12, *range(30, 40))
        table = b"".join(struct.pack("<HBBI", i, 1 if i in (17, 23) or i >= 34 else 4, 1, 0) for i in rows)
        g.wmem(0x08A6AF54, table)
        store(0x0B392E90 + 8, 0x70C5, 2)
        for offset, length in ((0xACA, 1), (0xAD4, 1), (0x3AE2, 6), (0x3AEC, 4),
                               (0x3CC5, 1), (0x3CBC, 4), (0x47EC, 2)):
            g.wmem(0x0B392E90 + offset, g.rmem(0x08CC0D90 + offset, length))
        return table

    def leave():
        store(0x08A928B4, 1)
        store(0x08A9288C, 0x1001, 2)
        tick()

    def draw(name, lang=1, guarded=False):
        tick()
        canvas.fb.fill(0)
        if guarded or name in ("q-live", "no-display"):
            # An opaque stock glyph under the new badge must actually vanish.
            canvas.fb[3:58, 148:248] = (1, 0, 0, 1)
            canvas.fb[2, 147:249] = canvas.fb[58, 147:249] = (0, 1, 0, 1)
            canvas.fb[3:58, 147] = canvas.fb[3:58, 248] = (0, 1, 0, 1)
        if guarded:
            outside = canvas.fb.copy()
        call(core["s5_ui_set_lang_mode"], lang)
        call(core["s5_ui_on_poll_tick"])
        call(core["s5_ui_invalidate"])
        vq.run_thumb(g, 0x064C3CDA, RET, {RET}, h, r0=1, r1=2, lr=RET)
        assert canvas.snapshot_vg_state() == vg_pre
        assert not canvas.fb[:, 960:, :3].any() and not canvas.fb[640:, :, :3].any()
        if guarded:
            outside[3:58, 148:248] = canvas.fb[3:58, 148:248]
            assert (canvas.fb == outside).all(), "changed outside the 100x55 slot"
            assert set(canvas.paints) == set(paints) and canvas.fdl_paths == paths
        if name and name != "no-display":
            canvas.save_png(out / (name + ".png"), crop=(960, 640))

    put(RECORD, 0)
    put(LV, 1)
    put(STYLE, 10)
    put(SELECTED, 10)
    publish(orig)
    table = seed()
    # A hidden row must still run the original entry/trampoline safely.
    put(BUF+1024+12, 1)
    call(strip, BUF+1024)
    assert not state("in_flight") and not state("frames") and word(qmap)==0xFE20F602
    # Isolate the HUD presentation from the native PB1 replay in bridge.py.
    # 720x480 stock clip centre is 333, one step = 92 in PB coordinates.
    def point(x, active):
        store(base+plg["position"], 0x80000000 | (int(active)<<16) | (x & 65535))
    draw("q-before")
    assert not state("surface_ok") and state("hud_on")
    assert not canvas.fb[540:629,:,:3].any()
    point(425,False)
    draw("q-plain")
    assert state("surface_ok") and not canvas.fb[540:629,:515,:3].any()
    assert canvas.fb[564:570,537:541,0].min()>.8
    assert not canvas.fb[:530,:,:3].any()
    assert hooked(qturn, 0)==0 and state("armed") and not state("receipt")
    assert label()=="V-Log" and word(qmap)==0xFE20F602
    # One measured detent. Distances are in native menu coordinates.
    def check_pan(target):
        t=state("pan")
        assert t & 0x80000000
        got=[call(base+plg["shift_at"],t,ms) for ms in (0,49,50,100,150,200,249,250,350)]
        assert got==target,got
    check_pan([0,0,20,40,60,80,80,92,92])
    point(333,True)
    draw("q-on")
    assert not canvas.fb[298:400,:,:3].any()  # no press-Q subpanel
    assert canvas.fb[564:570,414:418,0].min()>.8
    assert not canvas.fb[540:629,:395,:3].any() and not canvas.fb[540:629,495:,:3].any()
    publish(target)
    assert label()=="LogC3 EI 800" and state("armed")==state("receipt")
    assert word(0x08A928B4)==0xBB
    if unload:
        # Reboot-only modules reject live removal. Whole-Core shutdown
        # still dispatches UNLOAD and must detach every resident site.
        assert state("registered") and state("online") and state("armed")
        stop = base + (plg["shutdown"] & ~1)
        g.bp(stop)
        try:
            pc, _ = vq.run_thumb(g, core["core_shutdown"], RET, {stop, RET}, h, lr=RET)
            assert pc == stop and g.rreg(1) == 0  # S5_DEINIT_UNLOAD
        finally:
            g.unbp(stop)
        assert resume(RET) == RET and g.rreg(0) == 0
        assert all(word(p) == v for p, v in expected.items()) and word(sleep) == before_boot
        assert not any(state(k) for k in ("registered", "online", "armed", "receipt",
                                         "in_flight", "joining", "pan"))
        publish(orig)
        print("[PASS] Whole-Core UNLOAD: 9/9 stock sites, no live hooks or selection, fresh stock packet")
        return
    leave()
    current_display = h[0x064C39DC]
    h[0x064C39DC] = lambda cpu: cpu.wreg(0, 0)
    try:
        draw("no-display")
        assert (canvas.fb[3:58, 148:248] == (1, 0, 0, 1)).all(), "missing display must preserve the OSD"
    finally:
        h[0x064C39DC] = current_display
    # Run the camera's actual PB1 text painter for this swap. Stub only
    # the GPU/allocator edge. Command evidence is independent of the host
    # font, which supplies a fill for the geometry test, not the outline.
    paints, paths = dict(canvas.paints), dict(canvas.fdl_paths)
    colors, draws = {}, []

    def paint_color(cpu):
        colors[cpu.rreg(0)] = cpu.rreg(1)

    def path_draw(cpu):
        handle, mode = cpu.rreg(0), cpu.rreg(1)
        size_px, txt = canvas.fdl_paths[handle]
        rgba = colors[canvas.bound_paints[mode]]
        assert mode in (1, 2) and size_px == 24
        assert canvas.state[0x1112] == 0x1801 and canvas.state[0x1104] == 0x2001
        assert abs(canvas.state[0x1110] - 5.28) < .001
        draws.append((txt, mode, rgba))
        if mode == 2:
            canvas.draw_fdl_path(handle, rgba)
        cpu.wreg(0, 0)

    edges = {0x065D9E22: paint_color, 0x072A33C4: path_draw}
    g.unbp(0x072A09F0)
    for addr, hook in edges.items():
        assert addr not in h
        h[addr] = hook
        g.bp(addr)
    try:
        draw("q-live")
        assert draws == [(txt, mode, rgba) for txt in ("ARRI", "LogC3")
                         for mode, rgba in ((1, 0x000000FF), (2, 0xFAFAFAFF))], draws
        assert set(canvas.paints) == set(paints) and canvas.fdl_paths == paths
    finally:
        for addr in edges:
            g.unbp(addr)
            del h[addr]
        g.bp(0x072A09F0)
    print("[PASS] Actual PB1 text draw: two black 5.28 px strokes before two white fills")

    box = canvas.fb[3:58, 148:248]
    assert (box[:, :, 3] == 0).sum() > 2750, "opaque live badge"
    assert (box[:, :, 0] == box[:, :, 1]).all(), "stock glyph remains"
    assert (box[:, :, 1] == box[:, :, 2]).all()
    assert (canvas.fb[[2, 58], 147:249, 1] == 1).all()
    assert (canvas.fb[3:58, [147, 248], 1] == 1).all()
    print("[PASS] Live badge clears to alpha zero, preserves border and GPU state")
    assert canvas.fb[10:16,168:172,0].min()>.8
    assert canvas.fb[12:16, 165, 3].min() > .8 and canvas.fb[12:16, 165, 0].max() < .1
    # Swap two independent framebuffers and protect every pixel outside
    # the HUD slot, including the four neighbouring lines and both corners.
    original_create = h[0x072A09B6]
    original_fb = canvas.fb
    buffers = [original_fb, original_fb.copy()]
    font = word(0x0B14BF4C)
    assert font
    for fault in ("second", "persistent", "no-font", "restoring", "pending"):
        if fault == "restoring":
            assert not toggle(0) and state("restoring")
        if fault == "pending":
            publish(orig)
            assert toggle(1) and not state("receipt")
        # Let the independent Luminol toast expire before checking the HUD.
        store(0x08AB6394, word(0x08AB6394) + 2500)
        for index, fb in enumerate(buffers):
            canvas.fb = fb
            seen = []

            def create(cpu):
                seen.append(cpu.rreg(0))
                if fault == "persistent" or (fault == "second" and len(seen) == 2):
                    cpu.wreg(0, 0)
                else:
                    original_create(cpu)
            h[0x072A09B6] = create
            if fault == "no-font":
                store(0x0B14BF4C, 0)
            try:
                draw("lc3-" + fault if not index else None, guarded=True)
                slot = fb[3:58, 148:248]
                assert (slot[:, :, 3] == 0).sum() > 2750
                if fault in ("pending", "restoring"):
                    for x in (180, 198, 216):
                        red, green, blue = fb[30, x, :3]
                        assert red > .9 and .55 < green < .85 and blue < .2
                    assert not fb[3:58, 230:248, 3].any()
                else:
                    if fault == "second":
                        assert len(seen) == 2
                    if fault == "persistent":
                        assert seen
                    # Independent line segments for both C and 3, with a
                    # transparent aperture and no leftover first-line ink.
                    for x, y in ((169, 12), (193, 31), (206, 16), (206, 44),
                                 (231, 16), (237, 26), (229, 29), (231, 44)):
                        assert fb[y, x, :3].min() > .8, (fault, index, x, y)
                    assert not fb[28, 207, 3]
            finally:
                h[0x072A09B6] = original_create
                store(0x0B14BF4C, font)
                canvas.fb = original_fb
        assert (buffers[0] == buffers[1]).all()
    publish(target)
    assert label() == "LogC3 EI 800"
    print("[PASS] 2 buffers x 5 HUD transitions/failures, no spill, no missing C3, no leaks")

    seed()
    store(0x08CC4872,0,2)
    store(0x0B392E90+0x3AE2,0,2)
    draw("q-grid")
    assert canvas.fb[130:246,590:706,:3].max()>.6
    assert not canvas.fb[:120,:,:3].any()
    seed()
    point(333,True)
    draw("q-return")
    assert hooked(qturn,1)==0 and not state("armed") and not state("receipt")
    check_pan([92,92,72,52,32,12,12,0,0])
    assert label()=="--" and word(qmap)==0xFE20F602
    publish(orig)
    point(425,False)
    draw("q-back",2)
    assert label()=="V-Log" and g.rmem(0x08A6AF54,len(table))==table
    assert not canvas.fb[540:629,:515,:3].any()
    assert not canvas.fb[:530,:,:3].any()
    leave()
    from types import SimpleNamespace
    host = SimpleNamespace(g=g, h=h, base=base, plg=plg, orig=orig, target=target, tick=tick,
                           state=state, draw=draw, leave=leave, label=label, publish=publish, toggle=toggle, call=call)
    if route:
        route(host)
    else:
        from lc3curve_routes import exercise_routes
        exercise_routes(host, RET)
    print("[PASS] Actual call sites, Q selector, HUD, native Q key untouched, control receipt and restore")

    put(RECORD, 0)
    put(LV, 1)
    put(STYLE, 0)
    put(SELECTED, 0)
    publish(orig)
    assert not toggle(1) and word(SITE) == site and label() == "--"
    put(STYLE, 10)
    put(SELECTED, 10)
    assert not toggle(2) and not toggle(0xFFFFFFFF)
    assert label() == "V-Log" and label("gamut") == "V-Gamut"
    assert label(cap=0) == label(cap=1) == "" and label(cap=3) == "V-"
    # A fresh request belongs only to the dial on which it was issued.
    for dial in pasm:
        put(DIAL, dial)
        publish(orig)
        assert label() == "V-Log"
        put(RECORD, 1)
        assert not toggle(1)
        put(RECORD, 0)
        assert toggle(1)
        publish(target)
        assert state("owner_dial") == dial and label() == "EI800 LV"
        assert not state("photo_token") and not state("photo_done") and not state("photo_miss")
        put(DIAL, 13)
        publish(orig)
        assert not state("armed") and not state("receipt")
        assert toggle(1)
        publish(target)
        put(DIAL, dial)
        publish(orig)
        assert not state("armed") and not state("receipt")
        assert toggle(1)
        publish(target)
        put(RECORD,1)
        publish(orig)
        assert not state("armed")
        put(RECORD,0)
        put(DIAL,13)
        publish(orig)
    print("[PASS] P/A/S/M preview, dial change cancellation both ways and still-mode recording exclusion")
    # Probe the installed still call on its real branch. Only the next
    # consumer is stubbed. A swap and its return do not prove JPEG output.
    base_ctx, pool, source28 = 0x08F9B390, 0x0A5E2560, 0x06EC6DD8
    branch, sink, sp28 = 0x0673C680, 0x0652911E, BUF + 0x5000
    guards28 = [(base_ctx, 19 * 0x170), (pool, 0x60), (sp28, 2400)]
    saved28 = [g.rmem(p, n) for p, n in guards28]
    originals28 = g.rmem(source28, 4*156)
    v28 = originals28[:156]
    expected28 = reference_g28(stock, originals28)
    assert g.rmem(base + plg['still_dy'], 56) == expected28
    assert hashlib.sha256(v28[:60]+expected28+v28[116:]).hexdigest() == '3aa66647b26afa25031e40e30db424dce31c7e58394807ede8fba20677c99692'
    print('[PASS] G28 independently regenerated from the stock grid, 28/28 exact')

    def shot_fixture(dial, level, variant, row=0):
        ctx = base_ctx+row*0x170
        tone = sp28+8
        ref = source28+156*level
        data = g.rmem(ref,156)
        store(ctx,31)
        store(ctx+8,pool)
        store(ctx+0xAC,0)
        store(pool,0x100+dial)
        put(pool+0x5A,10)
        s = bytearray([0xA5]*2028)
        struct.pack_into('<III',s,0,dial,65+level,ref)
        struct.pack_into('<I',s,180,ref)
        s[24:180]=s[196:352]=data
        if variant=='ext':store(ctx+0xAC,1)
        if variant=='misaligned':store(ctx+8,pool+1)
        if variant=='range':store(ctx+8,pool+34*0xF90)
        if variant=='context':ctx+=4
        if variant=='before':ctx=base_ctx-0x170
        if variant=='after':ctx=base_ctx+19*0x170
        if variant=='max_meta':store(ctx,254)
        if variant in ('movie','both'):store(pool,0x10112)
        if variant=='class':put(pool+0x5A,16)
        if variant in ('legacy','both'):struct.pack_into('<I',s,0,256)
        if variant=='ref':struct.pack_into('<I',s,180,ref+4)
        if variant=='level':struct.pack_into('<I',s,4,69)
        if variant in ('first','second'):s[24 if variant=='first' else 196]^=1
        if variant=='foreign':tone+=288
        if variant=='badalign':tone+=2
        g.wmem(tone,bytes(s))
        seen=[]
        expected=bytearray(s)
        if variant=='ok':
            expected[84:140]=expected[256:312]=expected28
        def read_at_consumer(vm):
            assert (vm.rreg(0),vm.rreg(1),vm.rreg(2))==(ctx,tone,BUF+0x6500)
            assert vm.rmem(tone,len(s))==expected, (dial,level,variant)
            seen.append(1)
            vm.wreg(0,0xFFFFFFFF)
        last = state("photo_seen")
        status, done, miss=state("in_flight"),state("photo_done"),state("photo_miss")
        _,rv=vq.run_thumb(g,branch,sp28,{branch+4},{**h,sink:read_at_consumer},
                          r0=ctx,r1=tone,r2=BUF+0x6500,lr=RET)
        assert seen==[1] and rv==0xFFFFFFFF and state("in_flight")==status==0
        assert g.rmem(tone,len(s))==s and g.rmem(source28,4*156)==originals28
        assert state('photo_done')-done==int(variant=='ok')
        assert state('photo_miss')-miss==int(variant not in ('ok', 'lost'))
        assert state("photo_seen") == last + 1
        if state("armed"):
            assert not (state("photo_seq") & 1)
            assert state("photo_task") == last + 1 and state("photo_dial") == dial
            assert state("photo_downstream") == 0xFFFFFFFF
            assert state("photo_token") == state("armed")
            if variant in ("movie", "legacy", "both"):
                bits, name = {"movie": (5, "SET"), "legacy": (6, "OBJ"), "both": (7, "BOTH")}[variant]
                assert state("photo_result") == 3 and state("photo_modes") == bits
                suffix = {"SET": "设置", "OBJ": "对象", "BOTH": "两处"}[name]
                assert label().endswith(("03 " + name, "03 " + suffix))
            if variant == "ok":
                assert state("photo_result") == 0 and state("photo_modes") == 4
            if variant == "before-live":
                assert state("photo_result") == 7
    g.bp(branch+4)
    g.bp(sink)
    try:
        for dial in pasm:
            put(DIAL,dial)
            publish(orig)
            assert toggle(1)
            shot_fixture(dial,0,'before-live')
            publish(target)
            for level in range(4):
                shot_fixture(dial,level,'ok')
            if dial==18:
                for row in range(1,19):
                    shot_fixture(dial,row % 4,'ok',row)
            for fault in ('before','after','max_meta','ext','misaligned','range','context','movie','class','legacy',
                          'ref','level','first','second','foreign','badalign'):
                shot_fixture(dial,0,fault,18)
            assert not toggle(0)
            publish(orig)
        assert state('photo_done')==34 and state('photo_miss')==68
        assert toggle(1)
        publish(target)
        shot_fixture(18, 1, "both")
        shot_fixture(18, 1, "ok")
        assert label() in ("EI800 LV / G28 swap", "EI800 G28 已换入")
        old_task, old_token = state("photo_task"), state("photo_token")
        assert not toggle(0)
        publish(orig)
        assert toggle(1)
        publish(target)
        assert label() == "EI800 LV" and state("armed") != old_token
        # A normal LV exit with no intervening stock packet is not a loss.
        put(LV, 2)
        shot_fixture(18, 2, "ok")
        assert state("photo_task") == old_task + 1
        assert state("photo_token") == state("armed")
        publish(orig)
        put(LV, 1)
        tick()
        assert not state("armed") and not state("receipt") and label() == "V-Log"
        done = state("photo_done")
        shot_fixture(18, 2, "lost")
        assert state("photo_done") == done
        assert toggle(1)
        publish(target)
        g.wmem(SHADOW, orig)
        shot_fixture(18, 2, "before-live")
        tick()
        assert not state("armed") and state("photo_done") == done
        print("[PASS] Task generations, PHOTO-03 SET/OBJ/BOTH, LV exit and stale photo rejection")
    finally:
        g.unbp(sink)
        g.unbp(branch+4)
        for (p,n),b in zip(guards28,saved28):
            g.wmem(p,b)
        put(DIAL,13)
    print("[PASS] Baseline 34 double swaps, 19 contexts, 68 negative calls; inputs restored even on error")
    guards = ((DIAL, 19), (DIAL, 22), (DIAL, 23), (LV, 2), (STYLE, 0), (SELECTED, 30))
    for addr, other in guards:
        saved = g.rmem(addr, 1)
        put(addr, other)
        assert not toggle(1) and word(SITE) == site
        assert label() == label("gamut") == "--"
        g.wmem(addr, saved)
    g.wmem(SHADOW, bytes(120))
    assert not toggle(1) and label() == label("gamut") == "--" and word(SITE) == site
    publish(orig)
    # Mismatched neighbour must not be patched, even with a valid control.
    neighbor = g.rmem(SITE - 4, 4)
    g.wmem(SITE - 4, bytes(4))
    assert not toggle(1) and word(SITE) == site
    g.wmem(SITE - 4, neighbor)
    for i in range(8):
        put(RECORD, 1)
        assert not toggle(1) and word(SITE) == site
        put(RECORD, 0)
        assert toggle(1) and word(SITE) == site
        # A corrupted private packet must not reach the consumer.
        pos = base + plg["curve"] + (0, 10, 106, 202)[i % 4]
        saved = g.rmem(pos, 1)
        put(pos, saved[0] ^ 1)
        publish(orig)
        g.wmem(pos, saved)
        assert label() == "V-Log"  # no false positive before the stock publication
        publish(target)
        assert label() == "LogC3 EI 800"
        put(RECORD, 1)
        assert toggle(0) and word(SITE) == site
        publish(target)
        put(RECORD, 0)
        for addr, other in guards:
            saved = g.rmem(addr, 1)
            put(addr, other)
            publish(orig)
            g.wmem(addr, saved)
            if addr == LV:
                assert state("armed") and not state("receipt")  # pending, never confirmed
            else:
                assert not state("armed")
                publish(orig)
                assert toggle(1)
        altered = bytearray(source)
        altered[60 + 2 * (i + 6)] ^= 1
        g.wmem(BUF, bytes(altered))
        publish(pack(altered))
        assert label() == label("gamut") == "--"
        g.wmem(BUF, source)
        publish(target)
        assert not toggle(0) and word(SITE) == site
        assert label() == "--" and not state("receipt")  # stale EI 800 is not a fresh acknowledgement
        publish(orig)
        assert label() == "V-Log"
    assert vq.read_ledger(g, ledger_addr) == ledger
    print("[PASS] 8 on/off cycles, record lock both ways, nonmatching source, dial, live view, status and locales")
    # A late, first-time publication must not engage after REC or timeout.
    for during_rec in (0, 1):
        assert toggle(1) and not state("receipt")
        if during_rec:
            put(RECORD, 1)
        else:
            store(0x08AB6394, (word(0x08AB6394) + 6000) & 0xFFFFFFFF)
        publish(orig)
        assert not state("armed") and not state("receipt")
        put(RECORD, 0)
        tick()
    # Old driver contents cannot acknowledge a new request.
    assert toggle(1)
    g.wmem(SHADOW, target)
    assert label() == "--" and not state("receipt")
    publish(target)
    assert state("receipt") == state("armed")
    assert not toggle(0)
    publish(orig)
    print("[PASS] Cleared late REC, six-second timeout and stale readback")
    for failure in ("before", "during", "shadow", "producer"):
        assert toggle(1)
        publish(target)
        put(RECORD, int(failure != "before"))
        if failure == "shadow":
            g.wmem(SHADOW, orig)
        elif failure == "producer":
            altered = bytearray(source)
            altered[80] ^= 1
            g.wmem(BUF, bytes(altered))
            publish(pack(altered))
            g.wmem(BUF, source)
        else:
            put(LV, 2)
            publish(orig)
            put(LV, 1)
        tick()
        assert not state("armed") and not state("receipt")
        put(RECORD, 1)
        for _ in range(2):
            publish(orig)
            assert not toggle(1) and label() == "V-Log"
        put(RECORD, 0)
        tick()
        publish(orig)
    print("[PASS] Receipt loss before/during REC, shadow drift and wrong producer stay on stock")
    pb = (strip, 0x0733A39C, 0x072EB7EC)
    pb_header = 0x07267000
    assert word(pb_header) == 0x44414F4C
    count = call(core["s5_hook_active_count"])
    ids = tuple(state(k) for k in ("strip_id", "title_id", "mark_id"))
    # A new PB1 copy overwrites code but does not update the core's site
    # table. Do not attach while recording, before LOAD, or to foreign code.
    for fault in ("reload", "record", "foreign", "anchor", "header", "one"):
        assert toggle(1)
        publish(target)
        put(RECORD, int(fault == "record"))
        for addr in pb[:1] if fault == "one" else pb:
            store(addr, expected[addr])
        if fault == "foreign":
            store(pb[1], 0xBF00BF00)
        if fault == "header":
            store(pb_header, 0)
        if fault == "anchor":
            store(strip + 4, 0)
        words = {addr: word(addr) for addr in pb}
        assert label() in ("Curve UI unavailable", "曲线接口未就绪")
        for cap in (1, 2, 5, 8, 15):
            assert len(label(cap=cap).encode()) < cap
        tick()
        assert not state("armed") and not state("receipt")
        if fault not in ("reload", "one"):
            for _ in range(3):
                tick()
            assert not state("online") and not toggle(1)
            assert all(word(a) == v for a, v in words.items())
            publish(orig)
            put(RECORD, 0)
            store(pb_header, 0x44414F4C)
            store(strip + 4, 0x7B004604)
            if fault == "foreign":
                store(pb[1], expected[pb[1]])
        for _ in range(4):
            tick()
        assert state("online") and not state("armed")
        assert all(word(a) == v for a, v in linked.items())
        assert call(core["s5_hook_active_count"]) == count
        assert ids == tuple(state(k) for k in ("strip_id", "title_id", "mark_id"))
        publish(orig)
        assert label() == "V-Log"
    print("[PASS] PB1 full/partial reload, REC, foreign code, anchor, LOAD; no duplicate IDs or auto-arm")

    name, stage, sp = BUF + 768, BUF + 1024, RET - 0x1800
    g.wmem(name, NAME.encode() + b"\0")
    g.wmem(stage, binary)
    payload, bss, relocs = struct.unpack_from("<III", binary, 12)
    assert ledger["arena_used"] == (payload + max(bss, relocs * 4) + 127) & ~127
    raw_ledger = g.rmem(ledger_addr, 80 + 24 * 56)
    image = g.rmem(base, payload)
    tramp = {state(k) & ~1: g.rmem(state(k) & ~1, 16) for k in ("next_strip", "next_mark")}

    def busy(replace):
        # A separate emulated stack lets us also suspend a real callback at
        # its entry, inside its body, and on the final return instruction.
        saved = [g.rreg(i) for i in range(16)]
        cpsr = g.rreg(25)
        before = g.rmem(SHADOW, 120)
        tokens = state("armed"), state("receipt")
        g.wmem(sp, bytes(8))
        cmd = "s5_plugin_hot_load" if replace else "s5_plugin_unload"
        _, rc = vq.run_thumb(g, core[cmd], sp, {RET}, h, r0=name, r1=stage, r2=len(binary), r3=0, lr=RET)
        assert rc == 0xFFFFFFF9, (cmd, hex(rc))  # S5_ERR_BUSY
        assert raw_ledger == g.rmem(ledger_addr, len(raw_ledger))
        assert image == g.rmem(base, payload)
        assert before == g.rmem(SHADOW, 120)
        assert tokens == (state("armed"), state("receipt"))
        assert all(word(p) == v for p, v in linked.items())
        assert all(g.rmem(a, len(data)) == data for a, data in tramp.items())
        g.wreg(25, cpsr)
        for i, value in enumerate(saved):
            g.wreg(i, value)

    for active in (0, 1):
        for recording in (0, 1):
            for replace in (False, True):
                put(RECORD, 0)
                assert toggle(active) == active
                packet = target if active else orig
                publish(packet)
                put(RECORD, recording)
                busy(replace)
                publish(packet)
                assert bool(state("armed")) == bool(state("receipt")) == bool(active)
                assert label() == ("LogC3 EI 800" if active else "V-Log")
                assert call(core["s5_hook_active_count"]) == count
    print("[PASS] 8/8 idle/REC x off/on x unload/replace busy; ledger, hooks, image, next packet intact")

    entry = base + (plg["gamma_call"] & ~1)
    body = g.rmem(entry, plg["gamma_size"])
    returns = []
    for off in range(0, len(body) - 3, 2):
        lo, hi = struct.unpack_from("<HH", body, off)
        if (lo == 0xE8BD and hi & 0x8000) or lo & 0xFF00 == 0xBD00:
            returns.append(entry + off)
    assert returns, "cannot locate Thumb pop {...,pc} in this build"
    for phase, stops, depth in (("entry", [entry], 0), ("consumer", [consumer], 1), ("return", returns, 0)):
        for pc in stops:
            g.bp(pc)
        try:
            pc, _ = vq.run_thumb(g, 0x06515328, RET, {*stops, RET}, h, r0=BUF, lr=RET)
            assert pc in stops and state("in_flight") == depth, (phase, hex(pc))
            busy(False)
            busy(True)
        finally:
            for pc in stops:
                g.unbp(pc)
        assert resume(RET) == RET and not state("in_flight")
        publish(target)
    print("[PASS] Suspended ARM callback before increment, inside consumer and after decrement; resumed safely")
    put(RECORD, 0)
    publish(target)
    g.wmem(sleep + 4, b"\x00\xbf\x00\xbf")
    g.bp(sleep + 4)
    vq.run_thumb(g, sleep, RET, {sleep + 4}, h, lr=RET)
    assert all(word(p) == v for p, v in expected.items()) and word(sleep) == before_boot
    print("[PASS] Active power-off restored all nine call sites and shutdown")



def boot_edge(phase, g, h, ledger_addr, core, plg, binary):
    """Run the loader on a separate boot. Never reuse state from exercise()."""
    def word(p):
        return int.from_bytes(g.rmem(p, 4), "little")

    def store(p, v):
        g.wmem(p, struct.pack("<I", v))

    def call(p, a=0):
        return vq.run_thumb(g, p, RET, {RET}, h, r0=a, lr=RET)[1]

    pb = (0x0734CBD8, 0x0733A39C, 0x072EB7EC)
    header, stop, sleep = 0x07267000, 0x064759CA, 0x0644F9BE
    magic = word(header)
    assert magic == 0x44414F4C
    original_sleep = word(sleep)
    if phase == "delayed":
        store(header, 0)
    trap = core.get("s5_hook_bind_resident", 0) & ~1
    assert bool(trap) == (phase != "legacy")
    if phase == "partial":
        g.bp(trap)
    store(0x08AB6394, 1000)
    g.wmem(TRIGGER, struct.pack("<II", 3, 1))
    pc, _ = vq.run_thumb(g, 0x064759C6, RET, {stop, trap}, h, r0=TRIGGER)
    if phase == "partial":
        # Stop before the first binding. Refuse only the last of nine by
        # injecting an invalid kind into this VM's relocated descriptor.
        assert pc == trap
        g.unbp(trap)
        first = g.rreg(0)
        last = first + 8 * 28
        assert word(first) == SITE and word(last) == pb[2] and word(last + 8) == 2
        store(last + 8, 0)
        pc, _ = vq.run_thumb(g, trap, g.rreg(13), {stop}, h,
                             *(g.rreg(i) for i in range(4)), lr=g.rreg(14))
    assert pc == stop
    ledger = vq.read_ledger(g, ledger_addr)
    rec = ledger["records"][0]
    base = rec["load_base"]
    if phase == "legacy":
        assert rec["name"] == NAME and not ledger["loaded_count"] and ledger["failed_count"] == 1
        assert rec["status"] == 6 and rec["init_rc"] == -1, rec
        assert all(word(k) == v for k, v in STOCK_SITES.items())
        print("[PASS] ABI 3.0 refused before registration, ERR_INIT -1, 9/9 stock sites intact")
        return
    assert base and ledger["arena_used"] and rec["name"] == NAME
    if phase == "partial":
        assert ledger["loaded_count"] == 0 and ledger["failed_count"] == 1, ledger
        assert rec["status"] == 6 and rec["init_rc"] == -6
        assert all(word(addr) == val for addr, val in STOCK_SITES.items())
        branches = struct.unpack("<9I", g.rmem(base + plg["branch_words"], 36))
        assert all(branches[:8]) and not branches[8]
        addr = word(base + plg["next_strip"]) & ~1
        assert word(addr) == STOCK_SITES[pb[0]]
        code = g.rmem(base, rec["payload_size"])
        g.wmem(BUF, NAME.upper().encode() + b"\0")
        g.wmem(BUF + 256, binary)
        assert call(core["s5_plugin_unload"], BUF) == 0xFFFFFFF9
        g.wmem(RET - 8, bytes(8))
        _, rc = vq.run_thumb(g, core["s5_plugin_hot_load"], RET - 8, {RET}, h,
                             r0=BUF, r1=BUF + 256, r2=len(binary), r3=0, lr=RET)
        assert rc == 0xFFFFFFF9 and ledger == vq.read_ledger(g, ledger_addr)
        assert code == g.rmem(base, len(code)) and word(addr) == STOCK_SITES[pb[0]]
        print("[PASS] Failure after 8/9: owner detached, code and trampoline retained, reload refused")
    else:
        assert ledger["loaded_count"] == 1 and not ledger["failed_count"], ledger
        assert word(base + plg["registered"]) and not word(base + plg["online"])
        assert all((word(a) == v) == (a in pb) for a, v in STOCK_SITES.items())
        count = call(core["s5_hook_active_count"])
        call(base + plg["tick"])
        store(header, magic)
        g.wmem(RECORD, b"\x01")
        call(base + plg["tick"])
        assert all(word(a) == STOCK_SITES[a] for a in pb)
        g.wmem(RECORD, b"\x00")
        call(base + plg["tick"])
        assert word(base + plg["online"]) and not word(base + plg["armed"])
        assert all(word(a) != v for a, v in STOCK_SITES.items())
        assert call(core["s5_hook_active_count"]) == count + 3
        store(pb[1], 0xBF00BF00)
        call(base + plg["tick"])
        assert not word(base + plg["online"])
        print("[PASS] Late LOAD: 6 fixed + 3 delayed after REC, never reusing a foreign site")
    g.wmem(sleep + 4, b"\x00\xbf\x00\xbf")
    g.bp(sleep + 4)
    vq.run_thumb(g, sleep, RET, {sleep + 4}, h, lr=RET)
    assert word(sleep) == original_sleep
    for a, v in STOCK_SITES.items():
        assert word(a) == (0xBF00BF00 if phase == "delayed" and a == pb[1] else v)
    assert not call(core["s5_hook_active_count"])
    print("[PASS] Power-off after", phase, "preserves foreign words and removes every owned site")


def main(route=None):
    if not __debug__:
        raise RuntimeError("Assertions must be enabled for this suite")
    registry = json.loads((ROOT / "registry/s5_v29.json").read_text(encoding="utf-8"))
    symbols_by_name = {row["name"]: row for row in registry["symbols"]}
    for name, addr in (("s5_fw_egl_get_current_display", 0x064C39DC),
                       ("s5_fw_egl_get_current_surf", 0x064C3952)):
        entry = symbols_by_name[name]
        assert int(entry["addr"], 16) == addr and entry["isa"] == "thumb" and entry["group"] == "gfx"
    source = (ROOT / "plugins/lc3curve.c").read_text(encoding="utf-8")
    calls = re.findall(r"^#define lc_((?:vg|text)_\w+) .*?uintptr_t\)(0x[\da-f]+)u\)$", source, re.M)
    assert len(calls) == 14
    for call, target in calls:
        row = symbols_by_name["s5_fw_" + call]
        assert row["isa"] == "thumb" and int(row["addr"], 16) + 1 == int(target, 16)
    parser = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__))
    parser.add_argument("--legacy-core-dir", type=Path,
                        help="Only check safe rejection using an already built ABI 3.0 tree")
    args = parser.parse_args()
    if args.legacy_core_dir:
        args.mod_manifest = args.legacy_core_dir / "build" / "mod_manifest.json"
        args.mod_bin = args.legacy_core_dir / "out" / "S5_DK.BIN"
    syms = json.loads(args.mod_manifest.read_text(encoding="utf-8"))["exported_symbols"]
    core = symbols(args.mod_manifest.parent / "s5_devkit_core.elf")
    plg = {} if args.legacy_core_dir else symbols(args.mod_manifest.parent / "plg_lc3curve.elf")
    sd = {
        r"A:\S5_DK.BIN": args.mod_bin.read_bytes(),
        r"A:\MODS\LIST.TXT": NAME.encode() + b"\n",
        r"A:\MODS\lc3curve.s5p": (args.mods_dir / NAME).read_bytes(),
    }
    before = dict(sd)
    with tempfile.TemporaryDirectory(prefix="s5-ei800-") as tmp:
        out = Path(tmp) / "unpacked"
        subprocess.run([
            "node", str(ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(out), "--indices", "3,5,7",
        ], check=True)
        loads = [(out / "03_program.bin", 0x06280000), (out / "05_postboot1.bin", 0x07267000),
                 (out / "07_postboot3.bin", 0x07707000)]
        phases = ("legacy",) if args.legacy_core_dir else ("partial", "delayed", "unload", "normal")
        for phase in phases:
            with vq.QemuBox(vq.resolve_qemu_bin(args.qemu), "3G", loads, Path(tmp) / phase) as box:
                g = box.gdb
                g.wmem(RET, b"\x00\xbf\x00\xbf")
                # Stub EGL bodies AFTER real 4B prologues so inline hooks + trampolines execute natively
                g.wmem(0x064C1120, bytes.fromhex("0120bde8f087"))
                g.wmem(0x064C33F2, bytes.fromhex("0120bde8f087"))
                g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
                g.bp(RET)
                vq.enable_normal_mmu(g, trap=RET)
                vg = vq.OpenVGCanvas(1024, 768)
                # Host-side HLE font only. The default verifier's Linux Noto paths are absent here.
                from PIL import ImageFont
                from functools import lru_cache
                @lru_cache(maxsize=30)
                def windows_font(px):
                    return ImageFont.truetype("C:/Windows/Fonts/msyh.ttc",size=max(8,px))
                if Path("C:/Windows/Fonts/msyh.ttc").is_file():
                    vg._get_pil_font = windows_font
                vg_pre = vg.snapshot_vg_state()
                h, _c, canvas = vq.make_hle(sd, vg)
                # eglGetCurrentDisplay, same EGL display as the swap below.
                h[0x064C39DC] = lambda cpu: cpu.wreg(0, 1)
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


                for addr in [*h, 0x064759CA, 0x06475E66, 0x06642F60, 0x0685942E, 0x066C0DA0, 0x066C1140]:
                    g.bp(addr)
                if phase in ("normal", "unload"):
                    exercise(g, h, int(syms["g_plugin_ledger"], 16), core, plg, sd[r"A:\MODS\lc3curve.s5p"], canvas, vg_pre, ROOT / "out", route, phase == "unload")
                else:
                    boot_edge(phase, g, h, int(syms["g_plugin_ledger"], 16), core, plg, sd[r"A:\MODS\lc3curve.s5p"])
                assert sd == before
    assert sd == before
    print("[PASS] Virtual SD unchanged")


if __name__ == "__main__":
    main()
