#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU E2E test for lvcnd.s5p (Live View Composite: lighten -> running mean / Live ND).

Runs the real S5_DK.BIN + lvcnd.s5p against stock MC801 V2.90 03/05/07. Frames are fed through the
REAL stock per-core worker loop 0x06794B16 (3 calls = the three RTOS cores), whose leaf call
0x06794B3E -> 0x067949AA is the hooked composite step. The per-frame dispatch 0x06794B96 (mailbox
post to the cores) and the shot-mode selector 0x0681901A are HLE stubs reached through the hooked
call sites 0x06794982 / 0x067C3D5A.

  1. Boot: fingerprints pass, the 4 call sites are hooked, mode defaults to stock lighten; SET cycles both modes in the upstream UI.
  2. Stock mode: dst = per-pixel max(new, acc) from the real stock leaf (9 x 14-bit px per 16 B).
  3. Mean mode: 6 ping-pong frames match a bit-exact model of acc + (new - acc) / (k + 2) with
     stochastic rounding; dst bits 126..127 are kept.
  4. The mode is latched at the dark frame (shot mode 0x0801): switching mid-composite does nothing
     until the next composite.
  5b. Long composites (k = 40,000 / 1,000,000) stay bit exact with the per-frame weight shift.
  5. Unbiased over 400 frames: frames alternating 1000 / 1001 average to 1000.5 +- 1.2 (floor
     rounding would sink ~200 LSB below it).
  6. A frame cut short (only 2 of 3 cores finished) is counted and logged once when the composite ends.
  7. Hot unload restores all four call sites (stock lighten again).
