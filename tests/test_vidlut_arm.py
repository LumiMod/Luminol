"""Exercise the --demo vidlut.s5p on Unicorn with mock S5 ABI v3 services.

Run after tools/build_vidlut.py --demo. No camera, firmware or SD card required.
"""
from itertools import product
from pathlib import Path
import struct
import zlib

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "vidlut"
BASE = 0x100000
SITE, STOCK, OTHER = 0x0651E8DA, 0x065251C0, 0x06525200
REC, PLAY, MOVIE = 0x0B3939D8, 0x08AA0CA7, 0x0B397588
MONITORS = (0x08BDC310, 0x08BDC314)
ITEMS = {"power": 1, "preset": 6, "strength": 7, "logpreset": 8, "logstrength": 9,
         "second": 12, "amount2": 13, "reverse": 14}


def main():
    if not __debug__:
        raise SystemExit("Run without -O: this test uses assertions.")
    import numpy as np
    from elftools.elf.elffile import ELFFile
    from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
    from unicorn.arm_const import (UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC, UC_ARM_REG_R0,
                                   UC_ARM_REG_PC, UC_ARM_REG_LR, UC_ARM_REG_SP)

    arm = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    arm.reg_write(UC_ARM_REG_C1_C0_2, 0xF00000)
    arm.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
    arm.mem_map(BASE, 0x50000)
    for addr in (0x06500000, 0x08A00000, 0x08B00000, 0x0B300000):
        arm.mem_map(addr, 0x100000)

    def put(addr, value, width=4):
        arm.mem_write(addr, value.to_bytes(width, "little"))

    def get(addr, width=4):
        return int.from_bytes(arm.mem_read(addr, width), "little")

    def text(addr):
        assert addr
        return bytes(arm.mem_read(addr, 256)).split(b"\0", 1)[0].decode("utf-8")

    # Relocate the actual plugin. Use local symbols only for fault injection and state checks.
    data = (ROOT / "out/vidlut/vidlut.s5p").read_bytes()
    magic, abi, entry, size, bss, count, crc, _ = struct.unpack_from("<8I", data)
    assert magic == 0x33503553 and abi == 3 and entry & 1 and entry < size
    assert size + bss <= 0x30000 and len(data) == 32 + size + 4 * count
    assert zlib.crc32(data[32:]) == crc
    arm.mem_write(BASE, data[32:32 + size])
    with (BUILD / "plg_vidlut.elf").open("rb") as f:
        elf = ELFFile(f)
        symbols = {s.name: BASE + s["st_value"] for s in elf.get_section_by_name(".symtab").iter_symbols()}
        for section in elf.iter_sections():
            if section["sh_flags"] & 2 and section["sh_type"] == "SHT_PROGBITS":
                off = 32 + section["sh_addr"]
                assert data[off:off + section["sh_size"]] == section.data(), "Rebuild ELF and plugin together"
    for (off,) in struct.iter_unpack("<I", data[32 + size:]):
        assert off % 4 == 0 and off + 4 <= size
        put(BASE + off, BASE + get(BASE + off))

    hook = BASE + 0x30000
    ui, ctx, api = hook + 256, hook + 512, hook + 1024
    settings, output, end = hook + 0x600, hook + 0x800, BASE + 0x48000
    put(ctx, 3)
    put(ctx + 16, api | 1)
    system = hook + 768
    put(system, 1)
    put(system + 4, 24)
    put(system + 20, (api + 32) | 1)
    waits = []
    put(hook, 2)
    put(hook + 4, 28)
    put(ui, 2)
    put(ui + 4, 112)
    put(MOVIE, 4, 1)

    # S5HookSvc and S5UiSvc ARM32 offsets in sdk/include/s5_service_abi.h.
    callbacks = [hook + 8, hook + 16, ui + 32, ui + 44, ui + 68, ui + 104, ui + 108]
    for idx, addr in enumerate(callbacks, 1):
        put(addr, (api + 4 * idx) | 1)
    regs = [UC_ARM_REG_R0 + i for i in range(4)]
    hooks, items, translations = {}, {}, {}
    toasts, calls = [], []
    fail = "translations"
    language = 0
    stock = b""

    def intercept(cpu, pc, _size, _extra):
        a, b, c, d = [cpu.reg_read(r) for r in regs]
        value = 0
        if pc == api:
            assert b <= 2
            value = {0x334B4F48: hook, 0x20334955: ui, 0x33535953: system}[a]
        elif pc == api + 4:
            assert a == SITE and not hooks
            if fail == "install":
                value = -1
            else:
                hooks[a] = b
                put(c, 17)
                put(d, (OTHER if fail == "conflict" else STOCK) | 1)
        elif pc == api + 8:
            assert a == 17 and hooks
            hooks.clear()
        elif pc == api + 12:
            assert b == 0x54554C56 and (text(a), language) in translations
            value = 9
        elif pc == api + 16:
            item = get(b + 4, 2)
            assert a == 9 and item not in items and (text(get(b + 8)), language) in translations
            items[item] = b
            value = len(items)
        elif pc == api + 20:
            toasts.append(text(a))
        elif pc == api + 24:
            if fail == "translations":
                value = -1
            else:
                assert 0 < b <= 1024
                for off in range(a, a + 12 * b, 12):
                    k, lang, ptr = struct.unpack("<IB3xI", cpu.mem_read(off, 12))
                    tag = (text(k), lang)
                    assert lang in (0, 1) and tag not in translations and text(ptr)
                    translations[tag] = ptr
                assert all((k, 1 - lang) in translations for k, lang in translations)
        elif pc == api + 28:
            value = translations[(text(a), language)]
        elif pc == api + 32:
            assert a == 1 and get(symbols["in_flight"]) == 1
            waits.append(a)
            put(symbols["in_flight"], 0)
        else:
            assert pc in (STOCK, OTHER) and a == settings and b == output
            assert get(symbols["in_flight"]) == 1
            calls.append(pc)
            cpu.mem_write(output, stock)
        cpu.reg_write(regs[0], value & 0xFFFFFFFF)
        cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))

    for addr in [api + 4 * i for i in range(9)] + [STOCK, OTHER]:
        arm.hook_add(UC_HOOK_CODE, intercept, begin=addr, end=addr)

    def run(fn, a=0, b=0):
        assert fn
        arm.reg_write(UC_ARM_REG_SP, end - 0x1000)
        arm.reg_write(UC_ARM_REG_LR, end | 1)
        arm.reg_write(regs[0], a)
        arm.reg_write(regs[1], b)
        arm.emu_start(fn | 1, end, count=3000000)
        assert arm.reg_read(UC_ARM_REG_PC) == end and arm.reg_read(UC_ARM_REG_SP) == end - 0x1000
        return arm.reg_read(regs[0])

    def choose(name, value):
        item = items[ITEMS[name]]
        run(get(item + 48), get(item + 40), value)

    def read(name):
        item = items[ITEMS[name]]
        return run(get(item + 44), get(item + 40))

    def frame(applied, style=0, effect=22, table=0, original=STOCK):
        nonlocal stock
        stock = struct.pack("<4I", 123, 234, 5, table) + bytes([0xA5]) * 2916
        put(settings + 8, style, 1)
        put(settings + 40, effect, 1)
        put(output - 4, 123)
        put(output + 2932, 234)
        before = len(calls)
        run(hooks[SITE], settings, output)
        assert calls[before:] == [original]
        assert get(output - 4) == 123 and get(output + 2932) == 234
        got = bytes(arm.mem_read(output, 2932))
        if not applied:
            assert got == stock
            return
        assert got[:16] == struct.pack("<4I", 123, 234, 7, 7)
        return struct.unpack_from("<729I", got, 16)

    desc = run(BASE + entry)
    start = get(desc + 16)
    assert run(start, ctx) != 0 and not hooks and not items
    fail = ""
    assert run(start, ctx) == 0 and len(items) == 9 and not hooks and not read("power")
    choose("power", 1)
    assert not hooks and get(symbols["fault"]) == 1
    put(STOCK, 0x41F0E92D)
    delta = STOCK - SITE - 4
    put(SITE, 0xF000 | (delta >> 12), 2)
    put(SITE + 2, 0xF800 | ((delta >> 1) & 2047), 2)
    for fail, expected in (("install", 2), ("conflict", 3)):
        choose("power", 1)
        assert not hooks and get(symbols["fault"]) == expected and not read("power")
    fail = ""
    put(REC, 1, 1)
    for language in (0, 1):
        choose("power", 1)
        assert not hooks and toasts[-1]
    assert len(toasts) == 2 and toasts[0] != toasts[1]
    put(REC, 0, 1)
    for addr in MONITORS:
        put(addr, 1)
        choose("power", 1)
        assert get(symbols["fault"]) == 4 and not read("power")
        put(addr, 0)
    choose("power", 1)
    assert read("power") and len(hooks) == 1
    for style in (12, 17, 23):
        frame(False, style)
    frame(False, effect=0)
    frame(False, table=3)
    for addr, blocked, normal in ((PLAY, 2, 0), (MOVIE, 0, 4)):
        put(addr, blocked, 1)
        frame(False)
        put(addr, normal, 1)
    for addr in MONITORS:
        put(addr, 1)
        frame(False)
        frame(False, 10)
        put(addr, 0)
    put(symbols["next"], OTHER | 1)
    frame(False, original=OTHER)
    put(symbols["next"], STOCK | 1)
    frame(True)
    put(REC, 1, 1)
    choose("power", 0)
    frame(True, table=2)
    put(REC, 0, 1)
    choose("power", 0)
    frame(False)
    choose("power", 1)
    frame(True)
    print("[PASS] ABI, translations, hook chain, monitor, mode, REC, playback and 729-node bounds")

    # Independent hardware order and floating-point reference for all 729 ISP words.
    def order(point):
        edge = tuple(i == 8 for i in point)
        return tuple(i % 2 for i in point), sum(edge), tuple(not e for e in edge), point

    def pack(yuv):
        y, cb, cr = np.clip(np.floor(yuv / [4 * 131 / 128, 4, 4] + .5), 0, 63).astype(int).T
        return (y << 12) | (cb << 6) | cr

    grid = np.array(sorted(product(range(9), repeat=3), key=order)) * 32
    bank = np.load(BUILD / "bank.npy").astype(np.int64)
    log = np.load(BUILD / "vlog.npy").astype(np.int64)
    assert bank.shape == (20, 729, 3) and log.shape == (25, 729, 3)
    assert np.array_equal(log[:21], np.load(BUILD / "base.npy"))

    unique = set()
    for choice, table in enumerate(bank):
        choose("preset", choice)
        for strength in range(4):
            choose("strength", strength)
            assert read("preset") == choice and read("strength") == strength
            expected = (grid * (3 - strength) + table * (strength + 1)) / 4
            got = frame(True)
            assert np.array_equal(got, pack(expected)), (choice, strength)
            unique.add(got)
    assert len(unique) == 80, "Use --demo for regression tests"
    put(REC, 1, 1)
    choose("preset", 0)
    choose("strength", 0)
    assert frame(True) == got
    put(REC, 0, 1)
    choose("preset", 20)
    choose("strength", 5)
    assert frame(True) == got

    def hold_inactive_buffer(idx, readers):
        # One reader count followed by 729 words per Buffer; two slots per bank.
        slot = 1 - get(symbols["current"] + idx * 4)
        assert slot in (0, 1)
        put(symbols["buffers"] + (2 * idx + slot) * 2920, readers)

    hold_inactive_buffer(0, 1)
    choose("preset", 0)
    assert read("preset") == 19 and frame(True) == got
    hold_inactive_buffer(0, 0)
    print("[PASS] 80 distinct standard tables, REC lock and busy rollback")

    for j in range(24):
        choose("logpreset", j)
        for k in range(5):
            choose("logstrength", k)
            expected = (log[0] * (4 - k) + log[j + 1] * k) / 4
            assert np.array_equal(frame(True, 10), pack(expected)), (j, k)
            assert frame(True, 11) == frame(True, 10)
    assert frame(True) == got
    print("[PASS] 120 V-Log combinations, both style codes, independent standard bank")

    def exact(is_log, one, k, two, m, reverse=False):
        if reverse and not is_log:
            one, k, two, m = two, m, one, k
        src = log[0] if is_log else grid
        base = log[one + 1] if is_log else bank[one]
        values = (4 - k) * src + k * base
        if not is_log and not k:
            values = grid * (4 - m) + bank[two] * m
        elif m:
            vol = np.empty((9, 9, 9, 3), np.int64)
            vol[tuple((grid // 32).T)] = bank[two]
            position = values / 128.
            left = np.minimum(np.floor(position).astype(int), 7)
            delta = position - left
            rgb = np.zeros((729, 3))
            for corner in product((0, 1), repeat=3):
                weight = np.prod(np.where(corner, delta, 1 - delta), axis=1)
                rgb += vol[tuple((left + corner).T)] * weight[:, None]
            values = ((4 - m) * values + m * np.floor(rgb * 4 + .5).astype(int) + 2) // 4
        return pack(values / 4)

    choose("preset", 1)
    choose("logpreset", 23)
    choose("second", 3)
    checks = 0
    for k in range(5):
        choose("strength", k - 1 if k else 4)
        choose("logstrength", k)
        for m in range(5):
            choose("amount2", m)
            for rev in (0, 1):
                choose("reverse", rev)
                if k or m:
                    assert np.array_equal(frame(True), exact(False, 1, k, 3, m, rev)), (k, m, rev)
                else:
                    frame(False)
                assert np.array_equal(frame(True, 10), exact(True, 23, k, 3, m)), (k, m, rev)
                checks += 2
    for j in range(20):
        choose("second", j)
        assert np.array_equal(frame(True), exact(False, 1, 4, j, 4, True))
        assert np.array_equal(frame(True, 11), exact(True, 23, 4, j, 4))
        checks += 2

    choose("reverse", 0)
    choose("amount2", 2)
    before, before_log = frame(True), frame(True, 10)

    def unchanged():
        assert read("amount2") == 2 and read("second") == 19 and read("reverse") == 0
        assert frame(True) == before and frame(True, 10) == before_log

    put(REC, 2, 1)
    choose("amount2", 3)
    choose("second", 2)
    choose("reverse", 1)
    unchanged()
    put(REC, 0, 1)
    hold_inactive_buffer(1, 1)
    choose("second", 4)
    unchanged()
    hold_inactive_buffer(1, 0)
    choose("second", 20)
    choose("amount2", 5)
    choose("reverse", 2)
    unchanged()
    assert get(symbols["in_flight"]) == 0
    put(symbols["in_flight"], 1)
    run(get(desc + 24), ctx, 1)  # POWER_OFF must not call yield_ms
    assert not waits and not read("power")
    run(get(desc + 24), ctx, 0)  # UNLOAD drains a final synchronous call
    assert waits == [1] and not read("power")
    print(f"[PASS] {checks} dual-bank frames, bypass, layer order, REC 2, atomic rollback and deinit")


if __name__ == "__main__":
    main()
