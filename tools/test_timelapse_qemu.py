#!/usr/bin/env python3
"""Exercise the compiled plugin with the DC-S5 V2.90 scheduler and record AE.

The test supplies capture readiness, a metered scene and virtual SD I/O. It
executes the stock release branch, exposure solver, and Tv timing conversion.
It does not emulate a Panasonic sensor, lens or shutter.
"""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile

import verify_qemu as vq

ROOT = Path(__file__).resolve().parents[1]
STACK = 0x0A002FF0
TRIGGER = 0x0A003000
TRAP = 0x0A003F00
AE_CTX = 0x0A120000
AE_SETTINGS = 0x0A121000
HOT_LOAD_DATA = 0x0A124000
POWER_OFF = 0x0644F9BE
AE_PARAMS = 0x08B23DDC
AE_BV = 0x08B44266
AE_PUBLISHED_TV = 0x08B44274
AE_PUBLISHED_AV = 0x08B4427C
AE_PUBLISHED_SV = 0x08B442D2
AE_RECORD_PHASE = 0x08B44204
AE_TIMING_FRAMES = 0x08B44288
AE_TIMING_REMAINDER = 0x08B442F8
ISO_BASE = 0x0100
APERTURE = 0x0300
PROGRAM_BASE = 0x06280000
HOOK_SITES = (0x066AB30C, 0x066ABF9A, 0x0671051A)
RUN_STATE = 0x08CC1C4D
RUN_PHASE = 0x08CC1C4E
FIXED_INTERVAL = 0x08CC5817
START_MODE = 0x08CC1C60
RELEASE_ACTIVE = 0x08AA0E42
DRIVE_MODE = 0x08CC84E1
TL_TYPE = 0x08CC5944
STILL_ISO_SETTING = 0x08CC4B6A
KEY_LEFT, KEY_RIGHT, KEY_DOWN, KEY_SET, KEY_DELETE = 0x01, 0x02, 0x08, 0x10, 0x80


def saved_settings(sd, module=b"timelaps"):
    slots = [sd[path] for path in (r"A:\S5_UD_A.BIN", r"A:\S5_UD_B.BIN") if path in sd]
    raw = max(slots, key=lambda slot: struct.unpack_from("<I", slot, 8)[0])
    modules = struct.unpack_from("<H", raw, 12)[0]
    offset = 32
    for _ in range(modules):
        name_len, _, records, section_size = struct.unpack_from("<BBHI", raw, offset)
        offset += 8
        name = raw[offset:offset + name_len]
        offset += name_len
        if name != module:
            offset += section_size
            continue
        settings = {}
        for _ in range(records):
            key_len, kind, value_len = struct.unpack_from("<BBH", raw, offset)
            offset += 4
            key = raw[offset:offset + key_len]
            offset += key_len
            assert kind == 1 and value_len == 4
            settings[key] = struct.unpack_from("<i", raw, offset)[0]
            offset += value_len
        assert len(settings) == records, (module, settings, records)
        return settings
    raise AssertionError(f"Missing settings for {module!r}")


