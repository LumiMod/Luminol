#!/usr/bin/env python3
"""L2: exercise longlv S5P3 hooks, UI, scheduler, and persisted settings.

Original Tv conversion, layout setter, and pixel descriptor converters execute
in QEMU. Sensor commits, AF exposure solver and hardware scaling have HLE
substitutes to verify their call contracts; real-camera pixels and AF are not emulated.
"""

from __future__ import annotations

import argparse
import json
import struct
import subprocess
import tempfile
from pathlib import Path

import verify_qemu as vq


ROOT = Path(__file__).resolve().parent.parent
SP = 0x0A002FF0
TRAP = 0x0A003F00
AE = 0x0A120000
NAME = 0x0A121000
COMMIT_CALL = 0x066F6414
COMMIT_TARGET = 0x066F7BE6
TV_TO_LINES = 0x066F4E7E
TIMING = 0x08B44218
STAGED_LINES = 0x08B442FC
AE_PERIODS = 0x08C9A7C6
DIAL_TV = 0x08CC1936
ISO = 0x08CC4B6A
SCREEN = 0x08A9288C
LV_DISPLAY_MODE = 0x08AA0CA7
UI_RECORD_MODE = 0x08AA1110
CAPTURE = 0x08AAC2E4
ARBITRATOR = 0x08AABA34
ARB_PENDING = 0x08AABA38
ARB_CURRENT = 0x08AABA3C
SHUTTER = 0x08AA819C
DRIVE = 0x08CC1830
VIDEO = 0x0B397588
TICK_MS = 0x08AB6394
KEY_CALL = 0x06642F5C
KEY_Q = 0x00002000
KEY_MENU = 0x00000010
KEY_AF_ON = 0x00000400
KEY_HALF_SHUTTER = 0x00000100
KEY_FULL_SHUTTER = 0x00000200
HEARTBEAT_CALL = 0x06475E62
MENU_CALL = 0x0685942A
EGL_SWAP = 0x064C3CDA
AF_CALL, AF_TARGET = 0x065A05FC, 0x0659FED2
SENSOR_FPS = 0x08AB1708
POWER_OFF = 0x0644F9BE
Q_HOOKS = (0x068B5960, 0x068B6C60, 0x0679F712, 0x06819F12, 0x0681981E)
Q_RESIZE = 0x06608268
HOOK_SITES = (COMMIT_CALL, AF_CALL, *Q_HOOKS, Q_RESIZE)
LV_GEOMETRY = 0x09003CF8
Q_ALT_ENABLED = 0x08AB09EF
Q_SLOT1_ENABLED = 0x08AB09EB


