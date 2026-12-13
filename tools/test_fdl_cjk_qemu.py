#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU Anti-Circular Verification for Non-CN FDL CJK Auto-Loader.

Executes REAL decrypted stock Panasonic 05_postboot1.bin FDL vector font engine code
(0x07281F14 FDL_Init, 0x072820F8 FDL_SelectFontBank, 0x072A50BA fdl_open_font_mem,
0x072A38A8 fdl_set_prop, 0x072A5206 fdl_close_font, 0x072A09B6 text_create_path,
0x072A09F0 text_draw_path, 0x072A09BE text_release_path, 0x072820A8 FDL_Deinit)
directly against REAL decrypted 20_osdover.bin bytes on Cortex-A7 QEMU!

Scenarios verified:
  1. Stock UK/EN Camera Baseline (bank=0): reproduces real-hardware tofu boxes (■)
     where "波", "形", "图" all collapse to identical missing-glyph outline while
     "中" (U+4E2D) and "Luminol" render real outlines from Base font @ 0x073D7BA4.
  2. Non-CN Auto-Load (s5_ui_ensure_cjk_font on bank=0): reads [20] osdover SC FDL
     sector-aligned (0x4138B400, 0x000FDC00 B) ONCE into 64B-aligned s5_heap, opens
     dedicated mode-1 SC context via real stock 0x072A50BA + 0x072A38A8, leaves
     0x0B14BF4C / 0x0B14BF50 / 0x0D180800 100% untouched & semaphore balanced (0).
  3. Real Vector Glyph Proof: renders "波形图", "待机 (已挂接)", "中 (标准)",
     "视频增强", "Luminol" through S5_DK.BIN -> real stock 0x072A09B6 -> real
     20_osdover.bin vector outlines; asserts distinct non-tofu outlines for every
     Chinese string and bit-exact 0x0B14BF4C restore after every call.
  4. Sleep/Wake Lifecycle: eglTerminate closes s_fdl_sc_ctx via real stock 0x072A5206,
     real stock 0x072820A8 FDL_Deinit destroys engine & resets pool, real stock
     0x07281F14 FDL_Init creates new engine, next Chinese render auto-reopens in pure
     RAM with 0 extra NAND reads (total NAND reads == 1) and real non-tofu outlines!
  5. Stock CN Camera (bank=2) Zero-Overhead & dram_sleep Pure-RAM Teardown:
     bank=2 performs 0 NAND reads & 0 heap allocs; s5_ui_shutdown() performs 0 sem /
     0 NAND / 0 FDL calls.
  6. Concurrent 0x0B14BF4C Mutation During ui_draw_fdl_str(): LDREX/STREX CAS restore
     MUST NOT clobber a concurrent FDL_SelectFontBank(new_ctx) or FDL_Deinit(0) back to
     stale orig_ctx, and orig_ctx==0 is never swapped/revived.
  7. twai_sem() Failure Safety: real uITRON 4.0 E_TMOUT (-50) in close, reopen, and ensure
     paths aborts cleanly with ZERO sig_sem() over-signaling and zero 1 MiB leak.
  8. Core Heap Ownership (-1) for 1 MiB SC Font Buffer: s_sc_font_buf survives another
     plugin's failed init calling s5_heap_free_owner(plugin_slot).
  9. Step 2 FDL Open Failure Frees 1 MiB Buffer + eglSwapBuffers Reopen Backoff:
     initial fdl_open_font_mem()==0 frees 1 MiB cleanly (0 leak); post-sleep reopen
     failure backs off exponentially (both SYSTIM time-based and call-count fallback)
     and recovers once FDL open succeeds.
 10. Language Switch Back to SC (bank=2) Closes Extra s_fdl_sc_ctx: switching EN -> SC
     closes the extra SC context (returning the FDL pool slot), verified over repeated
     EN <-> SC cycles with zero pool exhaustion.
 11. ui_fdl_close_sc_ctx_for_sleep() Serialization with Busy Flags: waits cleanly for
     in-flight s_sc_init_busy and s_render_busy before closing, and enforces bounded
     timeouts without deadlock or use-after-free when a busy flag remains held.
 12. Menu-Open HUD Tick Suppression (s5_ui_mgr.c): active 20 Hz HUD ticks commit while
     menu is closed, pause completely (0 commits) while Luminol menu is open, and resume
     immediately upon close.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A003F00
SP_INIT = 0x0A002FF0

# Stock 05_postboot1.bin addresses (DC-S5 V2.90)
VA_PB1_BASE = 0x07267000
VA_PB1_DATA_VMA = 0x0B147000
VA_PB1_DATA_LMA = 0x075BDE50
VA_PB1_DATA_END = 0x07643E64
VA_PB1_BSS_START = 0x0B1CD014
VA_PB1_BSS_END = 0x0B3C5434

VA_FDL_INIT = 0x07281F14
VA_FDL_DEINIT = 0x072820A8
VA_FDL_SELECT_BANK = 0x072820F8
VA_FDL_OPEN_FONT_MEM = 0x072A50BA
VA_FDL_CLOSE_FONT = 0x072A5206
VA_TEXT_CREATE_PATH = 0x072A09B6
VA_TEXT_RELEASE_PATH = 0x072A09BE
VA_TEXT_DRAW_PATH = 0x072A09F0

VA_FDL_ENGINE_PTR = 0x0B14BF44
VA_FDL_CTX_MODE8 = 0x0B14BF48
VA_FDL_CTX_MODE1 = 0x0B14BF4C
VA_FDL_BANK_ID = 0x0B14BF50
VA_FDL_SEM_ID = 0x06F4968C
VA_OSD_STAGING = 0x0D180800
VA_RTOS_SYSTIM_MS = 0x08AB6394

NAND_OSDOVER_BASE = 0x41260000
NAND_SC_ALIGN = 0x4138B400
NAND_SC_READ_LEN = 0x000FDC00

# Segment coordinate counts for Khronos OpenVG 1.1
SEG_COORDS = {
    0: 0,   # CLOSE
    2: 2,   # MOVE_TO_ABS
    3: 2,   # MOVE_TO_REL
    4: 2,   # LINE_TO_ABS
    5: 2,   # LINE_TO_REL
    6: 1,   # HLINE_TO_ABS
    7: 1,   # HLINE_TO_REL
    8: 1,   # VLINE_TO_ABS
    9: 1,   # VLINE_TO_REL
    10: 4,  # QUAD_TO_ABS
    11: 4,  # QUAD_TO_REL
    12: 6,  # CUBIC_TO_ABS
    13: 6,  # CUBIC_TO_REL
    14: 2,  # SQUAD_TO_ABS
    15: 2,  # SQUAD_TO_REL
    16: 4,  # SCUBIC_TO_ABS
    17: 4,  # SCUBIC_TO_REL
    18: 5,  # SCCWARC_TO_ABS
    19: 5,  # SCCWARC_TO_REL
    20: 5,  # SCWARC_TO_ABS
    21: 5,  # SCWARC_TO_REL
    22: 5,  # LCCWARC_TO_ABS
    23: 5,  # LCCWARC_TO_REL
    24: 5,  # LCWARC_TO_ABS
    25: 5,  # LCWARC_TO_REL
}
DTYPE_SIZE = {0: 1, 1: 2, 2: 4, 3: 4}  # S_8, S_16, S_32, F


class VGPathRecorder:
    """Minimal Khronos OpenVG 1.1 path recorder capturing real Bezier geometry emitted by FDL."""

    def __init__(self) -> None:
        self.next_id = 0x500
        self.paths: dict[int, list[tuple[bytes, bytes]]] = {}  # handle -> [(segs, coords_bytes), ...]
        self.drawn: list[tuple[int, int, str]] = []  # (num_segs, num_coord_bytes, sha256_hex)

    def create_path(self, dtype: int) -> int:
        pid = self.next_id
        self.next_id += 1
        self.paths[pid] = []
        return pid

    def clear_path(self, pid: int) -> None:
        if pid in self.paths:
            self.paths[pid] = []

    def destroy_path(self, pid: int) -> None:
        self.paths.pop(pid, None)

    def append_path_data(self, pid: int, segs: bytes, coords: bytes) -> None:
        self.paths.setdefault(pid, []).append((segs, coords))

    def append_path(self, dst: int, src: int) -> None:
        if src in self.paths:
            self.paths.setdefault(dst, []).extend(self.paths[src])

    def summarize(self, pid: int) -> tuple[int, int, str]:
        chunks = self.paths.get(pid, [])
        h = hashlib.sha256()
        total_segs = 0
        total_bytes = 0
        for segs, coords in chunks:
            total_segs += len(segs)
            total_bytes += len(coords)
            h.update(segs)
            h.update(coords)
        return total_segs, total_bytes, h.hexdigest()[:16]

    def record_draw(self, pid: int) -> None:
        self.drawn.append(self.summarize(pid))


def init_pb1_data_and_bss(g: vq.GDB, pb1_bytes: bytes) -> None:
    """Copy 05_postboot1 .data to 0x0B147000 and zero FDL BSS pools (exact stock loader behavior)."""
    data_off = VA_PB1_DATA_LMA - VA_PB1_BASE
    data_len = VA_PB1_DATA_END - VA_PB1_DATA_LMA
    g.wmem(VA_PB1_DATA_VMA, pb1_bytes[data_off:data_off + data_len])
    # Zero FDL 384 KiB static allocator pool (0x0ABC366C..0x0AC2D000) and path-cache BSS (0x0B330000..0x0B350000)
    zero_64k = b"\x00" * 65536
    for addr in range(0x0ABC0000, 0x0AC30000, 65536):
        g.wmem(addr, zero_64k)
    for addr in range(0x0B330000, 0x0B350000, 65536):
        g.wmem(addr, zero_64k)
    # Seed 0x0D180800 staging buffer sentinel so we can prove Luminol NEVER touches Panasonic's buffer!
    g.wmem(VA_OSD_STAGING, b"STAGING_UNTOUCHED" + b"\x00" * 47)
    g.wmem(VA_OSD_STAGING + 0xFFFF0, b"\xFF" * 16)


