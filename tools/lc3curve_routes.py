"""Q and Photo Style regression for the existing DC-S5 L2 suite.

Use decoded key events and synthetic list descriptors. Execute the stock
event router, scrolling, PB1 provider and layout, the installed callbacks
and the real control packer. Requires only the suite's existing local L2
inputs. This does not test physical key decoding, the LCD or recorded pixels.
"""
import struct

import verify_qemu as vq

ROUTER, KEY = 0x066BE878, 0x0F000002
STRIP, BOX, CELLS = 0x0734CBD8, 0x0B3BADD8, 0x0B3BB368
PB, ROWS, SLOTS = 0x0B392E90, 0x08A6AF54, 0x08A6DC6C
ACTIVITY, PAGE, ROW = 0x08A928B4, 0x08A9288C, 0x08CC4872
CLOCK, DIAL, PENDING = 0x08AB6394, 0x08CA96BA, 0x08CA8504
SCROLL, MOVING = 0x08CC4A4C, 0x08CC4A55
STYLES = (0, 1, 2, 28, 14, 5, 6, 3, 4, 13, 29, 15, 16, 9, 10, 17, 23, 12, *range(30, 40))


def exercise_routes(host, ret):
    g, state = host.g, host.state
    assert not state("position") and not state("armed")

    def put(addr, value, size=4):
        g.wmem(addr, value.to_bytes(size, "little"))

    def read(addr, size=4):
        return int.from_bytes(g.rmem(addr, size), "little")

    def mirror(page):
        put(PB + 8, page, 2)
        for off, n in ((0xACA, 1), (0xAD4, 4), (0x3AE2, 14), (0x3CBC, 4), (0x3CC5, 1), (0x47CE, 48)):
            g.wmem(PB + off, g.rmem(0x08CC0D90 + off, n))

    def q_page(page, dial, slot):
        put(DIAL, dial, 1)
        put(0x08A928BC, 1)
        put(ACTIVITY, 0xBB)
        put(PAGE, page, 2)
        put(ROW, slot, 2)
        put(ROW + 2, 10, 2)
        put(ROW + 10, SLOTS)
        put(0x08CC5514, 0x36, 2)
        g.wmem(0x08CC555E, bytes(48))
        put(0x08CC555E + (page & 1) * 24 + 2 * slot, 0x32, 2)
        put(0x08CB0EF6, 0xE9 if page & 1 else 0, 1)
        g.wmem(SLOTS, b"".join(struct.pack("<HBBI", i, 4 if i == slot else 1, 1, ROWS if i == slot else 0)
                                for i in range(12)) + b"\xff\xff")
        hidden = {17, 23, *range(34, 40)}
        if page == 0x70C4:
            hidden.add(12)
        ids = [i for i in STYLES if i not in hidden]
        rows = b"".join(struct.pack("<HBBI", i, 1 if i in hidden else 4, 1, 0) for i in STYLES)
        g.wmem(ROWS, rows + b"\xff\xff")
        put(0x08CC4A3C, 560)
        put(0x08CC4A40, 92)
        host.call(0x068B862E, ROWS, 10)  # stock compacted scroll list and initial offset
        assert read(SCROLL) == 1054 and read(0x08CC4A44) == len(ids)
        mirror(page)
        # One PB1 assignment points to the local firmware's stock icon table.
        g.wmem(0x0B1C643C, struct.pack("<IIIH", 0x32, 0x07507A56, 0, 0xFFFF))
        box = bytearray(248)
        struct.pack_into("<4H", box, 0, 53, 408, 560, 60)
        struct.pack_into("<H", box, 14, 0x101A)
        struct.pack_into("<I", box, 20, STRIP + 1)
        struct.pack_into("<BBHHHIIh", box, 228, len(ids), 1, 92, 60, 0, 0x07302BB1, 0x0734CB57, -1054)
        cells = bytearray(52 * len(ids))
        for j, sid in enumerate(ids):
            struct.pack_into("<I", box, 24 + 4 * j, CELLS + 52 * j)
            off = j * 52
            struct.pack_into("<HH", cells, off + 4, 82, 60)
            struct.pack_into("<III", cells, off + 16, sid, 0x0734C913, 0x2F08 if sid == 10 else 0)
            struct.pack_into("<I", cells, off + 32, 0x0734C695)
            struct.pack_into("<H", cells, off + 42, 0x70)
        g.wmem(BOX, bytes(box))
        g.wmem(CELLS, bytes(cells))
        return ids

    def publish(active):
        count = state("packets")
        host.publish(host.target if active else host.orig)
        host.tick()
        assert state("packets") == count + 1
        assert bool(state("armed")) == active and state("armed") == state("receipt")
        label = "LogC3 EI 800" if dial == 13 else "EI800 LV"
        assert host.label() == (label if active else "V-Log")

    def paint(active, shift):
        # Zero input coordinates in q_page force the stock second
        # layout pass to supply each output. Never seed the plugin's position.
        draws.clear()
        frames = state("frames")
        host.call(STRIP, BOX)
        assert state("frames") == frames + 1 and not state("in_flight")
        assert state("position") == 0x80000000 | (int(active) << 16) | (425 - shift)
        assert g.rmem(BOX, 248) == owner and g.rmem(CELLS, len(cells)) == cells
        assert g.rmem(ROWS, 226) == table and g.rmem(SLOTS, 98) == slots
        first = host.base + host.plg["frame"] + 248
        projected = ids[:15] + [10] + ids[15:]
        assert draws == [first + i * 52 for i in range(len(projected))]
        data = g.rmem(first, 52 * len(projected))
        for i, sid in enumerate(projected):
            off = i * 52
            x, y = struct.unpack_from("<HH", data, off)
            key, _, icon = struct.unpack_from("<III", data, off + 16)
            dx = struct.unpack_from("<h", data, off + 38)[0]
            assert (key, x + dx, y) == (sid, 58 + i * 92 - 1054 - shift, 408)
            assert data[off + 12] == int(i == 15)
            if sid == 10:
                assert icon == 0x2F08
            if i != 15:
                assert data[off + 44] == (4 if i == 14 and not active else 0)
        host.tick()

    def scroll(active):
        host.call(ROUTER, KEY, 17 if active else 16)
        assert read(ROW + 2, 2) == 10 and not read(MOVING, 1)
        assert bool(state("armed")) == active and not state("receipt") and state("pan")
        start = read(CLOCK)
        for age, step in ((0, 0), (49, 0), (50, 20), (100, 40), (150, 60), (200, 80), (250, 92)):
            put(CLOCK, (start + age) & 0xFFFFFFFF)
            paint(active, step if active else 92 - step)
        assert not state("pan")
        publish(active)

    def neighbor():
        # Real Q movement through hidden rows. No sensor or style worker is
        # attached, so this checks cursor travel and delayed joining only.
        for key, sid, offset in ((17, 30 if page == 0x70C4 else 12, 1146), (16, 10, 1054)):
            host.call(ROUTER, KEY, key)
            assert read(ROW + 2, 2) == sid and read(MOVING, 1) == 1
            assert not state("armed") and bool(state("joining")) == (key == 16)
            host.call(0x068B910A)  # finish the native animation
            assert not read(MOVING, 1) and read(SCROLL) == offset
            mirror(page)
            host.tick()
            publish(key == 16)
        paint(True, 92)

    def exit_q(key):
        # End where the camera has set page and activity, before unrelated
        # live-view tasks. An ordinary return instead of this stop is a failure.
        stop = 0x067FD0B4
        g.bp(stop)
        try:
            at, _ = vq.run_thumb(g, ROUTER, ret, {stop, ret}, host.h, r0=KEY, r1=key, lr=ret)
            assert at == stop and (read(ACTIVITY), read(PAGE, 2)) == (1, 0x1001)
        finally:
            g.unbp(stop)
        host.tick()
        assert not state("position") and not state("pan") and not state("surface_ok")
        publish(True)

    def detail(initial, cancel):
        # Capture the settings and parent context. The 1003 dispatcher itself
        # must decide SET or Back and issue any restore notification.
        parent, item = (0x10CD, 0xB2) if dial == 13 else (0x1002, 0x32)
        put(0x08A93738, parent, 2)
        put(0x08B11472, item, 2)
        put(0x08A75C6C, 0xFFFF, 2)
        put(0x08A92BAC, 1, 1)
        put(0x08A92BAB, 0, 1)
        put(0x08CC4884, 0, 1)
        put(ACTIVITY, 41)
        put(PAGE, 0x1003, 2)
        put(ROW, 0, 2)
        put(0x08CC1866, len(ids), 1)
        put(0x08CC1867, 15, 1)
        g.wmem(0x08CAD300, g.rmem(0x062AF000, 0x1D1C))
        mirror(0x1003)
        assert bool(state("armed")) == initial
        host.call(ROUTER, KEY, 3 if initial else 4)
        assert state("menu_stamp") and not state("receipt") and bool(state("armed")) != initial
        publish(not initial)
        host.call(ROUTER, KEY, 10 if cancel else 7)
        assert (read(ACTIVITY), read(PAGE, 2), read(ROW, 2)) == (2, parent, item)
        assert not state("menu_stamp") and not state("in_flight")
        assert read(0x08CC4884, 1) == int(not cancel)
        assert read(0x08A92BAB, 1) == read(PENDING, 1) == int(cancel)
        assert read(0x062AF0FB, 1) == read(0x08CC185A, 1) == read(0x08CC1864, 1) == 10
        if cancel:
            host.tick()
            assert not state("armed") and bool(state("resume_wait")) == initial
            put(PENDING, 0, 1)  # emulate worker completion for the same native SID
        host.tick()
        publish(initial if cancel else not initial)
        assert not state("resume_wait") and g.rmem(ROWS, 226) == table

    draws = []

    def noop(cpu):
        cpu.wreg(0, 0)

    # HLE edges only. Leave the stock list builder (068B862E), item provider
    # (07302BB0), detail dispatcher (068A5664) and restore (06465C28) intact.
    extra = {pc: noop for pc in (
        0x0733B006, 0x0738E1F8,              # clip and touch areas
        0x066BED2C, 0x0645CED6,              # activity and settings notifications
        0x06687D04, 0x06627046, 0x068B5526,  # unrelated option rebuilds
        0x0681488E, 0x0647385E,              # live-view services
    )}
    extra[0x0734C912] = lambda cpu: draws.append(cpu.rreg(0))
    assert not extra.keys() & host.h.keys()
    # Keep the default suite independent of the last synthetic clock/bank.
    saved = [(p, g.rmem(p, n)) for p, n in (
        (DIAL, 1), (CLOCK, 4), (0x08A928BC, 4), (0x08A92BA8, 24), (0x08A93734, 28),
        (0x08B11470, 96), (0x08A75C6C, 2), (0x08CB0EF6, 1), (0x08CC555E, 48),
        (PB + 8, 2), (0x0B1C643C, 14), (0x08CC1866, 2), (0x08CC4870, 84),
        (SCROLL - 16, 44), (0x08AFA330, 140), (ROWS, 226), (SLOTS, 98),
        (BOX, 248), (CELLS, 20 * 52), (0x08CAD300, 0x1D1C),
    )]
    installed = []
    try:
        for pc, handler in extra.items():
            g.bp(pc)
            installed.append(pc)
            host.h[pc] = handler
        for page, dial, slot, leave in ((0x70C5, 13, 3, 82), (0x70C4, 18, 1, 10), (0x70C5, 18, 2, 0)):
            ids = q_page(page, dial, slot)
            owner, cells = g.rmem(BOX, 248), g.rmem(CELLS, len(ids) * 52)
            table, slots = g.rmem(ROWS, 226), g.rmem(SLOTS, 98)
            host.tick()
            paint(False, 0)
            # A stale PB1 assignment must discard the previous valid position
            # and forward the caller-owned cells, not keep drawing a stale badge.
            assignment = PB + 0x47CE + (page & 1) * 24 + slot * 2
            put(assignment, 0xFFFF, 2)
            draws.clear()
            frames = state("frames")
            host.call(STRIP, BOX)
            assert draws == [CELLS + i * 52 for i in range(len(ids))]
            assert state("frames") == frames and not state("position")
            g.wmem(BOX, owner)
            g.wmem(CELLS, cells)
            mirror(page)
            paint(False, 0)
            host.draw(None)
            assert state("surface_ok")
            scroll(True)
            neighbor()
            scroll(False)
            scroll(True)
            exit_q(leave)
            detail(True, True)
            detail(True, False)
            detail(False, True)
            detail(False, False)
            # Re-open Q after SET. The request must survive both menus.
            q_page(page, dial, slot)
            paint(True, 92)
            host.draw(None)
            scroll(False)
            host.leave()
            assert not state("armed") and not state("position")
            print(f"[PASS] Q {page:04X} slot {slot}, dial {dial}, exit key {leave} and 1003 SET/Back")
    finally:
        for pc in installed:
            g.unbp(pc)
            del host.h[pc]
        for addr, snapshot in saved:
            g.wmem(addr, snapshot)
        mirror(read(PB + 8, 2))