def check_plugin(g: vq.GDB, h: dict, symbols: dict, virtual_sd: dict[str, bytes], boot: int) -> None:
    received = []

    def commit(device: vq.GDB) -> None:
        assert device.rreg(0) == AE and device.rreg(1) == AE + 0x400
        received.append((device.rreg(2), device.rreg(3)))

    h[COMMIT_TARGET] = commit
    g.bp(COMMIT_TARGET)

    def send_key_packet(pressed: int = 0, released: int = 0) -> int:
        pkt = bytearray(0x58)
        struct.pack_into("<I", pkt, 4, pressed)
        struct.pack_into("<I", pkt, 12, released)
        g.wmem(SP + 0x48, bytes(pkt))
        return vq.run_thumb(g, KEY_CALL, SP, {KEY_CALL + 4}, h)[1]

    def set_tick(ms: int) -> None:
        g.wmem(TICK_MS, struct.pack("<I", ms))

    def select(row: int, steps: int = 1) -> None:
        vq.run_thumb(g, MENU_CALL, SP, {MENU_CALL + 4}, h, r0=0, r1=1)
        for key in [0] + [0x08, 0] * row + [KEY_MENU, 0] * steps + [KEY_Q, 0]:
            send_key_packet(pressed=key)

    # Representative monitor descriptor. The original firmware helper computes
    # the timing for both the fixture's stock input and the plugin's 1 s request.
    timing = bytearray(40)
    for offset, value in ((0, 1000), (4, 1000), (12, 10), (14, 20), (18, 1000)):
        struct.pack_into("<H", timing, offset, value)
    struct.pack_into("<I", timing, 32, 60_000_000)
    g.wmem(TIMING, bytes(timing))

    def lines_for(tv: int) -> int:
        return vq.run_thumb(g, TV_TO_LINES, SP, {TRAP}, h,
                            r0=tv & 0xFFFFFFFF, r1=TIMING, lr=TRAP)[1]

    one_second, two_seconds, eight_seconds = (lines_for(tv) for tv in (0, -256, -768))
    assert 0 < one_second < two_seconds < eight_seconds

    def dispatch(tv: int, sv: int, lines: int, expected: tuple[int, int]) -> None:
        g.wmem(DIAL_TV, struct.pack("<h", tv))
        user_iso = g.rmem(ISO, 1)
        before = len(received)
        vq.run_thumb(g, COMMIT_CALL, SP, {COMMIT_CALL + 4}, h,
                     r0=AE, r1=AE + 0x400, r2=sv & 0xFFFFFFFF, r3=lines)
        assert received[before:] == [expected], (tv, sv, lines, received[before:], expected)
        assert g.rmem(DIAL_TV, 2) == struct.pack("<h", tv)
        assert g.rmem(ISO, 1) == user_iso

    monitor_mode = AE + 0x800
    focus_mode = AE + 0x840
    g.wmem(AE + 0x1F0, bytes([0x12]))
    g.wmem(ISO, bytes([8]))
    g.wmem(SCREEN, struct.pack("<H", 0x1001))
    g.wmem(CAPTURE, struct.pack("<I", 3))
    g.wmem(ARB_CURRENT, struct.pack("<I", monitor_mode))
    eighth = lines_for(768)
    set_tick(1000)

    if boot == 0:
        dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
        select(0)
        for rate in range(4):
            if rate:
                select(1)
            tv = rate * 256
            dispatch(-1536, -256, eight_seconds, (1280 + tv, lines_for(tv)))
        dispatch(-256, 0, two_seconds, (1024, eighth))
        dispatch(0, 0, one_second, (0, one_second))
        dispatch(-1536, 0, one_second, (0, one_second))
        dispatch(-1536, 1500, eight_seconds, (2304, eighth))
        print("[PASS] Four selectable rates, Sv ceiling, mismatched exposure pass-through")

    dispatch(-1536, -256, eight_seconds, (2048, eighth))
    g.wmem(STAGED_LINES, struct.pack("<I", eighth))
    dispatch(-1536, -256, eight_seconds, (2048, eighth))
    af_input = AE + 0x900
    af_output, af_mode_ptr = af_input + 32, af_input + 64
    af_flags = (af_input + 72, af_input + 73)
    af_seen = []

    def native_af(device):
        assert (device.rreg(0), device.rreg(1), device.rreg(2), device.rreg(3)) == (
            0, af_input, af_output, af_mode_ptr)
        assert struct.unpack("<II", device.rmem(device.rreg(13), 8)) == af_flags
        af_seen.append(struct.unpack("<3h", device.rmem(af_input, 6)))
        # Stand-in for peripheral-dependent AF computation. The plugin must not
        # overwrite outputs; it only alters the selected local meter value.
        device.wmem(af_output + 8, struct.pack("<hh", 1024, 640))
        device.wmem(af_mode_ptr, struct.pack("<I", 1))
        device.wmem(af_flags[0], bytes([2, 3]))

    h[AF_TARGET] = native_af
    g.bp(AF_TARGET)
    original = (1666, 1712, 1740)

    def af_calc(expected, kind=0):
        g.wmem(0x08B26258, struct.pack("<I", kind))
        g.wmem(af_input, struct.pack("<3h", *original))
        g.wmem(SP, struct.pack("<II", *af_flags))
        vq.run_thumb(g, AF_CALL, SP, {AF_CALL + 4}, h, r0=0, r1=af_input, r2=af_output, r3=af_mode_ptr)
        assert af_seen[-1] == expected, af_seen[-1]
        assert struct.unpack("<3h", g.rmem(af_input, 6)) == original
        assert g.rmem(af_output+8, 4) == struct.pack("<hh", 1024, 640)
        assert g.rmem(af_mode_ptr, 4) == struct.pack("<I", 1)
        assert g.rmem(af_flags[0], 2) == bytes([2, 3])

    set_tick(1010)
    assert send_key_packet(pressed=KEY_HALF_SHUTTER) == 0
    send_key_packet()
    if boot == 0:
        af_calc((898, 1712, 1740))
        af_calc((1666, 944, 1740), 3)
        af_calc((1666, 1712, 972), 6)
        af_calc(original, 2)
        g.wmem(STAGED_LINES, struct.pack("<I", eighth + 1))
        af_calc(original)
        g.wmem(STAGED_LINES, struct.pack("<I", eighth))
        print("[PASS] Default AF compensation, alternative native fields, exact staged-timing guard")
    else:
        af_calc(original)
    assert send_key_packet(pressed=KEY_FULL_SHUTTER) == 0
    af_calc(original)
    dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
    assert send_key_packet(released=KEY_FULL_SHUTTER | KEY_HALF_SHUTTER) == 0
    send_key_packet()

    if boot == 0:
        set_tick(1100)
        dispatch(-1536, -256, eight_seconds, (2048, eighth))
        assert send_key_packet(pressed=KEY_HALF_SHUTTER) == 0
        send_key_packet()
        assert send_key_packet(released=KEY_HALF_SHUTTER) == 0
        g.wmem(SHUTTER, struct.pack("<H", 0x0100))
        g.wmem(ARBITRATOR, struct.pack("<I", 5))
        g.wmem(ARB_PENDING, struct.pack("<I", monitor_mode))
        g.wmem(ARB_CURRENT, struct.pack("<I", focus_mode))
        set_tick(1120)
        assert send_key_packet(pressed=KEY_HALF_SHUTTER) == 0
        send_key_packet()
        assert send_key_packet(released=KEY_HALF_SHUTTER) == 0
        dispatch(-1536, -256, eight_seconds, (2048, eighth))
        g.wmem(ARBITRATOR, struct.pack("<I", 8))
        dispatch(-1536, -256, eight_seconds, (2048, eighth))
        g.wmem(ARB_CURRENT, struct.pack("<I", monitor_mode))
        g.wmem(ARB_PENDING, bytes(4))
        g.wmem(ARBITRATOR, bytes(4))
        g.wmem(SHUTTER, struct.pack("<H", 1))
        dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
        g.wmem(SHUTTER, bytes(2))
        g.wmem(DRIVE, bytes([1]))
        dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
        g.wmem(DRIVE, bytes(1))
        g.wmem(CAPTURE, struct.pack("<I", 9))
        dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
        g.wmem(CAPTURE, struct.pack("<I", 3))
        g.wmem(VIDEO, bytes([4]))
        dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
        g.wmem(VIDEO, bytes(1))
        print("[PASS] Rapid S1 returns in phases 5/8, full release and unrelated modes pass through")
        # Returning from the native settings menu uses the saved monitor, but
        # playback or an unrelated pending mode cannot receive a shortened exposure.
        set_tick(1200)
        dispatch(-1536, 0, eight_seconds, (2304, eighth))
        g.wmem(UI_RECORD_MODE, bytes([1]))
        assert send_key_packet(pressed=KEY_MENU) == 0
        send_key_packet()
        for menu_screen in (0x0001, 0x5020):
            g.wmem(SCREEN, struct.pack("<H", menu_screen))
            dispatch(-1536, 0, eight_seconds, (2304, eighth))
        g.wmem(LV_DISPLAY_MODE, bytes([2]))
        dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
        g.wmem(LV_DISPLAY_MODE, bytes(1))
        g.wmem(SCREEN, struct.pack("<H", 0x1001))
        g.wmem(ARBITRATOR, struct.pack("<I", 5))
        g.wmem(ARB_PENDING, struct.pack("<I", monitor_mode))
        dispatch(-1536, 0, eight_seconds, (2304, eighth))
        g.wmem(ARBITRATOR, bytes(4))
        g.wmem(ARB_PENDING, bytes(4))
        dispatch(-1536, 0, eight_seconds, (2304, eighth))
        # AF-ON uses the original short AF exposure and recovers the preview
        # when the exact saved monitor enters state 5/8.
        set_tick(1300)
        assert send_key_packet(pressed=KEY_AF_ON) == 0
        send_key_packet()
        g.wmem(ARBITRATOR, struct.pack("<I", 5))
        g.wmem(ARB_PENDING, struct.pack("<I", focus_mode))
        dispatch(-1536, 1365, one_second // 160, (1365, one_second // 160))
        dispatch(-1536, 0, eight_seconds, (0, eight_seconds))
        g.wmem(ARB_PENDING, struct.pack("<I", monitor_mode))
        dispatch(-1536, 0, eight_seconds, (2304, eighth))
        assert send_key_packet(released=KEY_AF_ON) == 0
        g.wmem(ARBITRATOR, struct.pack("<I", 8))
        dispatch(-1536, 0, eight_seconds, (2304, eighth))
        g.wmem(ARBITRATOR, bytes(4))
        g.wmem(ARB_PENDING, bytes(4))
        print("[PASS] Native settings menu and AF-ON preserve the correct monitor return")
        select(2)  # Save compensation off for the second boot.
        g.wmem(ISO, bytes(1))
        dispatch(-1536, 512, eight_seconds, (2048, eighth))
        select(4)  # Auto ISO floor.
    else:
        print("[PASS] Cold boot restores enabled preview, 1/8 s and disabled AF compensation")
        g.wmem(ISO, bytes(1))
    dispatch(-1536, 512, eight_seconds, (2304, eighth))
    assert not any(name.upper().endswith(".CSV") for name in virtual_sd)
    print("[PASS] Auto ISO gain floor and settings persistence")

    q_seen = []
    q_return = 0

    def q_native(device: vq.GDB) -> None:
        registers = tuple(device.rreg(i) for i in range(4))
        stack = struct.unpack("<III", device.rmem(device.rreg(13), 12))
        q_seen.append(registers + stack)
        device.wreg(0, q_return)

    for target in (0x0667B798, 0x06591B0C, 0x0679F648):
        assert target not in h
        h[target] = q_native
        g.bp(target)

    def q_call(site: int, ms: int, args: tuple[int, ...] = (),
               result: int = 0, returns_value: bool = True) -> None:
        nonlocal q_return
        set_tick(ms)
        q_return = result
        before = len(q_seen)
        r0, r1, r2, r3, *stack = (args + (0,) * 7)[:7]
        g.wmem(SP, struct.pack("<III", *stack))
        value = vq.run_thumb(g, site, SP, {site + 4}, h, r0=r0, r1=r1, r2=r2, r3=r3)[1]
        assert len(q_seen) == before + 1
        assert q_seen[-1][:len(args)] == args
        if returns_value:
            assert value == result

    target_wh = 432 | (288 << 16)
    full_wh = 960 | (640 << 16)
    descriptor = AE + 0x400
    geometry_object, geometry_vtable, get_geometry = AE + 0x500, AE + 0x520, AE + 0x540
    rect = AE + 0x580
    source_wh = 720 | (480 << 16)
    g.wmem(LV_GEOMETRY + 8, struct.pack("<I", geometry_object))
    g.wmem(geometry_object, struct.pack("<I", geometry_vtable))
    g.wmem(geometry_vtable + 12, struct.pack("<I", get_geometry | 1))

    def toggle_q_replay():
        select(3)

    fit_xy = 8 | (8 << 16)
    retained, released, scaled, submitted = [], [], [], []
    transactions = []
    input_handle, output_handle = 0x1234, 0x5678
    engine, engine_vtable, engine_drop = AE + 0x600, AE + 0x620, AE + 0x640
    display_begin, display_set, display_commit = AE + 0x660, AE + 0x670, AE + 0x680
    g.wmem(engine, struct.pack("<I", engine_vtable))
    g.wmem(engine_vtable + 4, struct.pack("<I", engine_drop | 1))
    g.wmem(geometry_vtable + 0x2C, struct.pack("<III", display_begin | 1, display_commit | 1,
                                                 display_set | 1))
    g.wmem(Q_ALT_ENABLED, b"\x00")
    g.wmem(Q_SLOT1_ENABLED, b"\x00")
    g.wmem(AE_PERIODS, struct.pack("<H", 7))
    g.wmem(LV_GEOMETRY + 0x10, struct.pack("<III", 0, full_wh, 0))
    g.wmem(LV_GEOMETRY + 0x60, struct.pack("<III", 1, 0, 0x0660844D))
    g.wmem(LV_GEOMETRY + 0x84, struct.pack("<I", 8))
    tiled_planes = (0x12000000, 0x120C0000)
    linear_planes = (0x12800000, 0x128C0000)
    native_image = (1, 1, tiled_planes[0], 1, tiled_planes[1], 1024, 1024, 0, full_wh, 1)
    g.wmem(descriptor, struct.pack("<10I", *native_image))
    g.wmem(rect, bytes(8))
    old_input = AE + 0x700
    assert vq.run_thumb(g, 0x0654D132, SP, {TRAP}, h,
                        r0=descriptor, r1=rect, r2=old_input, lr=TRAP)[1] == 0
    assert struct.unpack("<H", g.rmem(old_input, 2)) == (0x0830,)
    actual_source_wh = full_wh
    wanted_wh = target_wh
    scaler_result = 0
    scaler_output_format = 0x0830
    change_revision_during_scale = False

    def remember_ref(device: vq.GDB) -> None:
        retained.append(device.rreg(0))
        device.wreg(0, 2)

    def resize_frame(device: vq.GDB) -> None:
        direction, request, output, flag = (device.rreg(i) for i in range(4))
        job = device.rmem(request, 0x98)
        assert struct.unpack_from("<H", job, 0) == (0x88B0,)
        assert struct.unpack_from("<II", job, 4) == tiled_planes
        assert struct.unpack_from("<II", job, 0x14) == (1024, 1024)
        source_width, source_height = struct.unpack_from("<II", job, 0x2C)
        assert (source_width, source_height) == (actual_source_wh & 0xFFFF, actual_source_wh >> 16)
        assert struct.unpack_from("<H", job, 0x48) == (0x0830,)
        width, height = struct.unpack_from("<II", job, 0x74)
        assert flag == 1 and direction == (0 if width > source_width or height > source_height else 2)
        wh = width | (height << 16)
        assert wh == wanted_wh
        assert struct.unpack_from("<I", job, 0x90) == (engine,)
        assert job[0x94:] == bytes((1, 0, 0, 0))
        scaled.append(wh)
        if scaler_result == 0:
            device.wmem(output, struct.pack("<H", scaler_output_format))
            device.wmem(output + 4, struct.pack("<II", *linear_planes))
            device.wmem(output + 0x14, struct.pack("<II", width, width))
            device.wmem(output + 0x2C, struct.pack("<II", width, height))
            device.wmem(output + 0x48, struct.pack("<I", output_handle))
        if change_revision_during_scale:
            address = LV_GEOMETRY + 0x84
            current = struct.unpack("<I", device.rmem(address, 4))[0]
            device.wmem(address, struct.pack("<I", current + 1))
        device.wreg(0, scaler_result)

    def set_layer(device: vq.GDB) -> None:
        assert device.rreg(0) == geometry_object and device.rreg(1) == 0
        data = struct.unpack("<15I", device.rmem(device.rreg(2), 60))
        assert data[8] == data[12] == wanted_wh and data[13] == output_handle
        assert data[0] == 1 and data[7] == data[9] == 0  # linear image, optional fields cleared
        assert (data[2], data[4]) == linear_planes
        transactions.append("set")
        submitted.append(data[12])

    def display_call(label: str, device: vq.GDB) -> None:
        assert device.rreg(0) == geometry_object
        transactions.append(label)
        device.wreg(0, 0)

    def firmware_copy(device: vq.GDB) -> None:
        device.wmem(device.rreg(0), device.rmem(device.rreg(1), device.rreg(2)))

    def fit_geometry(device: vq.GDB) -> None:
        device.wmem(device.rreg(1) + 8, struct.pack("<III", source_wh, wanted_wh, 4))

    def get_engine(device: vq.GDB) -> None:
        assert device.rreg(0) == 6
        device.wreg(0, engine)

    replay_helpers = {
        0x06682458: remember_ref,
        0x06682476: lambda device: released.append(device.rreg(0)),
        0x06788DF6: get_engine,
        0x0681F810: resize_frame,
        engine_drop: lambda device: transactions.append("engine drop"),
        display_begin: lambda device: display_call("begin", device),
        display_commit: lambda device: display_call("commit", device),
        display_set: set_layer,
        get_geometry: fit_geometry,
        0x066C22B4: firmware_copy,
        0x0679FFE6: lambda device: None,
        0x0679FF9A: lambda device: None,
    }
    del h[0x0679F648]
    g.unbp(0x0679F648)
    for addr, fn in replay_helpers.items():
        assert addr not in h
        h[addr] = fn
        g.bp(addr)

    def lcd_frame(ms: int, frame_wh: int = full_wh) -> None:
        nonlocal actual_source_wh
        actual_source_wh = frame_wh
        g.wmem(descriptor + 0x20, struct.pack("<I", frame_wh))
        q_call(0x06819F12, ms, (AE, LV_GEOMETRY, descriptor, input_handle, 0, source_wh, 0),
               returns_value=False)

    def q_resize(ms: int, enter: bool, size: int) -> None:
        nonlocal wanted_wh
        wanted_wh = size
        set_tick(ms)
        assert send_key_packet(pressed=KEY_Q) == 0
        send_key_packet()
        q_call(0x068B5960 if enter else 0x068B6C60, ms + 1, (4 if enter else 0,),
               returns_value=False)
        g.wmem(rect, struct.pack("<II", fit_xy if enter else 0, size))
        set_tick(ms + 2)
        assert vq.run_thumb(g, 0x0679F712, SP, {0x0679F716}, h, r0=LV_GEOMETRY, r1=rect)[1] == 0

    g.wmem(ISO, b"\x00")
    if boot == 0:
        lcd_frame(12000)
        q_resize(12020, True, target_wh)
        assert retained == scaled == submitted == []
        toggle_q_replay()
    else:
        lcd_frame(12000)
        assert retained == [input_handle], retained
        toggle_q_replay()
        retained.clear()
        released.clear()
        toggle_q_replay()
        print("[PASS] Cold boot restores Q acceleration")
    g.wmem(SENSOR_FPS, struct.pack("<I", 0x0A))
    lcd_frame(12030)
    assert not retained
    g.wmem(SENSOR_FPS, struct.pack("<I", 0x08))
    g.wmem(AE_PERIODS, struct.pack("<H", 479))
    lcd_frame(12040)
    q_resize(12060, False, full_wh)
    assert retained == scaled == submitted == []
    g.wmem(AE_PERIODS, struct.pack("<H", 7))
    q_resize(12100, False, full_wh)
    assert scaled == submitted == []  # no retained image yet
    lcd_frame(12200)
    assert retained == [input_handle], retained
    q_resize(12400, True, target_wh)
    lcd_frame(12500, target_wh)
    q_resize(12600, False, full_wh)
    assert scaled == submitted == [target_wh, full_wh], (scaled, submitted)
    assert transactions == ["engine drop", "begin", "set", "commit"] * 2, transactions
    assert released == [output_handle, output_handle], released
    assert retained == [input_handle], retained
    # Late layout requests and disabled capture states take the stock path.
    lcd_frame(12700)
    q_resize(14300, True, target_wh)
    assert scaled == [target_wh, full_wh], scaled
    q_resize(14400, False, full_wh)
    lcd_frame(14500)
    scaler_result = 5
    q_resize(14600, True, target_wh)
    assert scaled == [target_wh, full_wh, target_wh] and submitted == [target_wh, full_wh]
    lcd_frame(14700)
    scaler_result = 0
    change_revision_during_scale = True
    q_resize(14800, False, full_wh)
    assert scaled == [target_wh, full_wh, target_wh, full_wh] and submitted == [target_wh, full_wh]
    lcd_frame(14900)
    change_revision_during_scale = False
    scaler_output_format = 0x88B0
    q_resize(15000, True, target_wh)
    assert scaled[-1] == target_wh and submitted == [target_wh, full_wh]
    assert released == [output_handle] * 4

    g.wmem(descriptor, struct.pack("<I", 7))
    lcd_frame(15100)
    q_resize(15200, False, full_wh)
    assert len(scaled) == 5 and submitted == [target_wh, full_wh]
    toggle_q_replay()
    assert released == [output_handle] * 4 + [input_handle], released
    toggle_q_replay()
    g.wmem(descriptor, struct.pack("<10I", *native_image))
    lcd_frame(15300)
    assert retained == [input_handle, input_handle], retained

    before_release = len(released)
    select(1)  # Wrap 1/8 s to 1 s; Q remains enabled.
    assert released[before_release:] == [input_handle], released
    select(1, 3)  # Restore 1/8 s and reacquire a frame.
    dispatch(-1536, 512, eight_seconds, (2304, eighth))
    before_retain = len(retained)
    lcd_frame(15400)
    assert retained[before_retain:] == [input_handle], retained
    print("[PASS] Changing preview interval releases old Q cache and preserves Q preference")

    # The v3 Core scheduler owns the heartbeat. A frame left in the cache must
    # expire without calling the plugin directly.
    before_release = len(released)
    set_tick(17000)
    vq.run_thumb(g, HEARTBEAT_CALL, SP, {HEARTBEAT_CALL + 4}, h)
    assert released[before_release:] == [input_handle], released
    print("[PASS] Core scheduler releases expired cached native frames")

    lcd_frame(17100)
    before_release = len(released)
    if boot == 0:
        g.wmem(NAME, b"longlv.s5p\x00")
        unload = int(symbols["s5_plugin_unload"], 16)
        assert vq.run_thumb(g, unload, SP, {TRAP}, h, r0=NAME, lr=TRAP)[1] == 0
    else:
        # The regular Core dram_sleep entry must release the outstanding native
        # reference and restore every firmware instruction.
        vq.run_thumb(g, POWER_OFF, SP, {TRAP}, h, lr=TRAP)
    assert released[before_release:] == [input_handle], released
    print("[PASS] Q 1/8 s tiled-to-linear resize, stale/invalid frame guards, and native buffer teardown")


def main() -> None:
    parser = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__))
    args = parser.parse_args()
    qemu = vq.resolve_qemu_bin(args.qemu)
    symbols = json.loads(args.mod_manifest.read_text(encoding="utf-8"))["exported_symbols"]
    virtual_sd = {
        "A:\\S5_DK.BIN": args.mod_bin.read_bytes(),
        "A:\\MODS\\LIST.TXT": b"longlv.s5p\n",
        "A:\\MODS\\longlv.s5p": (args.mods_dir / "longlv.s5p").read_bytes(),
    }
    with tempfile.TemporaryDirectory(prefix="s5-longlv-qemu-") as tmp:
        tmp = Path(tmp)
        unpacked = tmp / "unpacked"
        subprocess.run([
            "node", str(ROOT / "tools/pack_from_safe_updater.mjs"), "--unpack",
            "--in", str(args.firmware), "--out-dir", str(unpacked), "--indices", "3,5,7",
        ], check=True)
        loads = [
            (unpacked / "03_program.bin", 0x06280000),
            (unpacked / "05_postboot1.bin", 0x07267000),
            (unpacked / "07_postboot3.bin", 0x07707000),
        ]
        for boot in range(2):
            with vq.QemuBox(qemu, "3G", loads, tmp / f"run{boot}") as box:
                g = box.gdb
                g.wmem(TRAP, b"\x00\xbf\x00\xbf")
                g.bp(TRAP)
                vq.enable_normal_mmu(g, trap=TRAP)
                g.wmem(EGL_SWAP + 4, bytes.fromhex("0120bde8f081"))
                h, _, _ = vq.make_hle(virtual_sd)
                for address in list(h) + [0x064759CA, KEY_CALL + 4, MENU_CALL + 4, COMMIT_CALL + 4,
                                          AF_CALL + 4, HEARTBEAT_CALL + 4, *(site + 4 for site in Q_HOOKS)]:
                    g.bp(address)
                stock = {site: g.rmem(site, 4)
                         for site in HOOK_SITES}
                g.wmem(0x0A003000, struct.pack("<II", 3, 1))
                vq.run_thumb(g, 0x064759C6, SP, {0x064759CA}, h, r0=0x0A003000)
                ledger = vq.read_ledger(g, int(symbols["g_plugin_ledger"], 16))
                assert ledger["loaded_count"] == 1 and ledger["failed_count"] == 0, ledger
                assert all(g.rmem(site, 4) != original for site, original in stock.items())
                check_plugin(g, h, symbols, virtual_sd, boot)
                assert all(g.rmem(site, 4) == original for site, original in stock.items())
                assert any(name.startswith("A:\\S5_UD_") and b"longlv" in data
                           for name, data in virtual_sd.items()), list(virtual_sd)
                if boot == 0:
                    remaining = vq.read_ledger(g, int(symbols["g_plugin_ledger"], 16))
                    assert remaining["loaded_count"] == 0, remaining
                print("[PASS] ABI v3 loader and stock call restoration")


if __name__ == "__main__":
    main()