def main():
    args = vq.add_common_qemu_args(argparse.ArgumentParser(description=__doc__)).parse_args()
    syms = json.loads(args.mod_manifest.read_text(encoding="utf-8"))["exported_symbols"]
    qemu = vq.resolve_qemu_bin(args.qemu)
    with tempfile.TemporaryDirectory(prefix="s5-timelapse-") as tmp:
        tmp = Path(tmp)
        stock = tmp / "stock"
        subprocess.run(["node", str(ROOT / "tools" / "pack_from_safe_updater.mjs"),
                        "--unpack", "--in", str(args.firmware), "--out-dir", str(stock),
                        "--indices", "3,5,7"], check=True)
        program = stock / "03_program.bin"
        raw = program.read_bytes()
        original_bls = {a: raw[a - PROGRAM_BASE : a - PROGRAM_BASE + 4] for a in HOOK_SITES}
        loads = [(program, PROGRAM_BASE), (stock / "05_postboot1.bin", 0x07267000),
                 (stock / "07_postboot3.bin", 0x07707000)]
        plugin = (args.mods_dir / "timelaps.s5p").read_bytes()
        sd = {"A:\\S5_DK.BIN": args.mod_bin.read_bytes(),
              "A:\\MODS\\LIST.TXT": b"timelaps.s5p\n",
              "A:\\MODS\\timelaps.s5p": plugin}
        with vq.QemuBox(qemu, "3G", loads, tmp / "run") as box:
            g = box.gdb
            g.wmem(TRAP, b"\x00\xbf\x00\xbf")
            stops = (TRAP, 0x064759CA, 0x06642F60, 0x0685942E, 0x066ABF9E, 0x0671060E)
            for pc in stops:
                g.bp(pc)
            vq.enable_normal_mmu(g, trap=TRAP)
            handlers, _, _ = vq.make_hle(sd)
            releases = []

            def no_hardware(cpu):
                cpu.wreg(0, 0)

            def ready(cpu):
                cpu.wreg(0, 1)

            def post_release(cpu):
                releases.append(cpu.rreg(0))
                no_hardware(cpu)

            def display_rate(cpu):
                cpu.wreg(0, 60)

            # Keep native state writes, release dispatch and record AE. The
            # fixture supplies readiness and already-packed AE inputs.
            handlers.update({
                0x0645CED6: no_hardware, 0x06778E08: no_hardware, 0x066AC17E: ready,
                0x06844DD4: no_hardware, 0x0684D5A8: no_hardware, 0x066AB84E: ready,
                0x066A3714: no_hardware, 0x0667A99E: no_hardware, 0x066C1958: no_hardware,
                0x06682718: no_hardware, 0x0667A334: no_hardware, 0x066AEEA6: no_hardware,
                0x066BEEA6: post_release, 0x06526F44: display_rate,
                0x064B444C: no_hardware, 0x064AE774: no_hardware, 0x064AED94: no_hardware,
            })
            for pc in handlers:
                g.bp(pc)

            def run(pc, stop=TRAP, **regs):
                return vq.run_thumb(g, pc, STACK, {stop}, handlers, lr=TRAP, **regs)[1]

            def put8(addr, value):
                g.wmem(addr, bytes([value]))

            def put16(addr, value):
                g.wmem(addr, struct.pack("<h", value))

            def get16(addr):
                return struct.unpack("<h", g.rmem(addr, 2))[0]

            def key(buttons=0, dial=0):
                for b0, b1 in ((buttons, dial), (0, 0)):
                    packet = bytearray(0x58)
                    struct.pack_into("<I", packet, 4, b0)
                    struct.pack_into("<I", packet, 0x14, b1)
                    g.wmem(STACK + 0x48, packet)
                    run(0x06642F5C, 0x06642F60)

            def read_ui():
                return vq.read_ui_state(g, int(syms["g_ui_state"], 16))

            def select_numeric(row):
                for _ in range(row):
                    key(KEY_DOWN)

            def edit_menu_value(buttons, finish=KEY_SET):
                key(KEY_SET)
                ui = read_ui()
                assert not ui["visible"] and not ui["dialog_open"], "SET must enter direct editing"
                for button in buttons:
                    key(button)
                    assert not read_ui()["visible"], "Direction keys must keep the editor active"
                key(finish)
                ui = read_ui()
                assert ui["visible"] and not ui["dialog_open"], "Finish must return to the settings page"

            def release():
                run(0x066ABEA8, 0x066ABF9E)
                assert g.rmem(RELEASE_ACTIVE, 1) == b"\x01"
                assert releases[-1] == 0x0F000018

            def exposure(target_q8):
                # Metering input in the stock format, including a nonzero Sv
                # base. Let native code calculate the exposure and convert Tv
                # into frames/usec and Sv into the gain consumed by its caller.
                put16(AE_BV, APERTURE - ISO_BASE - target_q8)
                g.wmem(AE_RECORD_PHASE, struct.pack("<I", 1))
                gain = run(0x064A34F4, 0x0671060E, r0=AE_CTX)
                av = get16(AE_PUBLISHED_AV)
                tv = get16(AE_PUBLISHED_TV)
                sv = get16(AE_PUBLISHED_SV) - ISO_BASE
                frames = struct.unpack("<I", g.rmem(AE_TIMING_FRAMES, 4))[0]
                usec = get16(AE_TIMING_REMAINDER)
                assert av == APERTURE, hex(av)
                return tv, sv, (frames & 0x7FFFFFFF) * (1_000_000 // 60) + usec, gain

            g.wmem(TRIGGER, struct.pack("<II", 3, 1))
            run(0x064759C6, 0x064759CA, r0=TRIGGER)
            ledger = vq.read_ledger(g, int(syms["g_plugin_ledger"], 16))
            assert ledger["loaded_count"] == 1 and ledger["failed_count"] == 0, ledger
            assert all(g.rmem(a, 4) != stock_bl for a, stock_bl in original_bls.items())
            print("[PASS] SD plugin registration and all three stock call sites")

            g.wmem(AE_CTX + 0x1EC, struct.pack("<I", AE_SETTINGS))
            put8(AE_CTX + 0x1F0, 0x10)          # A mode
            put8(AE_CTX + 0xB7C, 1)             # valid metering
            put8(AE_SETTINGS + 0x15, 0x24)       # a numeric Auto ISO ceiling (as on the DC-S5)
            put8(STILL_ISO_SETTING, 0)           # the still ISO selector is Auto
            put16(AE_CTX + 0x1D0, APERTURE)
            put16(0x08B44242, ISO_BASE)
            put8(AE_PARAMS + 0x0C, 2)            # use the native brightness sample
            put8(AE_PARAMS + 0x0D, 6)            # aperture-priority AE calculation
            put8(AE_PARAMS + 0x0E, 4)            # direct Auto ISO in native solver
            put8(AE_PARAMS + 0x26, 1)
            for offset, value in ((0x60, 0x0100), (0x62, 0x0700), (0x6A, ISO_BASE),
                                  (0x6C, ISO_BASE + 0x0900), (0x72, -1536), (0x74, 3328)):
                put16(AE_PARAMS + offset, value)
            put8(DRIVE_MODE, 5)
            put8(RUN_PHASE, 1)
            run(0x066AB304, r0=2)
            assert g.rmem(RUN_STATE, 1) == b"\x02"
            release()
            stock_result = exposure(1024)
            assert stock_result[:2] == (-1024, 0), stock_result
            print(f"[PASS] Factory-default stock exposure in an active release {stock_result}")

            # Confirm bidirectional edits with the buttons and the direct dial
            # path. The exact stored values also verify the 1/3-EV increments.
            up_twice_then_down = (KEY_RIGHT, KEY_RIGHT, KEY_LEFT)
            down_twice_with_one_up = (KEY_LEFT, KEY_RIGHT, KEY_LEFT)
            run(0x0685942A, 0x0685942E, r1=1)
            key()
            key(KEY_SET)                          # ISO priority
            select_numeric(1)                     # minimum ISO
            edit_menu_value(up_twice_then_down)   # 100 -> 125 -> 160 -> 125
            select_numeric(2)                     # maximum ISO
            for _ in range(20):
                key(dial=1)                       # 51200 -> 500
            edit_menu_value(down_twice_with_one_up)  # 500 -> 400
            select_numeric(3)                     # fastest shutter
            for _ in range(5):
                key(dial=2)
            edit_menu_value(up_twice_then_down)   # 1/5000 -> 1/4000 s
            select_numeric(4)                     # slowest shutter
            for _ in range(11):
                key(dial=1)
            edit_menu_value(down_twice_with_one_up)  # 5 -> 4 s
            select_numeric(5)                     # exposure error threshold
            key(dial=2)                           # 2/3 EV
            edit_menu_value(up_twice_then_down)   # 2/3 -> 1 -> 1+1/3 -> 1 EV
            select_numeric(6)                     # consecutive frames
            slots = (r"A:\S5_UD_A.BIN", r"A:\S5_UD_B.BIN")
            before_return = [sd.get(path) for path in slots]
            edit_menu_value(up_twice_then_down, finish=KEY_DELETE)  # two frames
            assert [sd.get(path) for path in slots] == before_return
            key(KEY_DELETE)                       # backing out of the list saves and closes
            ui = read_ui()
            assert not ui["visible"], ui
            # The UI reports all persisted items, including Core's language and debug log.
            saved = saved_settings(sd)
            core = saved_settings(sd, b"__core__")
            assert core == {b"_ui.61441": 0, b"_ui.61445": 0}, core
            assert ui["cfg_saved_records"] == len(saved) + len(core), ui
            assert saved == {b"_ui.1": 1, b"_ui.2": 1, b"_ui.3": 6, b"_ui.4": -36,
                             b"_ui.5": 6, b"_ui.6": 3, b"_ui.7": 2}, saved
            print("[PASS] Left/right edit all six values. Delete keeps edits and saves when leaving the list")

            # Start again and observe two distinct native releases. Re-entering
            # record AE within one release must use the same plan.
            run(0x066AB304, r0=2)
            # The old release must not apply after a new start, nor may an
            # ordinary metering tick between releases advance the sequence.
            assert exposure(1024) == stock_result
            put8(RELEASE_ACTIVE, 0)
            assert exposure(1024) == stock_result
            for _ in range(2):
                release()
                below_threshold = exposure(683)
                assert below_threshold[:2] == (0, 512), below_threshold
            release()
            first = exposure(1024)
            assert first[:2] == (0, 512), first
            assert exposure(1024) == first
            release()
            # The stock invalid-meter sentinel breaks the streak and holds
            # the previous pair within the user limits.
            assert exposure(APERTURE - 32767) == first
            release()
            assert exposure(1024) == first
            release()
            put8(AE_CTX + 0xB7C, 0)  # stock record AE uses the frozen brightness here
            put8(AE_CTX + 0xB7E, 1)
            second = exposure(1024)
            put8(AE_CTX + 0xB7C, 1)
            put8(AE_CTX + 0xB7E, 0)
            assert second[:2] == (-512, 512), second
            assert abs(first[2] - 1_000_000) < 100 and abs(second[2] - 4_000_000) < 200
            assert first[3] == second[3]
            release()
            assert exposure(3000) == second  # both user limits reached
            release()
            bright = exposure(-128)
            assert bright[:2] == (0, 85), bright
            assert bright[3] != first[3]
            print(f"[PASS] ISO priority, 1-EV threshold, two-frame hold, meter gap, "
                  f"both user limits, and native timing/gain {first}, {second}, {bright}")

            put8(DRIVE_MODE, 0)
            assert exposure(1024) == stock_result
            put8(DRIVE_MODE, 5)
            put8(AE_CTX + 0x1F0, 0)  # exposure mode outside aperture priority
            assert exposure(1024) == stock_result
            put8(AE_CTX + 0x1F0, 0x10)
            put8(TL_TYPE, 1)
            assert exposure(1024) == stock_result
            put8(TL_TYPE, 0)
            put8(STILL_ISO_SETTING, 5)
            assert exposure(1024) == stock_result
            put8(STILL_ISO_SETTING, 0)
            run(0x066AB304, r0=3)
            assert exposure(1024) == stock_result
            print("[PASS] Outside-release, ordinary stills, other exposure modes, stop motion, manual ISO and pause use stock AE")

            put8(RELEASE_ACTIVE, 0)
            put8(RUN_PHASE, 0)
            run(0x066AB304, r0=1)
            put8(START_MODE, 1)
            assert exposure(1024) == stock_result, "A scheduled start must wait for native release"
            put8(START_MODE, 0)

            put8(AE_PARAMS + 0x0C, 0)
            put8(DRIVE_MODE, 0)
            ordinary_ae = exposure(1024)
            put8(DRIVE_MODE, 5)
            assert exposure(1024) == ordinary_ae, "Unfrozen AE before a release must stay stock"
            put8(AE_PARAMS + 0x0C, 2)

            # The physical first shot uses frozen record AE while the native
            # state still says ready. The transition to running follows it.
            put8(AE_CTX + 0xB7C, 0)
            assert exposure(-128) == bright, "A half-press can provision the first exposure"
            assert exposure(1024) == first, "Start Now must clamp the first shot before state 2"
            assert exposure(1024) == first
            run(0x066AB304, r0=2)
            assert exposure(1024) == first
            put8(AE_CTX + 0xB7C, 1)
            put8(RUN_PHASE, 1)
            assert exposure(1024) == stock_result, "Start Now must not affect idle AE after phase 0"
            release()
            assert exposure(1024) == second
            print("[PASS] Start Now clamps the pre-transition shot and counts it once; idle AE stays stock")

            run(0x066AB304, r0=1)
            put8(RUN_PHASE, 0)
            put8(RELEASE_ACTIVE, 0)
            assert exposure(1024) == first
            put8(START_MODE, 1)
            run(0x066AB304, r0=2)
            put8(RUN_PHASE, 1)
            release()
            assert exposure(-128) == bright, "A cancelled Start Now plan must not reach a scheduled shot"
            put8(START_MODE, 0)

            # Select shutter priority with the same menu; switch can be tested
            # at the short fixed interval after two separate native releases.
            run(0x0685942A, 0x0685942E, r1=1)
            key()
            key(KEY_SET)                          # shutter priority
            key(0x100)
            put8(FIXED_INTERVAL, 1)
            put8(0x08CC1C51, 1)
            put16(0x08CC1C54, 6)
            run(0x066AB304, r0=2)
            release()
            timed_first = exposure(1024)
            assert timed_first[:2] == (86, 85), timed_first
            release()
            timed_second = exposure(1024)
            assert timed_second[:2] == (86, 512), timed_second
            assert 750_000 < timed_second[2] < 1000_000
            print(f"[PASS] Shutter priority and one-second interval ceiling {timed_first}, {timed_second}")

            plugin_name = AE_CTX + 0xF00
            g.wmem(plugin_name, b"timelaps.s5p\0")
            assert run(int(syms["s5_plugin_unload"], 16), r0=plugin_name) == 0
            assert all(g.rmem(addr, 4) == original for addr, original in original_bls.items())
            print("[PASS] Hot unload restores all three original call sites")

            g.wmem(HOT_LOAD_DATA, plugin)

            def hot_load():
                g.wmem(STACK, b"\0" * 8)  # NULL out_load_base and out_init_rc
                return run(int(syms["s5_plugin_hot_load"], 16), r0=plugin_name,
                           r1=HOT_LOAD_DATA, r2=len(plugin), r3=0)

            record_site = HOOK_SITES[-1]
            original = original_bls[record_site]
            changed = bytes([original[0] ^ 1]) + original[1:]
            g.wmem(record_site, changed)
            assert hot_load() == 6, "Expected S5_PLG_ERR_INIT for a foreign stock instruction"
            assert all(g.rmem(addr, 4) == original_bls[addr] for addr in HOOK_SITES[:-1])
            assert g.rmem(record_site, 4) == changed
            g.wmem(record_site, original)
            print("[PASS] Fingerprint failure leaves all three call sites untouched")

            assert saved_settings(sd)[b"_ui.1"] == 2
            assert hot_load() == 0
            assert all(g.rmem(addr, 4) != original for addr, original in original_bls.items())
            run(0x066AB304, r0=2)
            release()
            assert exposure(1024) == timed_first
            release()
            assert exposure(1024) == timed_second
            print("[PASS] ABI v3 hot reload restores saved configuration before enabling AE")

            # Run the real Core teardown until it has handed control back to
            # the restored stock entry. Stop before any hardware power-off.
            power_off_start = raw[POWER_OFF - PROGRAM_BASE : POWER_OFF - PROGRAM_BASE + 4]
            g.wmem(POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(POWER_OFF + 4)
            run(POWER_OFF, POWER_OFF + 4)
            assert g.rmem(POWER_OFF, 4) == power_off_start
            assert all(g.rmem(addr, 4) == original for addr, original in original_bls.items())
            print("[PASS] Core power-off removes all three hooks")


if __name__ == "__main__":
    main()