"""

from __future__ import annotations

import argparse
import json
import random
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from elftools.elf.elffile import ELFFile

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A003F00
SCRATCH = 0x0A120000
CS_LEAF, CS_DISPATCH, CS_SEL_A, CS_SEL_B = 0x06794B3E, 0x06794982, 0x067C3D5A, 0x067C3FC0
CALL_SITES = [CS_LEAF, CS_DISPATCH, CS_SEL_A, CS_SEL_B]
STOCK_WORKER, STOCK_SPLIT, STOCK_SEL = 0x06794B16, 0x06794B96, 0x0681901A
VA_SKIP_FLAG, VA_ABORT = 0x063188E2, 0x08AA021C
STRIDE, H = 128, 3                 # 3 rows x 128 B: one 128 B step per core
BUF = 3 * STRIDE
NEW, ACC0, ACC1, STRUCT = SCRATCH + 0x1000, SCRATCH + 0x2000, SCRATCH + 0x3000, SCRATCH + 0x4000
M32 = 0xFFFFFFFF


def elf_sym_offset(elf_path: Path, sym_name: str) -> int:
    with elf_path.open("rb") as f:
        for s in ELFFile(f).get_section_by_name(".symtab").iter_symbols():
            if s.name == sym_name:
                return int(s["st_value"])
    raise KeyError(sym_name)


def unpack16(b: bytes) -> list[int]:
    v = int.from_bytes(b, "little")
    return [(v >> (14 * i)) & 0x3FFF for i in range(9)]


def pack16(px: list[int], top2: int) -> bytes:
    v = sum((p & 0x3FFF) << (14 * i) for i, p in enumerate(px)) | (top2 << 126)
    return v.to_bytes(16, "little")


def rand_buf(rng: random.Random, lo: int = 200, hi: int = 16383) -> bytes:
    return b"".join(pack16([rng.randint(lo, hi) for _ in range(9)], rng.randint(0, 3)) for _ in range(BUF // 16))


def xs(x: int) -> int:
    x ^= (x << 13) & M32
    x ^= x >> 17
    x ^= (x << 5) & M32
    return x


def model_mean(new: bytes, acc: bytes, dst_old: bytes, d_addr: int, k: int) -> bytes:
    """Bit-exact model of lvcnd hk_leaf for every 128 B step of the buffer."""
    m = k + 2
    sh = 16 + min(m.bit_length() - 1, 14)       # per-frame weight shift, 17..30
    w = ((1 << sh) + (m >> 1)) // m             # round(2^sh / m) <= 2^16
    rt = 32 - sh
    seed = ((k + 1) * 0x9E3779B9) & M32
    out = bytearray()
    for step in range(BUF // 128):
        d = d_addr + step * 128
        x = ((d * 2654435761) & M32) ^ seed
        if x == 0:
            x = 0x6C8E9CF5
        for lane in range(8):
            o = step * 128 + lane * 16
            a, n = unpack16(acc[o:o + 16]), unpack16(new[o:o + 16])
            px = []
            for i in range(9):
                if i % 2 == 0:
                    x = xs(x)
                    r = ((x << 16) & M32) >> rt
                else:
                    r = (x & 0xFFFF0000) >> rt
                px.append((a[i] + (((n[i] - a[i]) * w + r) >> sh)) & 0x3FFF)
            top2 = dst_old[o + 15] >> 6
            out += pack16(px, top2)
    return bytes(out)


def model_max(new: bytes, acc: bytes, dst_old: bytes) -> bytes:
    out = bytearray()
    for o in range(0, BUF, 16):
        px = [max(x, y) for x, y in zip(unpack16(new[o:o + 16]), unpack16(acc[o:o + 16]))]
        out += pack16(px, dst_old[o + 15] >> 6)
    return bytes(out)


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description="lvcnd.s5p QEMU E2E"))
    args = ap.parse_args()
    t0 = time.perf_counter()
    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1
    elf = DEVKIT_ROOT / "build" / "plg_lvcnd.elf"
    rng = random.Random(0x5D)

    with tempfile.TemporaryDirectory(prefix="s5-lvcnd-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        prog = (unpack_dir / "03_program.bin").read_bytes()
        loads = [
            (unpack_dir / "03_program.bin", 0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]
        sd = {
            "A:\\S5_DK.BIN": args.mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"lvcnd.s5p\n",
            "A:\\MODS\\lvcnd.s5p": (args.mods_dir / "lvcnd.s5p").read_bytes(),
        }

        def stock32(va: int) -> int:
            return struct.unpack_from("<I", prog, va - 0x06280000)[0]

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)
            vg = vq.OpenVGCanvas(960, 640)
            h, counts, canvas = vq.make_hle(sd, vg)
            shot = [0x0800]
            splits = [0]

            def hle_sel(gg) -> None:
                gg.wreg(0, shot[0])

            def hle_split(gg) -> None:
                splits[0] += 1
                gg.wreg(0, 0)

            h[STOCK_SEL] = hle_sel
            h[STOCK_SPLIT] = hle_split
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)

            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = vq.read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["records"][0]["name"] == "lvcnd.s5p", f"load failed: {led}"
            assert "C" in led["trace"], f"boot trace: {led}"
            base = led["records"][0]["load_base"]
            sym = lambda n: base + elf_sym_offset(elf, n)  # noqa: E731
            va_mode, va_short, va_frames = sym("s_mode"), sym("s_short"), sym("s_frames")

            def r16(va: int) -> int:
                return struct.unpack("<H", g.rmem(va, 2))[0]

            def r32(va: int) -> int:
                return struct.unpack("<I", g.rmem(va, 4))[0]

            def bl_target(cs: int) -> int:
                hw1, hw2 = r16(cs), r16(cs + 2)
                assert (hw1 & 0xF800) == 0xF000 and (hw2 & 0xD000) == 0xD000, f"no BL at 0x{cs:08X}"
                s_ = (hw1 >> 10) & 1
                i1 = 1 ^ (((hw2 >> 13) & 1) ^ s_)
                i2 = 1 ^ (((hw2 >> 11) & 1) ^ s_)
                imm = (s_ << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1)
                if s_:
                    imm -= 1 << 25
                return cs + 4 + imm

            def call(cs: int, r0: int = 0, r1: int = 0, r2: int = 0, r3: int = 0) -> int:
                _, rc = vq.run_thumb(g, bl_target(cs) | 1, 0x0A002FF0, {RET_TRAP}, h,
                                     r0=r0, r1=r1, r2=r2, r3=r3, lr=RET_TRAP)
                return rc

            def start_composite() -> None:          # dark frame: shot mode 0x0801
                shot[0] = 0x0801
                call(CS_SEL_A)
                shot[0] = 0x0800
                call(CS_SEL_B)

            def end_composite() -> None:            # shot mode leaves 0x0800/0x0801 when the user stops
                shot[0] = 0x0100
                call(CS_SEL_A)

            def ring_log() -> str:                  # Core persistent ring log body (0x07202040 + 16 B hdr)
                return g.rmem(0x07202050, 4096).replace(b"\x00", b"").decode("utf-8", "replace")

            def frame(new: int, acc: int, dst: int, cores: int = 3) -> None:
                g.wmem(STRUCT, struct.pack("<8I", new, acc, dst, 0x1788, H, STRIDE, 0, 0))
                call(CS_DISPATCH, r0=STRUCT)
                for c in range(cores):               # the three RTOS cores, one third each
                    o = c * STRIDE
                    vq.run_thumb(g, STOCK_WORKER | 1, 0x0A002FF0, {RET_TRAP}, h,
                                 r0=3, r1=new + o, r2=acc + o, r3=dst + o, lr=RET_TRAP)

            g.wmem(VA_SKIP_FLAG, b"\x00\x00")
            g.wmem(VA_ABORT, b"\x00")

            # 1. boot
            for cs in CALL_SITES:
                assert r32(cs) != stock32(cs), f"call site 0x{cs:08X} not hooked"
            assert struct.unpack("<i", g.rmem(va_mode, 4))[0] == 0, "default must be stock lighten"
            def press_mode_key(mask: int) -> None:
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, mask)
                g.wmem(0x0A002FF0 + 0x48, pkt)
                _, consumed = vq.run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert consumed == 1, f"UI key {mask:#x} was not consumed"

            vq.run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_mode_key(0)  # Release the menu-open guard.
            press_mode_key(0x10)  # SET -> running mean
            assert r32(va_mode) == 1, "SET did not select mean mode"
            vq.run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.fdl_draws > 0, "LVC menu did not render"
            canvas.save_png(DEVKIT_ROOT / "out" / "lvcnd_ui.png", crop=(960, 640))
            press_mode_key(0x10)  # SET -> stock lighten
            assert r32(va_mode) == 0, "SET did not restore stock mode"
            press_mode_key(0x2000)  # Q -> leave the menu
            assert counts["orig_phys_disp"] == 0, "LVC menu keys reached stock handlers"
            print("[PASS] Test 1 (boot, defaults, and 960x640 upstream UI mode switch)")

            # 2. stock lighten
            start_composite()
            nb, ab, db = rand_buf(rng), rand_buf(rng), rand_buf(rng)
            g.wmem(NEW, nb); g.wmem(ACC0, ab); g.wmem(ACC1, db)
            frame(NEW, ACC0, ACC1)
            assert g.rmem(ACC1, BUF) == model_max(nb, ab, db), "stock mode must keep the stock max leaf"
            assert splits[0] == 1, "dispatch must still reach the stock split"
            print("[PASS] Test 2 (stock mode: real leaf gives per-pixel max of 9 x 14-bit px per 16 B)")

            # 3. mean, bit exact over 6 ping-pong frames
            g.wmem(va_mode, struct.pack("<i", 1))
            start_composite()
            acc_addr, dst_addr = ACC0, ACC1
            acc = rand_buf(rng)
            g.wmem(acc_addr, acc)
            for k in range(6):
                nb, dold = rand_buf(rng), rand_buf(rng)
                g.wmem(NEW, nb); g.wmem(dst_addr, dold)
                frame(NEW, acc_addr, dst_addr)
                got = g.rmem(dst_addr, BUF)
                want = model_mean(nb, acc, dold, dst_addr, k)
                assert got == want, f"mean frame {k}: mismatch at byte {next(i for i in range(BUF) if got[i] != want[i])}"
                acc = got
                acc_addr, dst_addr = dst_addr, acc_addr
            assert r32(va_frames) == 6, f"frame count {r32(va_frames)}"
            print("[PASS] Test 3 (mean: 6 ping-pong frames bit-exact vs model, dst bits 126..127 kept)")

            # 4. latched at the dark frame
            g.wmem(va_mode, struct.pack("<i", 0))
            nb, dold = rand_buf(rng), rand_buf(rng)
            g.wmem(NEW, nb); g.wmem(dst_addr, dold)
            frame(NEW, acc_addr, dst_addr)
            assert g.rmem(dst_addr, BUF) == model_mean(nb, acc, dold, dst_addr, 6), "mode change applied mid-composite"
            start_composite()
            nb, ab, db = rand_buf(rng), rand_buf(rng), rand_buf(rng)
            g.wmem(NEW, nb); g.wmem(ACC0, ab); g.wmem(ACC1, db)
            frame(NEW, ACC0, ACC1)
            assert g.rmem(ACC1, BUF) == model_max(nb, ab, db), "next composite must be stock lighten"
            print("[PASS] Test 4 (mode latched at the dark frame; next composite follows the menu)")

            # 5. unbiased long run: 1000 / 1001 alternating -> 1000.5
            g.wmem(va_mode, struct.pack("<i", 1))
            start_composite()
            flat = lambda v: pack16([v] * 9, 0) * (BUF // 16)  # noqa: E731
            g.wmem(ACC0, flat(1000))
            acc_addr, dst_addr = ACC0, ACC1
            n_frames = 400
            for k in range(n_frames):
                g.wmem(NEW, flat(1001 if k % 2 == 0 else 1000))
                frame(NEW, acc_addr, dst_addr)
                acc_addr, dst_addr = dst_addr, acc_addr
            px = [p for o in range(0, BUF, 16) for p in unpack16(g.rmem(acc_addr, BUF)[o:o + 16])]
            avg = sum(px) / len(px)
            # stochastic rounding: unbiased, bounded per-pixel noise, no drift (round-down would sit ~N/2 lower)
            assert abs(avg - 1000.5) <= 1.2 and max(px) - min(px) <= 48, f"biased mean {avg:.2f} ({min(px)}..{max(px)})"
            print(f"[PASS] Test 5 (unbiased: {n_frames} frames of 1000/1001 -> {avg:.2f})")

            # 6. frame cut short
            start_composite()
            frame(NEW, ACC0, ACC1)
            frame(NEW, ACC1, ACC0, cores=2)        # one core aborted
            frame(NEW, ACC0, ACC1)
            assert r32(va_short) == 1, f"short frames {r32(va_short)}"
            end_composite()
            assert "[lvcnd] mean composite: 3 frames (ND3), 1 cut short" in ring_log(), "composite summary not logged"
            n_logs = ring_log().count("[lvcnd] mean composite")
            call(CS_SEL_B)                          # later selector calls must not log again
            assert ring_log().count("[lvcnd] mean composite") == n_logs, "composite logged twice"
            print("[PASS] Test 6 (a frame cut short is counted and logged once when the composite ends)")

            # 6b. long composites: per-frame weight shift keeps 1/(k+2) precise (bit exact at k = 40,000 / 1,000,000)
            va_k = sym("s_k")
            for kk in (40000, 1000000):
                start_composite()
                g.wmem(va_k, struct.pack("<I", kk))
                nb, ab, dold = rand_buf(rng), rand_buf(rng), rand_buf(rng)
                g.wmem(NEW, nb); g.wmem(ACC0, ab); g.wmem(ACC1, dold)
                frame(NEW, ACC0, ACC1)
                got = g.rmem(ACC1, BUF)
                want = model_mean(nb, ab, dold, ACC1, kk)
                assert got == want, f"k={kk}: mismatch at byte {next(i for i in range(BUF) if got[i] != want[i])}"
                assert got != dold and got != ab, f"k={kk}: frame not composited"
            print("[PASS] Test 6b (long composites: k = 40,000 / 1,000,000 bit-exact, new frames still counted)")

            # 7. hot unload
            g.wmem(SCRATCH + 0x400, b"lvcnd.s5p\x00")
            _, rc = vq.run_thumb(g, unload_fn, 0x0A002FF0, {RET_TRAP}, h, r0=SCRATCH + 0x400, lr=RET_TRAP)
            assert rc == 0, f"unload rc={rc}"
            for cs in CALL_SITES:
                assert r32(cs) == stock32(cs), f"call site 0x{cs:08X} not restored"
            nb, ab, db = rand_buf(rng), rand_buf(rng), rand_buf(rng)
            g.wmem(NEW, nb); g.wmem(ACC0, ab); g.wmem(ACC1, db)
            for c in range(3):
                o = c * STRIDE
                vq.run_thumb(g, STOCK_WORKER | 1, 0x0A002FF0, {RET_TRAP}, h,
                             r0=3, r1=NEW + o, r2=ACC0 + o, r3=ACC1 + o, lr=RET_TRAP)
            assert g.rmem(ACC1, BUF) == model_max(nb, ab, db), "stock lighten after unload"
            print("[PASS] Test 7 (hot unload restores all four call sites)")

    print(f"[DONE] ALL 8/8 lvcnd.s5p QEMU tests PASSED in {time.perf_counter() - t0:.1f}s")


if __name__ == "__main__":
    main()