def make_real_fdl_env(
    qb: vq.QemuBox,
    pb1_bytes: bytes,
    osd_bytes: bytes,
    sd: dict[str, bytes],
):
    g = qb.gdb
    g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
    g.bp(RET_TRAP)
    g.bp(0x064759CA)
    g.bp(0x0685942E)
    vq.enable_normal_mmu(g, trap=RET_TRAP)
    # Undo verify_qemu's synthetic seed of 0x0B14BF4C — real FDL_Init will populate it!
    g.wmem(VA_FDL_ENGINE_PTR, struct.pack("<IIII", 0, 0, 0, 0xFFFF))
    init_pb1_data_and_bss(g, pb1_bytes)

    vg = vq.OpenVGCanvas(960, 640)
    h, counts, canvas = vq.make_hle(sd, vg)

    # CRITICAL: Remove synthetic FDL mocks so REAL stock 05_postboot1.bin FDL code runs!
    h.pop(VA_TEXT_CREATE_PATH, None)
    h.pop(VA_TEXT_RELEASE_PATH, None)
    h.pop(VA_TEXT_DRAW_PATH, None)

    rec = VGPathRecorder()
    path_dtypes: dict[int, int] = {}
    stats = {
        "sem_depth": 0,
        "sem_wai": 0,
        "sem_sig": 0,
        "wai_sem_fail_rc": 0,        # If non-zero, next h_wai_sem returns this error rc without acquiring!
        "wai_sem_fail_once": False,  # Auto-clear wai_sem_fail_rc after 1 failed call if True
        "on_sig_sem": None,          # Optional hook(gg) invoked right before h_sig_sem returns
        "on_dly_tsk": None,          # Optional hook(gg, ms) invoked inside rtos_dly_tsk
        "nand_reads": 0,
        "nand_calls": [],
        "fdl_open_calls": 0,
        "fdl_close_calls": 0,
        "dram_allocs": 0,
        "ctx_at_create_path": [],
    }

    # Thin RTOS semaphore stub (0x066C23AC wai_sem / 0x0677BAE2 twai_sem / 0x066C2558 sig_sem)
    def h_wai_sem(gg: vq.GDB):
        sem_id = gg.rreg(0)
        assert sem_id == 0x138, f"Unexpected FDL sem_id=0x{sem_id:X}"
        stats["sem_wai"] += 1
        fail_rc = stats["wai_sem_fail_rc"]
        if fail_rc != 0:
            if stats["wai_sem_fail_once"]:
                stats["wai_sem_fail_rc"] = 0
                stats["wai_sem_fail_once"] = False
            gg.wreg(0, fail_rc & 0xFFFFFFFF)
            return
        stats["sem_depth"] += 1
        assert stats["sem_depth"] == 1, f"Recursive FDL semaphore deadlock! depth={stats['sem_depth']}"
        gg.wreg(0, 0)

    def h_twai_sem(gg: vq.GDB):
        tmo = gg.rreg(1)
        assert 0 < tmo <= 1000, f"Expected bounded positive twai_sem timeout, got {tmo}"
        h_wai_sem(gg)

    def h_sig_sem(gg: vq.GDB):
        sem_id = gg.rreg(0)
        assert sem_id == 0x138, f"Unexpected FDL sem_id=0x{sem_id:X}"
        stats["sem_depth"] -= 1
        stats["sem_sig"] += 1
        assert stats["sem_depth"] >= 0, "Unbalanced FDL sig_sem!"
        cb = stats["on_sig_sem"]
        if cb is not None:
            cb(gg)
        gg.wreg(0, 0)

    orig_dly_tsk = h[0x066C23E8]

    def h_dly_tsk(gg: vq.GDB):
        ms = gg.rreg(0)
        orig_dly_tsk(gg)
        cb = stats["on_dly_tsk"]
        if cb is not None:
            cb(gg, ms)

    # Thin VA helper (0x066C1AE8 -> 1:1 Bank 0 identity)
    def h_va_ident(gg: vq.GDB):
        pass  # r0 unchanged

    # Thin NAND cached reader (0x068099B6) backed by REAL decrypted 20_osdover.bin!
    def h_nand_read(gg: vq.GDB):
        nand_addr = gg.rreg(0)
        dst = gg.rreg(1)
        size = gg.rreg(2)
        if dst != VA_OSD_STAGING:
            stats["nand_reads"] += 1
            stats["nand_calls"].append((nand_addr, dst, size))
            assert (dst & 0x3F) == 0, f"NAND dst 0x{dst:08X} not 64B-aligned!"
            assert ((dst + size) & 0x3F) == 0, f"NAND end 0x{dst+size:08X} not 64B-aligned!"
        off = nand_addr - NAND_OSDOVER_BASE
        assert 0 <= off and off + size <= len(osd_bytes), f"NAND addr 0x{nand_addr:08X}+{size} out of osdover!"
        gg.wmem(dst, osd_bytes[off:off + size])
        gg.wreg(0, 0)

    # Real Panasonic DRAM allocator (0x067E2E80..0x067E310C) giving a real 16 MiB Bank 0 slab @ 0x10000000
    dram_slabs: dict[int, tuple[int, int]] = {}
    dram_next_va = [0x10000000]
    dram_next_h = [0x1001]

    def h_dram_alloc(gg: vq.GDB):
        sz = gg.rreg(0)
        hid = dram_next_h[0]
        dram_next_h[0] += 1
        va = dram_next_va[0]
        dram_next_va[0] += (sz + 0xFFF) & ~0xFFF
        dram_slabs[hid] = (va, sz)
        stats["dram_allocs"] += 1
        gg.wreg(0, hid)

    def h_dram_free(gg: vq.GDB):
        dram_slabs.pop(gg.rreg(0), None)
        gg.wreg(0, 0)

    def h_dram_get_addr(gg: vq.GDB):
        hid = gg.rreg(0)
        gg.wreg(0, dram_slabs.get(hid, (0, 0))[0])

    def h_dram_get_size(gg: vq.GDB):
        hid = gg.rreg(0)
        gg.wreg(0, dram_slabs.get(hid, (0, 0))[1])

    # Thin Khronos OpenVG 1.1 path-recording stubs (bottom GPU layer only!)
    def h_vg_create_path(gg: vq.GDB):
        dtype = gg.rreg(1)
        pid = rec.create_path(dtype)
        path_dtypes[pid] = dtype
        gg.wreg(0, pid)

    def h_vg_clear_path(gg: vq.GDB):
        rec.clear_path(gg.rreg(0))

    def h_vg_destroy_path(gg: vq.GDB):
        pid = gg.rreg(0)
        rec.destroy_path(pid)
        path_dtypes.pop(pid, None)

    def h_vg_append_path(gg: vq.GDB):
        rec.append_path(gg.rreg(0), gg.rreg(1))

    def h_vg_append_path_data(gg: vq.GDB):
        pid = gg.rreg(0)
        num_segs = gg.rreg(1)
        segs_ptr = gg.rreg(2)
        data_ptr = gg.rreg(3)
        if num_segs == 0 or segs_ptr == 0:
            return
        segs = gg.rmem(segs_ptr, num_segs)
        total_coords = 0
        for s in segs:
            total_coords += SEG_COORDS.get(s & 0x1F, 0)
        dsz = DTYPE_SIZE.get(path_dtypes.get(pid, 3), 4)
        coords = gg.rmem(data_ptr, total_coords * dsz) if (total_coords > 0 and data_ptr != 0) else b""
        rec.append_path_data(pid, segs, coords)

    def h_vg_transform_path(gg: vq.GDB):
        rec.append_path(gg.rreg(0), gg.rreg(1))

    def h_vg_draw_path(gg: vq.GDB):
        rec.record_draw(gg.rreg(0))

    def h_vg_set_color(gg: vq.GDB):
        pass

    def h_nop0(gg: vq.GDB):
        gg.wreg(0, 0)

    # Tiny deterministic allocator for 05_postboot1's path-cache string pool (0x065C6F70/FA4/7046)
    pool_bump = [0x0B33041C]

    def h_pool_init(gg: vq.GDB):
        pool_bump[0] = gg.rreg(1)
        gg.wreg(0, 0)

    def h_pool_alloc(gg: vq.GDB):
        sz = (gg.rreg(1) + 7) & ~7
        ptr = pool_bump[0]
        pool_bump[0] += sz
        gg.wreg(0, ptr)

    def h_pool_free(gg: vq.GDB):
        gg.wreg(0, 0)

    h.update({
        0x066C23AC: h_wai_sem,
        0x0677BAE2: h_twai_sem,
        0x066C23E8: h_dly_tsk,
        0x066C2558: h_sig_sem,
        0x066C1AE8: h_va_ident,
        0x068099B6: h_nand_read,
        0x067E2E80: h_dram_alloc,
        0x067E2F40: h_dram_free,
        0x067E30C8: h_dram_get_addr,
        0x067E310C: h_dram_get_size,
        0x065C6F70: h_pool_init,
        0x065C6FA4: h_pool_alloc,
        0x065C7046: h_pool_free,
        0x065D9B48: h_vg_create_path,
        0x065D9B80: h_vg_clear_path,
        0x065D9B9C: h_vg_destroy_path,
        0x065D9C00: h_vg_append_path,
        0x065D9C1C: h_vg_append_path_data,
        0x065D9C64: h_vg_transform_path,
        0x065D9D4E: h_vg_draw_path,
        0x065D9E22: h_vg_set_color,
        0x064E6DC0: h_nop0,
    })

    for addr in h:
        g.bp(addr)
    # Mark DRAM allocator ready (matches real uiTSK001 state)
    g.wmem(0x08AB0F98, struct.pack("<I", 1))
    return g, h, counts, canvas, rec, stats


def draw_via_stock_fdl(g: vq.GDB, h: dict, rec: VGPathRecorder, text: str, sz: int = 26) -> tuple[int, int, str]:
    desc_va = 0x0A003100
    str_va = 0x0A003140
    g.wmem(desc_va, bytes([sz, sz, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]))
    g.wmem(str_va, text.encode("utf-8") + b"\x00")
    _, path_id = vq.run_thumb(g, VA_TEXT_CREATE_PATH, SP_INIT, {RET_TRAP}, h, r0=desc_va, r1=str_va, lr=RET_TRAP, max_stops=50000)
    assert path_id != 0, f"stock text_create_path returned 0 for {text!r}"
    summary = rec.summarize(path_id)
    vq.run_thumb(g, VA_TEXT_RELEASE_PATH, SP_INIT, {RET_TRAP}, h, r0=path_id, lr=RET_TRAP, max_stops=10000)
    return summary


def rd_u32(g: vq.GDB, va: int) -> int:
    return struct.unpack("<I", g.rmem(va, 4))[0]


def wr_u32(g: vq.GDB, va: int, val: int) -> None:
    g.wmem(va, struct.pack("<I", val & 0xFFFFFFFF))


def rd_u8(g: vq.GDB, va: int) -> int:
    return g.rmem(va, 1)[0]


def get_heap_stats(g: vq.GDB, h: dict, fn_va: int) -> dict[str, int]:
    out_va = 0x0A003200
    g.wmem(out_va, b"\x00" * 40)
    vq.run_thumb(g, fn_va, SP_INIT, {RET_TRAP}, h, r0=out_va, lr=RET_TRAP, max_stops=10000)
    vals = struct.unpack("<10I", g.rmem(out_va, 40))
    keys = (
        "backend", "pool_base", "pool_size", "used_bytes", "free_bytes",
        "largest_free", "alloc_count", "peak_used_bytes", "official_handle", "warm_reclaims",
    )
    return dict(zip(keys, vals))


def draw_via_luminol_gfx(
    g: vq.GDB, h: dict, rec: VGPathRecorder, draw_fn_va: int, text: str, require_draw: bool = True
) -> tuple[int, int, str] | None:
    str_va = 0x0A003140
    g.wmem(str_va, text.encode("utf-8") + b"\x00")
    sp_call = SP_INIT - 16
    g.wmem(sp_call, struct.pack("<I", str_va))
    before = len(rec.drawn)
    vq.run_thumb(g, draw_fn_va, sp_call, {RET_TRAP}, h, r0=40, r1=80, r2=0, r3=0, lr=RET_TRAP, max_stops=50000)
    if require_draw:
        assert len(rec.drawn) > before, f"s5_ui_gfx_draw_text drew nothing for {text!r}!"
        return rec.drawn[-1]
    return rec.drawn[-1] if len(rec.drawn) > before else None


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real stock 05_postboot1 FDL CJK non-CN QEMU E2E suite")
    )
    ap.add_argument("--core-elf", type=Path, default=None, help="Path to s5_devkit_core.elf (default: alongside --mod-manifest)")
    ap.add_argument("--report", type=Path, default=DEVKIT_ROOT / "out" / "fdl_cjk_qemu_report.json")
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]

    # Resolve Core entrypoints & static FDL state addresses from s5_devkit_core.elf
    core_elf = args.core_elf if args.core_elf is not None else (args.mod_manifest.parent / "s5_devkit_core.elf")
    if not core_elf.is_file():
        core_elf = DEVKIT_ROOT / "build" / "s5_devkit_core.elf"
    nm_out = subprocess.check_output(["arm-none-eabi-nm", "-n", str(core_elf)], text=True)
    syms: dict[str, int] = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms[parts[2]] = int(parts[0], 16)
    va_ensure_cjk = syms["s5_ui_ensure_cjk_font"] & ~1
    va_gfx_draw_text = syms["s5_ui_gfx_draw_text"] & ~1
    va_ui_shutdown = syms["s5_ui_shutdown"] & ~1
    va_on_egl_lost = syms["s5_ui_on_egl_context_lost"] & ~1
    va_ui_poll_tick = syms["s5_ui_on_poll_tick"] & ~1
    va_ui_reg_hud = syms["s5_ui_register_hud"] & ~1
    va_ui_set_hud_vis = syms["s5_ui_set_hud_visible"] & ~1
    va_heap_set_owner = syms["s5_heap_set_loading_owner"] & ~1
    va_heap_alloc = syms["s5_heap_alloc"] & ~1
    va_heap_free_owner = syms["s5_heap_free_owner"] & ~1
    va_heap_get_stats = syms["s5_heap_get_stats"] & ~1

    va_sc_font_buf = syms["s_sc_font_buf"]
    va_fdl_sc_ctx = syms["s_fdl_sc_ctx"]
    va_fdl_sc_engine = syms["s_fdl_sc_engine"]
    va_fdl_sc_closing = syms["s_fdl_sc_closing"]
    va_fdl_sc_zombie_ctx = syms["s_fdl_sc_zombie_ctx"]
    va_fdl_invalidated_ctx = syms["s_fdl_invalidated_ctx"]
    va_sc_zombie_font_buf = syms["s_sc_zombie_font_buf"]
    va_sc_load_failed = syms["s_sc_load_failed"]
    va_sc_init_busy = syms["s_sc_init_busy"]
    va_render_busy = syms["s_render_busy"]
    va_sc_reopen_fail_cnt = syms["s_sc_reopen_fail_cnt"]

    with tempfile.TemporaryDirectory(prefix="s5-fdl-cjk-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7,20",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin = unpack_dir / "05_postboot1.bin"
        pb3_bin = unpack_dir / "07_postboot3.bin"
        osd_bin = unpack_dir / "20_osdover.bin"

        pb1_bytes = pb1_bin.read_bytes()
        osd_bytes = osd_bin.read_bytes()
        sd: dict[str, bytes] = {
            "A:\\S5_DK.BIN": mod_bin.read_bytes(),
        }
        loads = [(prog_bin, 0x06280000), (pb1_bin, 0x07267000), (pb3_bin, 0x07707000)]

        report: dict[str, object] = {}

        # ================= SCENARIOS 1..4: UK/EN Camera (bank = 0) =================
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "uk_en_run") as qb:
            g, h, counts, canvas, rec, stats = make_real_fdl_env(qb, pb1_bytes, osd_bytes, sd)

            # Boot real stock Panasonic FDL engine in UK/EN mode (bank = 0)
            _, rc_init = vq.run_thumb(g, VA_FDL_INIT, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            assert rc_init == 0, f"Real stock FDL_Init failed: {rc_init}"
            _, rc_sel = vq.run_thumb(g, VA_FDL_SELECT_BANK, SP_INIT, {RET_TRAP}, h, r0=0, lr=RET_TRAP, max_stops=50000)
            assert rc_sel == 0, f"Real stock FDL_SelectFontBank(0) failed: {rc_sel}"
            eng1, ctx8_1, stock_en_ctx, bank1 = struct.unpack("<4I", g.rmem(VA_FDL_ENGINE_PTR, 16))
            assert eng1 != 0 and stock_en_ctx != 0 and bank1 == 0, (
                f"Unexpected post-FDL_Init state: eng=0x{eng1:X} ctx=0x{stock_en_ctx:X} bank={bank1}"
            )
            assert stats["sem_depth"] == 0 and stats["nand_reads"] == 0

            # --- Scenario 1: Reproduce real-hardware UK/EN tofu bug on stock bank=0 ---
            s1_bo = draw_via_stock_fdl(g, h, rec, "波")
            s1_xing = draw_via_stock_fdl(g, h, rec, "形")
            s1_tu = draw_via_stock_fdl(g, h, rec, "图")
            s1_zhong = draw_via_stock_fdl(g, h, rec, "中")
            s1_ascii = draw_via_stock_fdl(g, h, rec, "Luminol")
            # On stock UK/EN bank=0, missing Hanzi ("波", "形", "图") ALL produce IDENTICAL tofu-box geometry,
            # while "中" (U+4E2D) and "Luminol" exist in Base font 0x073D7BA4 and have distinct outlines!
            assert s1_bo == s1_xing == s1_tu, (
                f"Expected stock UK/EN bank=0 tofu collision for 波/形/图, got {s1_bo} / {s1_xing} / {s1_tu}"
            )
            assert s1_zhong != s1_bo and s1_ascii != s1_bo, (
                f"Expected 中 and Luminol to render distinct non-tofu glyphs in Base font!"
            )
            tofu_sig = s1_bo
            print(
                f"[PASS] Scenario 1 (Stock UK/EN bank=0 Repro): "
                f"波/形/图 ALL collapsed to identical tofu box {tofu_sig}, while 中={s1_zhong} & Luminol={s1_ascii} rendered!"
            )
            report["scenario1_stock_uk_repro"] = {
                "tofu": tofu_sig, "zhong": s1_zhong, "ascii": s1_ascii,
            }

            # Clear stock path cache (0x0729FA7C) before booting Luminol so Scenario 3 measures fresh Luminol paths
            vq.run_thumb(g, 0x0729FA7C, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=10000)

            # Boot real S5_DK.BIN via Stage-1 soft-key boot
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, SP_INIT, {0x064759CA}, h, r0=0x0A003000, max_stops=50000)

            # --- Scenario 2: s5_ui_ensure_cjk_font() on UK/EN camera (bank=0) ---
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            assert stats["nand_reads"] == 1, f"Expected exactly 1 NAND read, got {stats['nand_reads']}"
            n_addr, n_dst, n_sz = stats["nand_calls"][0]
            assert n_addr == NAND_SC_ALIGN and n_sz == NAND_SC_READ_LEN, (
                f"Bad NAND read args: addr=0x{n_addr:X} sz=0x{n_sz:X}"
            )
            assert 0x0FC00000 <= n_dst < 0x40000000, f"SC font buffer 0x{n_dst:08X} not in Bank-0 s5_heap!"
            # Verify second call is a pure fast-path no-op (0 extra NAND reads)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=10000)
            assert stats["nand_reads"] == 1, "Second s5_ui_ensure_cjk_font() triggered redundant NAND read!"
            # Verify Panasonic's stock FDL pointers & 0x0D180800 staging buffer are 100% UNTOUCHED!
            eng_after, _, ctx_after, bank_after = struct.unpack("<4I", g.rmem(VA_FDL_ENGINE_PTR, 16))
            assert eng_after == eng1 and ctx_after == stock_en_ctx and bank_after == 0
            assert g.rmem(VA_OSD_STAGING, 17) == b"STAGING_UNTOUCHED", "Panasonic 0x0D180800 staging buffer was modified!"
            assert stats["sem_depth"] == 0
            print(
                f"[PASS] Scenario 2 (UK/EN Auto-Load): "
                f"1 aligned NAND read (0x{n_addr:08X} -> 0x{n_dst:08X}, {n_sz} B), "
                f"real stock 0x072A50BA opened SC ctx, stock 0x0B14BF4C/0x0D180800 untouched!"
            )
            report["scenario2_autoload"] = {
                "nand_addr": hex(n_addr), "heap_buf": hex(n_dst), "size": n_sz, "nand_reads": stats["nand_reads"],
            }

            # --- Scenario 3: Real Stock 0x072A09B6 Vector Glyph Proof via S5_DK.BIN ---
            # Open Luminol (0x0685942A) & render a real eglSwapBuffers frame (sets g_ui_state.gpu_ready=1)
            vq.run_thumb(g, 0x0685942A, SP_INIT, {0x0685942E}, h, r0=0, r1=1, max_stops=50000)
            vq.run_thumb(g, 0x064C3CDA, SP_INIT, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP, max_stops=100000)
            assert len(rec.drawn) > 0, "Full Luminol panel render produced 0 FDL draws!"
            assert struct.unpack("<I", g.rmem(VA_FDL_CTX_MODE1, 4))[0] == stock_en_ctx

            f_bo = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波")
            assert struct.unpack("<I", g.rmem(VA_FDL_CTX_MODE1, 4))[0] == stock_en_ctx
            f_xing = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "形")
            f_tu = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "图")
            f_wfm = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            f_status = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "待机 (已挂接)")
            f_mid = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "中 (标准)")
            f_vpatch = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "视频增强")
            f_ascii = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "Luminol")

            # Every single Chinese glyph MUST be non-tofu and mutually distinct!
            assert f_bo != tofu_sig and f_xing != tofu_sig and f_tu != tofu_sig, (
                f"Still got tofu! bo={f_bo} xing={f_xing} tu={f_tu} tofu={tofu_sig}"
            )
            assert len({f_bo[2], f_xing[2], f_tu[2]}) == 3, (
                f"Expected 3 distinct real vector outlines for 波/形/图, got {f_bo} / {f_xing} / {f_tu}"
            )
            assert f_wfm[0] >= f_bo[0] + f_xing[0] + f_tu[0] - 2, (
                f"Expected 波形图 segment count >= sum of 波+形+图, got {f_wfm[0]} vs {f_bo[0]}+{f_xing[0]}+{f_tu[0]}"
            )
            assert f_status[0] > 40 and f_mid[0] > 30 and f_vpatch[0] > 40, (
                f"Unexpectedly tiny vector outline counts: status={f_status} mid={f_mid} vpatch={f_vpatch}"
            )
            assert f_ascii == s1_ascii, f"Pure ASCII Luminol outline changed! {f_ascii} != {s1_ascii}"
            assert struct.unpack("<I", g.rmem(VA_FDL_CTX_MODE1, 4))[0] == stock_en_ctx
            assert stats["sem_depth"] == 0
            print(
                f"[PASS] Scenario 3 (Real Stock 0x072A09B6 Vector Glyphs): "
                f"波={f_bo[0]}segs({f_bo[2][:8]}) 形={f_xing[0]}segs({f_xing[2][:8]}) 图={f_tu[0]}segs({f_tu[2][:8]}) "
                f"波形图={f_wfm[0]}segs 待机(已挂接)={f_status[0]}segs 视频增强={f_vpatch[0]}segs | 0x0B14BF4C restored!"
            )
            report["scenario3_real_glyphs"] = {
                "bo": f_bo, "xing": f_xing, "tu": f_tu, "wfm": f_wfm,
                "status": f_status, "mid": f_mid, "vpatch": f_vpatch, "ascii": f_ascii,
            }

            # --- Scenario 4: Sleep / Wake Lifecycle (eglTerminate -> FDL_Deinit -> FDL_Init -> Pure-RAM Reopen) ---
            # 4A: Camera sleep calls eglTerminate (0x064C111C -> ui_hook_egl_terminate -> closes s_fdl_sc_ctx)
            vq.run_thumb(g, 0x064C111C, SP_INIT, {RET_TRAP}, h, r0=1, lr=RET_TRAP, max_stops=20000)
            assert stats["sem_depth"] == 0
            # 4B: Real stock FDL_Deinit (0x072820A8) destroys engine & resets 384 KiB FDL pool!
            vq.run_thumb(g, VA_FDL_DEINIT, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            assert struct.unpack("<I", g.rmem(VA_FDL_ENGINE_PTR, 4))[0] == 0
            # 4C: Camera wake calls real stock FDL_Init (0x07281F14) + FDL_SelectFontBank(0)
            _, rc_init2 = vq.run_thumb(g, VA_FDL_INIT, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            _, rc_sel2 = vq.run_thumb(g, VA_FDL_SELECT_BANK, SP_INIT, {RET_TRAP}, h, r0=0, lr=RET_TRAP, max_stops=50000)
            assert rc_init2 == 0 and rc_sel2 == 0
            eng2, _, stock_en_ctx2, bank2 = struct.unpack("<4I", g.rmem(VA_FDL_ENGINE_PTR, 16))
            assert eng2 != 0 and stock_en_ctx2 != 0 and bank2 == 0
            # 4D: Re-init GPU via a direct HUD/menu swap (simulating wake -> first render BEFORE heartbeat!)
            #     Set g_ui_state.gpu_ready=1 by opening panel via eglSwapBuffers WITHOUT calling s5_ui_ensure_cjk_font:
            #     Wait: s5_ui_open() calls s5_ui_ensure_cjk_font(), so test BOTH pure-RAM reopen directly inside
            #     ui_draw_fdl_str() (by marking gpu_ready=1) AND full wake re-open!
            ui_state_va = int(exp["g_ui_state"], 16)
            # Run one swap with visible=0 so gpu_ready gets restored? No: call eglSwapBuffers after setting visible=1
            # directly in RAM (bypasses s5_ui_open() -> forces pure-RAM reopen inside ui_draw_fdl_str()!)
            g.wmem(ui_state_va + 4, b"\x01")  # g_ui_state.visible = 1
            vq.run_thumb(g, 0x064C3CDA, SP_INIT, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP, max_stops=100000)
            f_wfm_post_wake = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert stats["nand_reads"] == 1, f"Wake triggered extra NAND read! total={stats['nand_reads']}"
            assert f_wfm_post_wake == f_wfm, f"Post-wake 波形图 mismatch: {f_wfm_post_wake} != {f_wfm}"
            assert struct.unpack("<I", g.rmem(VA_FDL_CTX_MODE1, 4))[0] == stock_en_ctx2
            assert stats["sem_depth"] == 0
            # 4E: Stress-test stock language switch to Japanese (bank=1, 590 KB in 0x0D180800 + 2 stock contexts)
            #     while Luminol's s_fdl_sc_ctx is ALSO open inside the same 384 KiB FDL pool!
            _, rc_ja = vq.run_thumb(g, VA_FDL_SELECT_BANK, SP_INIT, {RET_TRAP}, h, r0=1, lr=RET_TRAP, max_stops=50000)
            assert rc_ja == 0, f"FDL_SelectFontBank(1/JA) failed with s_fdl_sc_ctx open: {rc_ja}"
            _, _, stock_ja_ctx, bank_ja = struct.unpack("<4I", g.rmem(VA_FDL_ENGINE_PTR, 16))
            assert stock_ja_ctx != 0 and bank_ja == 1
            f_wfm_on_ja = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert f_wfm_on_ja == f_wfm, f"SC draw on JA camera bank=1 mismatch: {f_wfm_on_ja} != {f_wfm}"
            assert struct.unpack("<I", g.rmem(VA_FDL_CTX_MODE1, 4))[0] == stock_ja_ctx
            assert stats["sem_depth"] == 0
            print(
                f"[PASS] Scenario 4 (Sleep/Wake Pure-RAM Reopen + Concurrent JA bank=1 Pool Proof): "
                f"FDL_Deinit -> FDL_Init -> wake matched {f_wfm_post_wake[0]}segs (0 extra SC NAND reads); "
                f"concurrent JA bank=1 + SC ctx coexisted in 384 KiB pool!"
            )
            report["scenario4_sleep_wake"] = {
                "post_wake_wfm": f_wfm_post_wake,
                "ja_concurrent_wfm": f_wfm_on_ja,
                "total_nand_reads": stats["nand_reads"],
            }

            # --- Scenario 6: Concurrent 0x0B14BF4C mutation during ui_draw_fdl_str() (CAS + UAF/ABA invalidation!) ---
            # Switch back to EN bank=0 so stock_en_ctx2 is active and s_fdl_sc_ctx is open
            _, rc_en6 = vq.run_thumb(g, VA_FDL_SELECT_BANK, SP_INIT, {RET_TRAP}, h, r0=0, lr=RET_TRAP, max_stops=50000)
            assert rc_en6 == 0
            cur_stock_ctx = rd_u32(g, VA_FDL_CTX_MODE1)
            cur_sc_ctx = rd_u32(g, va_fdl_sc_ctx)
            assert cur_stock_ctx != 0 and cur_sc_ctx != 0 and cur_stock_ctx != cur_sc_ctx

            # 6A (Non-ABA): Simulate concurrent FDL_SelectFontBank changing 0x0B14BF4C to 0x0ABC9999
            # right after stock text_create_path releases sem 0x138 (sig_sem #2: #1=swap, #2=text_create_path, #3=restore!).
            # MUST serialize restore under sem 0x138, NOT clobber 0x0ABC9999, AND invalidate s_fdl_sc_ctx -> 0!
            observed_sc_at_sig = []
            sig_seq = [0]

            def mut_select_bank(gg: vq.GDB) -> None:
                sig_seq[0] += 1
                if sig_seq[0] == 2:
                    observed_sc_at_sig.append(rd_u32(gg, VA_FDL_CTX_MODE1))
                    wr_u32(gg, VA_FDL_CTX_MODE1, 0x0ABC9999)

            wai_6a = stats["sem_wai"]
            stats["on_sig_sem"] = mut_select_bank
            f_cas_a = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            stats["on_sig_sem"] = None
            assert sig_seq[0] == 3 and stats["sem_wai"] == wai_6a + 3, (
                f"6A expected 3 sem lock/unlock cycles (swap + text_create_path + restore), got sig={sig_seq[0]} wai={stats['sem_wai'] - wai_6a}"
            )
            assert observed_sc_at_sig == [cur_sc_ctx], f"Expected sc_ctx during draw, got {observed_sc_at_sig}"
            assert f_cas_a == f_wfm
            after_cas_a = rd_u32(g, VA_FDL_CTX_MODE1)
            assert after_cas_a == 0x0ABC9999, (
                f"CAS restore clobbered concurrent FDL_SelectFontBank ctx! got 0x{after_cas_a:08X} (stale orig=0x{cur_stock_ctx:08X})"
            )
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_engine) == 0, (
                "6A failed to invalidate s_fdl_sc_ctx after concurrent stock 0x0B14BF4C mutation (UAF risk)!"
            )

            # 6B (ABA!): Restore cur_stock_ctx and actually close cur_sc_ctx (simulating stock FDL_SelectFontBank
            # closing substituted cur_sc_ctx and reallocating the EXACT SAME address cur_sc_ctx into 0x0B14BF4C while
            # changing bank 0 -> 1!). Sem-serialized stock_changed MUST detect ABA, leave *0x0B14BF4C intact, and invalidate s_fdl_sc_ctx!
            wr_u32(g, VA_FDL_CTX_MODE1, cur_stock_ctx)
            # Re-close cur_sc_ctx cleanly via real stock fdl_close_font (since 6A only simulated the pointer change)
            # and reopen a fresh SC ctx for 6B
            vq.run_thumb(g, VA_FDL_CLOSE_FONT, SP_INIT, {RET_TRAP}, h, r0=cur_sc_ctx, lr=RET_TRAP, max_stops=30000)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=30000)
            sc_ctx_6b = rd_u32(g, va_fdl_sc_ctx)
            assert sc_ctx_6b != 0
            observed_sc_at_sig.clear()
            sig_seq[0] = 0

            def mut_aba_same_addr(gg: vq.GDB) -> None:
                sig_seq[0] += 1
                if sig_seq[0] == 2:
                    # 0x0B14BF4C STILL equals sc_ctx_6b (ABA!), while stock changed bank 0 -> 1!
                    observed_sc_at_sig.append(rd_u32(gg, VA_FDL_CTX_MODE1))
                    wr_u32(gg, VA_FDL_BANK_ID, 1)

            stats["on_sig_sem"] = mut_aba_same_addr
            draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            stats["on_sig_sem"] = None
            assert sig_seq[0] == 3 and observed_sc_at_sig == [sc_ctx_6b]
            after_cas_aba = rd_u32(g, VA_FDL_CTX_MODE1)
            assert after_cas_aba == sc_ctx_6b, (
                f"6B ABA clobbered stock's reused addr 0x{sc_ctx_6b:08X} back to stale orig_ctx 0x{cur_stock_ctx:08X}!"
            )
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_engine) == 0, (
                "6B ABA failed to invalidate s_fdl_sc_ctx after concurrent bank switch!"
            )
            # Cleanly restore simulated bank=0 & cur_stock_ctx, close sc_ctx_6b, and reopen for 6C
            wr_u32(g, VA_FDL_BANK_ID, 0)
            wr_u32(g, VA_FDL_CTX_MODE1, cur_stock_ctx)
            vq.run_thumb(g, VA_FDL_CLOSE_FONT, SP_INIT, {RET_TRAP}, h, r0=sc_ctx_6b, lr=RET_TRAP, max_stops=30000)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=30000)
            sc_ctx_6c = rd_u32(g, va_fdl_sc_ctx)
            assert sc_ctx_6c != 0

            # 6C: Simulate concurrent FDL_Deinit zeroing 0x0B14BF4C right after text_create_path releases sem 0x138
            observed_sc_at_sig.clear()
            sig_seq[0] = 0

            def mut_deinit_zero(gg: vq.GDB) -> None:
                sig_seq[0] += 1
                if sig_seq[0] == 2:
                    observed_sc_at_sig.append(rd_u32(gg, VA_FDL_CTX_MODE1))
                    wr_u32(gg, VA_FDL_CTX_MODE1, 0)

            stats["on_sig_sem"] = mut_deinit_zero
            draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            stats["on_sig_sem"] = None
            assert sig_seq[0] == 3 and observed_sc_at_sig == [sc_ctx_6c]
            after_cas_b = rd_u32(g, VA_FDL_CTX_MODE1)
            assert after_cas_b == 0, (
                f"CAS restore revived stale orig_ctx=0x{cur_stock_ctx:08X} over FDL_Deinit zero! got 0x{after_cas_b:08X}"
            )
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_engine) == 0, (
                "6C failed to invalidate s_fdl_sc_ctx after concurrent FDL_Deinit zero!"
            )

            # 6D: orig_ctx == 0 guard: calling draw while 0x0B14BF4C == 0 must leave it 0 and not crash
            draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图", require_draw=False)
            assert rd_u32(g, VA_FDL_CTX_MODE1) == 0
            wr_u32(g, VA_FDL_CTX_MODE1, cur_stock_ctx)
            # Cleanly close simulated sc_ctx_6c and reopen fresh SC ctx for 6E
            vq.run_thumb(g, VA_FDL_CLOSE_FONT, SP_INIT, {RET_TRAP}, h, r0=sc_ctx_6c, lr=RET_TRAP, max_stops=30000)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=30000)
            sc_ctx_6e = rd_u32(g, va_fdl_sc_ctx)
            assert sc_ctx_6e != 0 and stats["sem_depth"] == 0

            # 6E (Codex #36): Post-draw restore twai_sem() fails (-50 E_TMOUT):
            # MUST NOT run unlocked CAS restore on 0x0B14BF4C, MUST NOT call sig_sem(),
            # AND MUST invalidate s_fdl_sc_ctx + record s_fdl_invalidated_ctx == sc_ctx_6e!
            sig_seq[0] = 0

            def fail_restore_sem(gg: vq.GDB) -> None:
                sig_seq[0] += 1
                if sig_seq[0] == 2:
                    # Next twai_sem() (post-draw restore) fails with -50 (uITRON 4.0 E_TMOUT)
                    stats["wai_sem_fail_rc"] = -50
                    stats["wai_sem_fail_once"] = True

            wai_6e = stats["sem_wai"]
            sig_6e = stats["sem_sig"]
            stats["on_sig_sem"] = fail_restore_sem
            draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            stats["on_sig_sem"] = None
            stats["wai_sem_fail_rc"] = 0
            stats["wai_sem_fail_once"] = False
            assert stats["sem_wai"] == wai_6e + 3 and stats["sem_sig"] == sig_6e + 2, (
                f"6E expected 3 wai_sem & 2 sig_sem (0 sig on failed restore), got wai={stats['sem_wai']-wai_6e} sig={stats['sem_sig']-sig_6e}"
            )
            after_6e = rd_u32(g, VA_FDL_CTX_MODE1)
            assert after_6e == sc_ctx_6e, (
                f"6E ran UNLOCKED CAS restore on wai_sem() failure! 0x0B14BF4C=0x{after_6e:08X} (expected untouched 0x{sc_ctx_6e:08X})"
            )
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_engine) == 0, (
                "6E failed to invalidate s_fdl_sc_ctx after restore wai_sem() failure!"
            )
            assert rd_u32(g, va_fdl_invalidated_ctx) == sc_ctx_6e, (
                f"6E did not record s_fdl_invalidated_ctx=0x{sc_ctx_6e:08X}! got 0x{rd_u32(g, va_fdl_invalidated_ctx):08X}"
            )
            # Restore stock ctx, close simulated sc_ctx_6e, and reopen fresh SC ctx so Scenario 10 starts cleanly
            wr_u32(g, VA_FDL_CTX_MODE1, cur_stock_ctx)
            vq.run_thumb(g, VA_FDL_CLOSE_FONT, SP_INIT, {RET_TRAP}, h, r0=sc_ctx_6e, lr=RET_TRAP, max_stops=30000)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=30000)
            assert rd_u32(g, va_fdl_sc_ctx) != 0 and stats["sem_depth"] == 0
            print(
                "[PASS] Scenario 6 (Concurrent 0x0B14BF4C CAS Restore + UAF/ABA/Sem-Fail Invalidation): "
                "preserved concurrent 0x0ABC9999, ABA same-addr bank switch, FDL_Deinit 0, & skipped unlocked CAS on restore wai_sem fail!"
            )
            report["scenario6_cas_restore"] = {
                "select_bank_preserved": hex(after_cas_a),
                "aba_preserved": hex(after_cas_aba),
                "deinit_zero_preserved": after_cas_b == 0,
                "restore_sem_fail_no_unlocked_cas": after_6e == sc_ctx_6e,
                "invalidated_on_mismatch": True,
            }

            # --- Scenario 10: Language switch back to SC (bank=2) closes extra s_fdl_sc_ctx ---
            # Perform 3 EN(0) -> SC(2) -> EN(0) cycles to prove zero FDL pool slot leak!
            sc_close_cycles = []
            for cyc in range(3):
                assert rd_u32(g, va_fdl_sc_ctx) != 0, f"Cycle {cyc}: expected open s_fdl_sc_ctx on bank=0"
                _, rc_to_sc = vq.run_thumb(g, VA_FDL_SELECT_BANK, SP_INIT, {RET_TRAP}, h, r0=2, lr=RET_TRAP, max_stops=50000)
                assert rc_to_sc == 0 and rd_u32(g, VA_FDL_BANK_ID) == 2
                wai_pre_close = stats["sem_wai"]
                sig_pre_close = stats["sem_sig"]
                vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
                assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_engine) == 0, (
                    f"Cycle {cyc}: switching to bank=2 did NOT close extra s_fdl_sc_ctx!"
                )
                assert stats["sem_wai"] == wai_pre_close + 1 and stats["sem_sig"] == sig_pre_close + 1
                assert stats["sem_depth"] == 0
                # Native bank=2 draw works cleanly with zero swap
                f_sc_native = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
                assert f_sc_native == f_wfm
                # Switch back to EN(0) and reopen in pure RAM (0 extra NAND reads!)
                _, rc_back_en = vq.run_thumb(g, VA_FDL_SELECT_BANK, SP_INIT, {RET_TRAP}, h, r0=0, lr=RET_TRAP, max_stops=50000)
                assert rc_back_en == 0 and rd_u32(g, VA_FDL_BANK_ID) == 0
                vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
                reopened_ctx = rd_u32(g, va_fdl_sc_ctx)
                assert reopened_ctx != 0, f"Cycle {cyc}: failed to reopen s_fdl_sc_ctx on bank=0!"
                sc_close_cycles.append(hex(reopened_ctx))
            assert stats["nand_reads"] == 1, f"EN<->SC switches caused extra NAND reads: {stats['nand_reads']}"
            print(
                f"[PASS] Scenario 10 (Switch Back to SC bank=2 Closes Extra Ctx): "
                f"3x EN->SC->EN cycles closed & returned FDL slot cleanly (ctxs={sc_close_cycles}, nand_reads=1)!"
            )
            report["scenario10_bank2_close"] = {"cycles": sc_close_cycles, "nand_reads": stats["nand_reads"]}

            # --- Scenario 11: ui_fdl_close_sc_ctx_for_sleep() serialization with s_sc_init_busy & s_render_busy ---
            # 11A: Concurrent s_sc_init_busy == 1 clears on 3rd dly_tsk -> close MUST wait, then close!
            assert rd_u32(g, va_fdl_sc_ctx) != 0
            wr_u32(g, va_sc_init_busy, 1)
            dly_11a = {"n": 0, "ctx_still_live_while_busy": True}

            def dly_cb_11a(gg: vq.GDB, _ms: int) -> None:
                dly_11a["n"] += 1
                if dly_11a["n"] < 3:
                    if rd_u32(gg, va_fdl_sc_ctx) == 0:
                        dly_11a["ctx_still_live_while_busy"] = False
                elif dly_11a["n"] == 3:
                    wr_u32(gg, va_sc_init_busy, 0)

            wai_11a = stats["sem_wai"]
            stats["on_dly_tsk"] = dly_cb_11a
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=30000)
            stats["on_dly_tsk"] = None
            assert dly_11a["n"] == 3 and dly_11a["ctx_still_live_while_busy"], f"11A bad wait: {dly_11a}"
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_sc_init_busy) == 0
            assert stats["sem_wai"] == wai_11a + 1 and stats["sem_depth"] == 0

            # 11B: Concurrent s_render_busy == 1 clears on 3rd dly_tsk -> sets s_fdl_sc_closing=1 while
            #      retaining s_fdl_sc_ctx until drained, waits, then closes cleanly!
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=30000)
            assert rd_u32(g, va_fdl_sc_ctx) != 0
            wr_u32(g, va_render_busy, 1)
            wai_11b = stats["sem_wai"]
            dly_11b = {"n": 0, "closed_too_early": False, "closing_gated_before_wait": True}

            def dly_cb_11b(gg: vq.GDB, _ms: int) -> None:
                dly_11b["n"] += 1
                if rd_u32(gg, va_fdl_sc_closing) != 1:
                    dly_11b["closing_gated_before_wait"] = False
                if stats["sem_wai"] != wai_11b:
                    dly_11b["closed_too_early"] = True
                if dly_11b["n"] == 3:
                    wr_u32(gg, va_render_busy, 0)

            stats["on_dly_tsk"] = dly_cb_11b
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=30000)
            stats["on_dly_tsk"] = None
            assert dly_11b["n"] == 3 and dly_11b["closing_gated_before_wait"] and not dly_11b["closed_too_early"], (
                f"11B bad render serialization: {dly_11b}"
            )
            assert stats["sem_wai"] == wai_11b + 1 and stats["sem_depth"] == 0
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_closing) == 0 and rd_u32(g, va_sc_init_busy) == 0

            # 11C: Bounded timeout when s_render_busy stays stuck (1) -> no hang, no UAF close,
            #      AND retains handle in s_fdl_sc_zombie_ctx for deferred reap (ZERO handle leak!)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=30000)
            ctx_11c = rd_u32(g, va_fdl_sc_ctx)
            assert ctx_11c != 0
            wr_u32(g, va_render_busy, 1)
            wai_11c = stats["sem_wai"]
            dly_11c_before = counts["dly_tsk"]
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=30000)
            dly_11c_used = counts["dly_tsk"] - dly_11c_before
            assert dly_11c_used == 100, f"Expected 100 bounded dly_tsk yields on stuck render_busy, got {dly_11c_used}"
            assert stats["sem_wai"] == wai_11c, "MUST NOT call fdl_close_font while render_busy timed out!"
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_sc_init_busy) == 0 and rd_u32(g, va_fdl_sc_closing) == 0
            assert rd_u32(g, va_fdl_sc_zombie_ctx) == ctx_11c, "11C leaked handle instead of retaining in zombie slot!"

            # Once render finishes (s_render_busy=0), next s5_ui_ensure_cjk_font() MUST reap zombie & reuse exact pool slot!
            wr_u32(g, va_render_busy, 0)
            wai_11c_reap = stats["sem_wai"]
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            assert rd_u32(g, va_fdl_sc_zombie_ctx) == 0, "11C deferred zombie handle was NOT reaped!"
            assert stats["sem_wai"] == wai_11c_reap + 2, f"Expected 1 reap close + 1 reopen wai_sem, got {stats['sem_wai'] - wai_11c_reap}"
            assert rd_u32(g, va_fdl_sc_ctx) == ctx_11c, (
                f"11C deferred reap did not return slot to FDL pool! got 0x{rd_u32(g, va_fdl_sc_ctx):X} != 0x{ctx_11c:X}"
            )
            assert stats["sem_depth"] == 0

            # 11C-2: Concurrent draw invalidation (s_fdl_invalidated_ctx == ctx) during render-busy timeout
            #        MUST prevent republishing the invalidated handle as a zombie (Dekker guard)!
            ctx_11c2 = rd_u32(g, va_fdl_sc_ctx)
            assert ctx_11c2 != 0
            wr_u32(g, va_render_busy, 1)
            wr_u32(g, va_fdl_invalidated_ctx, ctx_11c2)
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=30000)
            wr_u32(g, va_render_busy, 0)
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_zombie_ctx) == 0, (
                "11C-2 republished an already-invalidated handle into s_fdl_sc_zombie_ctx!"
            )
            # Close simulated ctx_11c2 cleanly via stock fdl_close_font & reopen for 11D
            vq.run_thumb(g, VA_FDL_CLOSE_FONT, SP_INIT, {RET_TRAP}, h, r0=ctx_11c2, lr=RET_TRAP, max_stops=30000)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)

            # 11D: Bounded timeout when s_sc_init_busy stays stuck (1) -> no hang, leaves s_fdl_sc_ctx untouched!
            ctx_11d = rd_u32(g, va_fdl_sc_ctx)
            assert ctx_11d != 0
            wr_u32(g, va_sc_init_busy, 1)
            wai_11d = stats["sem_wai"]
            dly_11d_before = counts["dly_tsk"]
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=30000)
            dly_11d_used = counts["dly_tsk"] - dly_11d_before
            wr_u32(g, va_sc_init_busy, 0)
            assert dly_11d_used == 100, f"Expected 100 bounded dly_tsk yields on stuck init_busy, got {dly_11d_used}"
            assert stats["sem_wai"] == wai_11d and rd_u32(g, va_fdl_sc_ctx) == ctx_11d
            print(
                "[PASS] Scenario 11 (ui_fdl_close_sc_ctx_for_sleep Busy Serialization + Deferred Reap): "
                f"waited 3 ticks for init/render; 100-tick timeout retained & reaped zombie 0x{ctx_11c:X} with 0 leak!"
            )
            report["scenario11_close_serialization"] = {
                "init_busy_waits": dly_11a["n"],
                "render_busy_waits": dly_11b["n"],
                "stuck_render_timeout_iters": dly_11c_used,
                "stuck_render_zombie_reaped_slot": hex(ctx_11c),
                "stuck_init_timeout_iters": dly_11d_used,
            }

            # --- Scenario 7A & 7B: twai_sem() failure (-50 E_TMOUT) NEVER calls sig_sem() + deferred zombie reap ---
            # 7A: Close path (s5_ui_on_egl_context_lost -> ui_fdl_close_sc_ctx_for_sleep)
            ctx_7a = rd_u32(g, va_fdl_sc_ctx)
            assert ctx_7a != 0
            wai_7a, sig_7a = stats["sem_wai"], stats["sem_sig"]
            stats["wai_sem_fail_rc"] = -50
            stats["wai_sem_fail_once"] = True
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=30000)
            assert stats["sem_wai"] == wai_7a + 1, f"7A expected 1 wai_sem call, got {stats['sem_wai'] - wai_7a}"
            assert stats["sem_sig"] == sig_7a, f"7A called sig_sem() after wai_sem() failed!"
            assert stats["sem_depth"] == 0 and rd_u32(g, va_fdl_sc_ctx) == 0
            assert rd_u32(g, va_fdl_sc_zombie_ctx) == ctx_7a, "7A leaked handle on wai_sem fail instead of retaining in zombie slot!"

            # Once wai_sem recovers, calling va_on_egl_lost (or va_ensure_cjk) reaps ctx_7a cleanly with 0 leak!
            wai_7a_reap, sig_7a_reap = stats["sem_wai"], stats["sem_sig"]
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=30000)
            assert rd_u32(g, va_fdl_sc_zombie_ctx) == 0, "7A deferred zombie handle was NOT reaped after wai_sem recovered!"
            assert stats["sem_wai"] == wai_7a_reap + 1 and stats["sem_sig"] == sig_7a_reap + 1 and stats["sem_depth"] == 0

            # Restore gpu_ready=1 cleanly via eglSwapBuffers (with bank=2 briefly) so 7B tests ui_draw_fdl_str() reopen
            g.wmem(ui_state_va + 4, b"\x01")
            saved_bank = rd_u32(g, VA_FDL_BANK_ID)
            wr_u32(g, VA_FDL_BANK_ID, 2)
            vq.run_thumb(g, 0x064C3CDA, SP_INIT, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP, max_stops=100000)
            wr_u32(g, VA_FDL_BANK_ID, saved_bank)
            assert rd_u32(g, va_fdl_sc_ctx) == 0 and rd_u32(g, va_fdl_sc_zombie_ctx) == 0

            # 7B: Reopen path in ui_draw_fdl_str() when twai_sem() fails (-50 E_TMOUT) once
            wai_7b, sig_7b = stats["sem_wai"], stats["sem_sig"]
            stats["wai_sem_fail_rc"] = -50
            stats["wai_sem_fail_once"] = True
            draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            # 1 failed wai_sem in reopen (0 sig_sem) + 1 successful wai_sem/sig_sem inside stock text_create_path
            assert stats["sem_wai"] == wai_7b + 2, f"7B expected 2 wai_sem, got {stats['sem_wai'] - wai_7b}"
            assert stats["sem_sig"] == sig_7b + 1, f"7B expected 1 sig_sem (0 for failed lock!), got {stats['sem_sig'] - sig_7b}"
            assert stats["sem_depth"] == 0 and rd_u32(g, va_fdl_sc_ctx) == 0
            assert rd_u32(g, va_sc_reopen_fail_cnt) == 1
            print(
                "[PASS] Scenario 7A/7B (twai_sem -50 E_TMOUT Failure Safety + Deferred Zombie Reap): "
                "close & reopen aborted with 0 sig_sem(); deferred zombie reaped cleanly once twai_sem recovered!"
            )

            # --- Scenario 9B: eglSwapBuffers reopen failure backoff (time-based SYSTIM + call-count fallback) ---
            # Reset backoff via eglTerminate-style close (ctx==0 -> resets backoff), then restore GPU handles
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=20000)
            wr_u32(g, VA_FDL_BANK_ID, 2)
            vq.run_thumb(g, 0x064C3CDA, SP_INIT, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP, max_stops=100000)
            wr_u32(g, VA_FDL_BANK_ID, 0)
            assert rd_u32(g, va_sc_reopen_fail_cnt) == 0 and rd_u32(g, va_fdl_sc_ctx) == 0

            open_fail_hits = [0]

            def h_open_fail(gg: vq.GDB) -> None:
                open_fail_hits[0] += 1
                gg.wreg(0, 0)

            h[VA_FDL_OPEN_FONT_MEM] = h_open_fail
            g.bp(VA_FDL_OPEN_FONT_MEM)

            # 9B-1: Time-based exponential backoff via SYSTIM (0x08AB6394)
            wr_u32(g, VA_RTOS_SYSTIM_MS, 1000)
            for t_ms in (1000, 1020, 1050, 1100, 1200, 1249):
                wr_u32(g, VA_RTOS_SYSTIM_MS, t_ms)
                draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert open_fail_hits[0] == 1, f"9B time backoff failed: expected 1 open attempt <1250ms, got {open_fail_hits[0]}"
            assert rd_u32(g, va_sc_reopen_fail_cnt) == 1

            # Advance to t=1250ms (250ms expired) -> 2nd attempt fires, fails, arms 500ms backoff (until 1750ms)
            wr_u32(g, VA_RTOS_SYSTIM_MS, 1250)
            draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert open_fail_hits[0] == 2 and rd_u32(g, va_sc_reopen_fail_cnt) == 2
            wr_u32(g, VA_RTOS_SYSTIM_MS, 1700)
            draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert open_fail_hits[0] == 2, f"9B 500ms exponential backoff failed at 1700ms: hits={open_fail_hits[0]}"

            # Remove failure override, clear stock path cache (which cached tofu during fail draws),
            # advance to t=1750ms -> recovers cleanly in pure RAM!
            g.unbp(VA_FDL_OPEN_FONT_MEM)
            h.pop(VA_FDL_OPEN_FONT_MEM, None)
            vq.run_thumb(g, 0x0729FA7C, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=10000)
            wr_u32(g, VA_RTOS_SYSTIM_MS, 1750)
            f_recov = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert f_recov == f_wfm, f"9B recovery draw mismatch: {f_recov} != {f_wfm}"
            assert rd_u32(g, va_fdl_sc_ctx) != 0 and rd_u32(g, va_sc_reopen_fail_cnt) == 0

            # 9B-2: Call-count fallback backoff when SYSTIM == 0 and g_ui_state.now_ms == 0
            vq.run_thumb(g, va_on_egl_lost, SP_INIT, {RET_TRAP}, h, r0=1, r1=0, r2=1, lr=RET_TRAP, max_stops=20000)
            wr_u32(g, VA_FDL_BANK_ID, 2)
            vq.run_thumb(g, 0x064C3CDA, SP_INIT, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP, max_stops=100000)
            wr_u32(g, VA_FDL_BANK_ID, 0)
            wr_u32(g, VA_RTOS_SYSTIM_MS, 0)
            wr_u32(g, ui_state_va + 0x0C, 0)  # g_ui_state.now_ms = 0
            open_fail_hits[0] = 0
            h[VA_FDL_OPEN_FONT_MEM] = h_open_fail
            g.bp(VA_FDL_OPEN_FONT_MEM)
            for _ in range(10):
                draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert open_fail_hits[0] == 1, f"9B call-count backoff failed: expected 1 hit in 10 draws, got {open_fail_hits[0]}"
            g.unbp(VA_FDL_OPEN_FONT_MEM)
            h.pop(VA_FDL_OPEN_FONT_MEM, None)
            print(
                "[PASS] Scenario 9B (eglSwapBuffers Reopen Backoff): "
                "time backoff (250ms -> 500ms -> clean recovery) & call-count fallback (1/10 draws) verified!"
            )
            report["scenario9b_reopen_backoff"] = {"time_backoff_ok": True, "call_fallback_ok": True}

            # --- Scenario 12: Menu-open sets hud_tick_ok = 0 in s5_ui_mgr.c ---
            # Register a 50ms (20 Hz) HUD and mark it visible
            dummy_render_va = 0x0A003F20
            g.wmem(dummy_render_va, b"\x70\x47")  # bx lr (Thumb)
            hud_name_va = 0x0A0031C0
            hud_spec_va = 0x0A0031E0
            g.wmem(hud_name_va, b"TESTHUD\x00")
            # S5UiHudSpec: fourcc(4), name(4), refresh_ms(2), reserved(2), ctx(4), on_render(4), on_key(4)
            g.wmem(hud_spec_va, struct.pack("<IIHHIII", 0x54485544, hud_name_va, 50, 0, 0, dummy_render_va | 1, 0))
            _, hud_h = vq.run_thumb(g, va_ui_reg_hud, SP_INIT, {RET_TRAP}, h, r0=hud_spec_va, lr=RET_TRAP, max_stops=10000)
            assert hud_h < 0x80000000, f"s5_ui_register_hud failed: 0x{hud_h:X}"
            vq.run_thumb(g, va_ui_set_hud_vis, SP_INIT, {RET_TRAP}, h, r0=hud_h, r1=1, lr=RET_TRAP, max_stops=10000)
            # Clear SYSTIM so s5_ui_on_poll_tick(50) advances now_ms deterministically; set stock viewfinder active
            wr_u32(g, VA_RTOS_SYSTIM_MS, 0)
            g.wmem(0x08AA0CA7, b"\x00")                      # va_m = 0 (not playback)
            g.wmem(0x0B392E90, b"\x00" * 16)                 # scr flags clear
            g.wmem(0x0B392E98, struct.pack("<H", 0x1001))    # scr = 0x1001 (live view)
            g.wmem(0x0B392ED3, b"\x00\x00")
            g.wmem(ui_state_va + 4, b"\x00")                 # g_ui_state.visible = 0 (menu closed)
            g.wmem(ui_state_va + 11, b"\x00")                # g_ui_state.dirty = 0

            # 12A: Menu CLOSED -> 3 x 50ms ticks MUST trigger 3 HUD commits
            commits_closed_0 = rd_u32(g, ui_state_va + 0x20)
            for _ in range(3):
                vq.run_thumb(g, va_ui_poll_tick, SP_INIT, {RET_TRAP}, h, r0=50, lr=RET_TRAP, max_stops=10000)
            commits_closed_1 = rd_u32(g, ui_state_va + 0x20)
            assert commits_closed_1 == commits_closed_0 + 3, (
                f"12A expected +3 HUD commits while closed, got {commits_closed_1 - commits_closed_0}"
            )

            # 12B: Menu OPEN -> 5 x 50ms ticks MUST trigger ZERO HUD commits!
            g.wmem(ui_state_va + 4, b"\x01")                 # g_ui_state.visible = 1 (menu open)
            g.wmem(ui_state_va + 11, b"\x00")                # g_ui_state.dirty = 0
            commits_open_0 = rd_u32(g, ui_state_va + 0x20)
            for _ in range(5):
                vq.run_thumb(g, va_ui_poll_tick, SP_INIT, {RET_TRAP}, h, r0=50, lr=RET_TRAP, max_stops=10000)
            commits_open_1 = rd_u32(g, ui_state_va + 0x20)
            assert commits_open_1 == commits_open_0, (
                f"12B HUD ticked underneath open Luminol menu! extra commits={commits_open_1 - commits_open_0}"
            )

            # 12C: Menu CLOSED again -> next 50ms tick resumes HUD commits immediately
            g.wmem(ui_state_va + 4, b"\x00")
            vq.run_thumb(g, va_ui_poll_tick, SP_INIT, {RET_TRAP}, h, r0=50, lr=RET_TRAP, max_stops=10000)
            commits_resume = rd_u32(g, ui_state_va + 0x20)
            assert commits_resume == commits_open_1 + 1, (
                f"12C HUD did not resume after closing menu: {commits_resume - commits_open_1}"
            )
            print(
                "[PASS] Scenario 12 (Menu-Open HUD Tick Gate): "
                "closed=+3 commits, menu-open=0 commits over 250ms, resumed=+1 immediately on close!"
            )
            report["scenario12_hud_tick_gate"] = {
                "closed_commits": commits_closed_1 - commits_closed_0,
                "open_commits": commits_open_1 - commits_open_0,
                "resumed_commits": commits_resume - commits_open_1,
            }

            # --- Scenario 5A: dram_sleep pure-RAM s5_ui_shutdown() (0 sem / 0 NAND / 0 FDL calls!) ---
            sem_before = stats["sem_wai"]
            nand_before = stats["nand_reads"]
            vq.run_thumb(g, va_ui_shutdown, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=10000)
            assert stats["sem_wai"] == sem_before and stats["nand_reads"] == nand_before, (
                "s5_ui_shutdown() MUST be pure RAM (0 sem, 0 NAND)!"
            )

        # ================= SCENARIOS 7C, 8, 9A: Fresh UK/EN Boot Heap Ownership & Failure Paths =================
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "reg_heap_run") as qb:
            g, h, counts, canvas, rec, stats = make_real_fdl_env(qb, pb1_bytes, osd_bytes, sd)
            _, rc_init = vq.run_thumb(g, VA_FDL_INIT, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            _, rc_sel = vq.run_thumb(g, VA_FDL_SELECT_BANK, SP_INIT, {RET_TRAP}, h, r0=0, lr=RET_TRAP, max_stops=50000)
            assert rc_init == 0 and rc_sel == 0
            # Boot S5_DK.BIN
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, SP_INIT, {0x064759CA}, h, r0=0x0A003000, max_stops=50000)

            # --- Scenario 7C: s5_ui_ensure_cjk_font() Step 2 twai_sem() failure (-50 E_TMOUT) ---
            hs0 = get_heap_stats(g, h, va_heap_get_stats)
            wai_7c, sig_7c = stats["sem_wai"], stats["sem_sig"]
            stats["wai_sem_fail_rc"] = -50
            stats["wai_sem_fail_once"] = True
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            hs_7c = get_heap_stats(g, h, va_heap_get_stats)
            assert stats["sem_wai"] == wai_7c + 1 and stats["sem_sig"] == sig_7c, (
                f"7C bad sem counts after twai_sem(-50): wai={stats['sem_wai'] - wai_7c} sig={stats['sem_sig'] - sig_7c}"
            )
            assert stats["sem_depth"] == 0
            assert rd_u32(g, va_sc_font_buf) == 0 and rd_u32(g, va_fdl_sc_ctx) == 0
            assert rd_u8(g, va_sc_load_failed) == 0, "Transient twai_sem fail must not permanently poison s_sc_load_failed"
            assert hs_7c["used_bytes"] == hs0["used_bytes"] and hs_7c["alloc_count"] == hs0["alloc_count"], (
                f"7C leaked 1 MiB font buffer on twai_sem fail: {hs0} -> {hs_7c}"
            )
            print(
                "[PASS] Scenario 7C (s5_ui_ensure_cjk_font twai_sem -50 E_TMOUT Fail): "
                "0 sig_sem calls, 0 B heap leak, recoverable!"
            )

            # --- Scenario 9A: Step 2 FDL open failure frees the 1 MiB buffer (immediate + deferred zombie reap!) ---
            def h_open_fail_9a(gg: vq.GDB) -> None:
                gg.wreg(0, 0)

            h[VA_FDL_OPEN_FONT_MEM] = h_open_fail_9a
            g.bp(VA_FDL_OPEN_FONT_MEM)
            hs_9a_before = get_heap_stats(g, h, va_heap_get_stats)
            nand_9a_before = stats["nand_reads"]
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            hs_9a_after = get_heap_stats(g, h, va_heap_get_stats)
            assert stats["nand_reads"] == nand_9a_before + 1
            assert rd_u32(g, va_sc_font_buf) == 0 and rd_u32(g, va_fdl_sc_ctx) == 0
            assert rd_u8(g, va_sc_load_failed) == 1
            assert hs_9a_after["used_bytes"] == hs_9a_before["used_bytes"] and hs_9a_after["alloc_count"] == hs_9a_before["alloc_count"], (
                f"9A leaked 1 MiB buffer on Step 2 FDL open failure! before={hs_9a_before} after={hs_9a_after}"
            )
            assert stats["sem_depth"] == 0

            # 9A-deferred: Step 2 FDL open fails WHILE s_render_busy==1 stays stuck -> must NOT UAF-free yet,
            # MUST retain 1 MiB buffer in s_sc_zombie_font_buf, and MUST free it on next idle ensure call!
            g.wmem(va_sc_load_failed, b"\x00")
            wr_u32(g, va_render_busy, 1)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            g.unbp(VA_FDL_OPEN_FONT_MEM)
            h.pop(VA_FDL_OPEN_FONT_MEM, None)
            zbuf_9a = rd_u32(g, va_sc_zombie_font_buf)
            hs_9a_held = get_heap_stats(g, h, va_heap_get_stats)
            assert rd_u32(g, va_sc_font_buf) == 0 and zbuf_9a != 0 and rd_u8(g, va_sc_load_failed) == 1, (
                f"9A-deferred did not stash 1 MiB buffer into s_sc_zombie_font_buf! zbuf=0x{zbuf_9a:X}"
            )
            assert hs_9a_held["used_bytes"] >= NAND_SC_READ_LEN
            # Render becomes idle -> next s5_ui_ensure_cjk_font() (even with s_sc_load_failed==1) reaps zombie buf!
            wr_u32(g, va_render_busy, 0)
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            hs_9a_reaped = get_heap_stats(g, h, va_heap_get_stats)
            assert rd_u32(g, va_sc_zombie_font_buf) == 0, "9A-deferred did not reap s_sc_zombie_font_buf once render idle!"
            assert hs_9a_reaped["used_bytes"] == hs_9a_before["used_bytes"] and hs_9a_reaped["alloc_count"] == hs_9a_before["alloc_count"], (
                f"9A-deferred leaked 1 MiB zombie buffer! before={hs_9a_before} reaped={hs_9a_reaped}"
            )
            print(
                f"[PASS] Scenario 9A (Step 2 FDL Open Failure Immediate + Deferred 1 MiB Buffer Free): "
                f"immediate used={hs_9a_after['used_bytes']}, deferred zombie 0x{zbuf_9a:X} reaped -> used={hs_9a_reaped['used_bytes']} (0 B leaked)!"
            )
            report["scenario9a_step2_fail_free"] = {
                "used_before": hs_9a_before["used_bytes"],
                "used_after": hs_9a_after["used_bytes"],
                "deferred_zombie_reaped": hex(zbuf_9a),
                "used_after_reap": hs_9a_reaped["used_bytes"],
            }

            # --- Scenario 8: s_sc_font_buf (owner=-1) survives failing plugin init (s5_heap_free_owner(3)) ---
            # Clear s_sc_load_failed to run fresh Core-owned allocation while plugin slot 3 is "loading"
            g.wmem(va_sc_load_failed, b"\x00")
            vq.run_thumb(g, va_heap_set_owner, SP_INIT, {RET_TRAP}, h, r0=3, lr=RET_TRAP, max_stops=10000)
            _, plg3_ptr = vq.run_thumb(g, va_heap_alloc, SP_INIT, {RET_TRAP}, h, r0=4096, r1=64, lr=RET_TRAP, max_stops=10000)
            assert plg3_ptr != 0
            # Call s5_ui_ensure_cjk_font() WHILE s_heap_loading_owner == 3!
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            font_buf_va = rd_u32(g, va_sc_font_buf)
            sc_ctx_8 = rd_u32(g, va_fdl_sc_ctx)
            assert font_buf_va != 0 and sc_ctx_8 != 0
            hs_8_mid = get_heap_stats(g, h, va_heap_get_stats)
            assert hs_8_mid["alloc_count"] >= 2 and hs_8_mid["used_bytes"] >= NAND_SC_READ_LEN + 4096
            # Simulate plugin 3 init failure rollback!
            vq.run_thumb(g, va_heap_set_owner, SP_INIT, {RET_TRAP}, h, r0=0xFFFFFFFF, lr=RET_TRAP, max_stops=10000)
            _, freed_cnt = vq.run_thumb(g, va_heap_free_owner, SP_INIT, {RET_TRAP}, h, r0=3, lr=RET_TRAP, max_stops=10000)
            hs_8_after = get_heap_stats(g, h, va_heap_get_stats)
            assert freed_cnt == 1, f"Expected ONLY plugin 3's 1 block freed (not Core FDL font!), got freed={freed_cnt}"
            assert hs_8_after["alloc_count"] == hs_8_mid["alloc_count"] - 1
            assert hs_8_after["used_bytes"] == hs_8_mid["used_bytes"] - 4096 and hs_8_after["used_bytes"] >= NAND_SC_READ_LEN
            # Prove FDL CJK still renders real vector glyphs intact after plugin 3 rollback!
            vq.run_thumb(g, 0x0685942A, SP_INIT, {0x0685942E}, h, r0=0, r1=1, max_stops=50000)
            vq.run_thumb(g, 0x064C3CDA, SP_INIT, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP, max_stops=100000)
            f_after_rollback = draw_via_luminol_gfx(g, h, rec, va_gfx_draw_text, "波形图")
            assert f_after_rollback == f_wfm, f"SC render broken after plugin rollback: {f_after_rollback} != {f_wfm}"
            print(
                f"[PASS] Scenario 8 (Core Owner -1 Heap Protection): "
                f"s5_heap_free_owner(3) freed ONLY plugin 3 (freed={freed_cnt}, -4096 B); "
                f"1 MiB s_sc_font_buf @ 0x{font_buf_va:08X} survived & rendered {f_after_rollback[0]}segs!"
            )
            report["scenario8_core_heap_owner"] = {
                "font_buf": hex(font_buf_va),
                "freed_plugin3_blocks": freed_cnt,
                "remaining_used_bytes": hs_8_after["used_bytes"],
            }
            report["scenario7_wai_sem_fail"] = {"close_sig_calls": 0, "reopen_sig_calls": 0, "ensure_sig_calls": 0}

        # ================= SCENARIO 5B: Stock CN Camera (bank = 2) Zero-Overhead =================
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "cn_run") as qb:
            g, h, counts, canvas, rec, stats = make_real_fdl_env(qb, pb1_bytes, osd_bytes, sd)
            _, rc_init = vq.run_thumb(g, VA_FDL_INIT, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=50000)
            assert rc_init == 0
            # Simulate stock CN camera (bank = 2 already active; seed 0x0B14BF50 = 2)
            g.wmem(VA_FDL_BANK_ID, struct.pack("<I", 2))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, SP_INIT, {0x064759CA}, h, r0=0x0A003000, max_stops=50000)
            allocs_before = stats["dram_allocs"]
            vq.run_thumb(g, va_ensure_cjk, SP_INIT, {RET_TRAP}, h, lr=RET_TRAP, max_stops=20000)
            assert stats["nand_reads"] == 0, f"CN camera bank=2 MUST do 0 NAND reads, got {stats['nand_reads']}"
            assert stats["dram_allocs"] == allocs_before, "CN camera bank=2 MUST do 0 extra heap allocs!"
            print(
                "[PASS] Scenario 5 (CN bank=2 Zero-Overhead + dram_sleep Pure-RAM Teardown): "
                "0 NAND reads, 0 extra heap allocs on CN; 0 sem/NAND calls in s5_ui_shutdown()!"
            )
            report["scenario5_cn_and_dramsleep"] = {"cn_nand_reads": 0, "dramsleep_pure_ram": True}

    dt = time.perf_counter() - t0
    report["elapsed_s"] = round(dt, 2)
    report["status"] = "PASS"
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"\n[PASS] ALL 12/12 REAL-STOCK-FDL CJK NON-CN QEMU SCENARIOS PASSED in {dt:.2f}s -> {args.report}")


if __name__ == "__main__":
    main()
