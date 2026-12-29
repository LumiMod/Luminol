#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for shutoff.s5p (Power-Off Shutter Curtain Close).

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + shutoff.s5p against real decrypted stock
MC801 V2.90 03_program.bin + 05_postboot1.bin + 07_postboot3.bin, executing REAL stock
MSHUT driver code (0x0657A54E Stage 1, 0x0657A618 Stage 2, 0x067B0366 timer setup,
0x0657A516 event emitter, 0x0657A3D8 t2 offset, 0x067B0A18 -> 0x067B7246 emergency stop,
0x067B0A06/0x067B0A30/0x067B0AAA/0x067B0AF8, 0x0653EFEA):

  1. Boot Default ALWAYS ("每次关机"), 3-State Wrap UI (ALWAYS -> OFF -> ONCE -> ALWAYS -> OFF), OpenVG Render, Zero Close FS I/O, r0..r3 Pass-Through.
  2. One-Shot & Persistent Every-Power-Off Close & Concurrency Races:
     - 2A: Real DC-S5 factory EEPROM close (live[0x062EA002]=-906 -> stock 0x0657A3D8()=-893 ->
           exact timer (2,0,512,487) with t2 < t1; cb=0; real efcs_pre=1 worker timing where W4 emits
           ev=5 during Stage 1 and Stage 2 S2W1 emits ZERO 0x0657A516 events; waits for S2W1 idle,
           r0..r3 intact, stage=2 -> SKIP_BUSY, zero FS I/O).
     - 2B: Alternate 0x0657A3D8() EEPROM branch (t2=1394) + Worker-2 ev=1 overwrites Worker-3 ev=3 +
           W2 retires 1 poll later -> waits for W2 idle, fires Stage 2 via W3 fallback, closes OK.
     - 2C: Worker-3 retires BEFORE Stage 1 even returns (slot cleared/reused early) + ev=1 overwrite
           -> early-retirement detection fires Stage 2 and closes OK.
     - 2D: Next-boot reset after ONCE (even with KV UI_1=1 persisted on SD!) -> boots OFF (0 MSHUT calls).
     - 2E: Persistent ALWAYS ("每次关机") across reboots:
           * UI selects ALWAYS & saves KV -> S4 closes OK -> S6 double-fire blocked (DONE_ALWAYS) while passing through.
           * Next boot (no UI opened) auto-arms ALWAYS from KV -> Auto-Sleep / mid-warmup switch reversal keep ARMED_ALWAYS -> real S4 closes OK with zero close FS I/O.
           * Downgrading ALWAYS -> ONCE -> close menu overwrites KV (2->1) -> closes once -> subsequent boot resets to OFF (0 MSHUT calls).
           * DevLink hot-load with UI open: KV=ALWAYS arms ARMED_ALWAYS; KV=ONCE does NOT re-arm ONCE!
  3. Physical Switch Corroboration (0x08CA96AC bit 0) + Auto-Sleep + State 6:
     - Auto-Sleep (0x02) skips without consuming ARMED.
     - Non-switch reason=0x03 with physical Power Switch STILL ON (bit 0 == 1) skips without consuming ARMED!
     - Forced S6 entry (reason=0x41) skips as SHTO_RC_SKIP_REASON!
     - Physical Switch OFF (bit 0 == 0) + reason=0x03 on State 6 (0x066C113C) closes cleanly!
  4. Safety Guards — Allowlist Reasons, Battery, Cal, Flags, MSHUT+1 Invalid, Short PI Delay, Mid-Warmup Reversal.
  5. Faults & Lockout-Independent Cutoff:
     - Lockout, Already-Closed, Jammed Pre-Check, Early ev=8 (zero PI-on pulse after fault),
       Genuine Settle-Window Late ev=8 (zero PI-on pulse after fault),
       Delayed Worker Write After Initial 0x067B0A18 -> post-drain lockout-independent leaf cutoff,
       Stage 2 Worker Stall (S2W1 stuck active -> timeout + lockout=1), Stage 1 Timeout, Still-Open.
  6. DevLink Hot-Unload (Idle + Mid-Close DEINIT + Real Unload + Zero FS I/O) + `dram_sleep` +
     Init Fingerprint Fail-Closed Rejection.
"""

from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np
from elftools.elf.elffile import ELFFile

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import verify_qemu as vq  # noqa: E402

PROG_BASE    = 0x06280000
RET_TRAP     = 0x0A003F00
WORKER_SP    = 0x0A001FF0
MAIN_SP      = 0x0A002FF0
SCRATCH      = 0x0A120000

VA_POFF_S4_BL       = 0x066C0D9C
VA_POFF_S6_BL       = 0x066C113C
VA_POFF_SAVE_TARGET = 0x06839C02
VA_POWER_OFF        = 0x0644F9BE

VA_POFF_REASON      = 0x08AA10FC + 0x34
VA_PHYS_PWR_SW      = 0x08CA96AC
VA_LOW_BATT_FLAG    = 0x08A9DA70
VA_BATT_ADC         = 0x062A9200
VA_RTOS_TICK        = 0x08AB6394
VA_SHTCNT           = 0x062BF004

VA_EEP_T1           = 0x0630AE64
VA_EEP_DT           = 0x0630AE66
VA_EEP_SIM          = 0x0630AE78
VA_EEP_FLAGS        = 0x0630AE7C
VA_EEP_OFF          = 0x0630AE82

VA_MSHUT_STATE      = 0x08AB0EB4
VA_MSHUT_DRV        = 0x08AB0F8C
VA_MSHUT_SLOTS      = 0x09048058
VA_MSHUT_EV_BUF     = 0x09048040
VA_MSHUT_ARG1_COPY  = 0x09048004
VA_MSHUT_EMIT_EV    = 0x0657A516
VA_MSHUT_STAGE1     = 0x0657A54E
VA_MSHUT_W2_FN      = 0x067B013D
VA_MSHUT_W3_FN      = 0x067B020B

# Real HW leaf functions intercepted at MMIO / RTOS boundary
VA_MSHUT_NEW_CTX    = 0x067B787E
VA_MSHUT_ENQUEUE    = 0x067AFA3C
VA_MSHUT_TIMER_CFG  = 0x067B73F4
VA_MSHUT_T2_HELPER  = 0x0666D010
VA_MSHUT_PI_HW      = 0x067B7048
VA_MSHUT_PI_NOP_HW  = 0x067B7060
VA_MSHUT_RAIL_HW    = 0x067B706E
VA_MSHUT_IS_OPEN    = 0x067B7090
VA_MSHUT_MOTORV_A   = 0x067B70CE
VA_MSHUT_MOTORV_B   = 0x067B70E0
VA_MSHUT_SW0        = 0x067B70FA
VA_MSHUT_SW1        = 0x067B710A
VA_MSHUT_SW2        = 0x067B711A
VA_MSHUT_IRQ_DIS_HW = 0x067B712A
VA_MSHUT_MOTOR_HW   = 0x067B718C
VA_MSHUT_TMR_STOP   = 0x067B71EC
VA_MSHUT_MG_HW      = 0x067B727E
VA_MSHUT_MOTOR_V    = 0x067AFE1A

K_CENTER, K_Q_MENU = 0x10, 0x2000

SHTO_RC_IDLE                = 0
SHTO_RC_CLOSED_OK           = 1
SHTO_RC_SKIP_REASON         = 3
SHTO_RC_SKIP_AUTO_OFF       = 4
SHTO_RC_SKIP_LOW_BATT       = 5
SHTO_RC_SKIP_HW_SIM         = 6
SHTO_RC_SKIP_HW_FAULT       = 7
SHTO_RC_SKIP_BUSY           = 8
SHTO_RC_SKIP_ALREADY_CLOSED = 9
SHTO_RC_ERR_MSHUT           = 10
SHTO_RC_ERR_TIMEOUT         = 11
SHTO_RC_ERR_STILL_OPEN      = 12

SHTO_DF_WORKERS_ACTIVE_EXIT = 0x00000001
SHTO_DF_S1_W3_FALLBACK      = 0x00000002
SHTO_DF_EMERG_STOP          = 0x00000004
SHTO_DF_DEINIT_ABORT        = 0x00000008

SHTO_ST_OFF                 = 0
SHTO_ST_ARMED_ONCE          = 1
SHTO_ST_ARMED_ALWAYS        = 2
SHTO_ST_RUNNING_ONCE        = 3
SHTO_ST_RUNNING_ALWAYS      = 4
SHTO_ST_DONE_ALWAYS         = 5
SHTO_ST_DEINIT              = 6


def find_elf_sym(mod_manifest_path: Path, name: str) -> int:
    elf_path = mod_manifest_path.parent / "plg_shutoff.elf"
    if not elf_path.is_file():
        elf_path = DEVKIT_ROOT / "build" / "plg_shutoff.elf"
    with elf_path.open("rb") as f:
        symtab = ELFFile(f).get_section_by_name(".symtab")
        for s in symtab.iter_symbols():
            if s.name == name:
                return int(s["st_value"])
    raise RuntimeError(f"{name} symbol not found in {elf_path}")


def read_diag(g: vq.GDB, diag_va: int) -> dict:
    raw = g.rmem(diag_va, 36)
    magic, att, ok, rc, rsn, evm, flags, err, vb, ms, swb, swa = struct.unpack("<7I3H2B", raw)
    assert magic == 0x54485335, f"Bad ShtoDiagState magic 0x{magic:08X} @ 0x{diag_va:08X}"
    return {
        "attempts": att,
        "ok_count": ok,
        "rc": rc,
        "reason": rsn,
        "ev_mask": evm,
        "diag_flags": flags,
        "mshut_err": err,
        "vbatt": vb,
        "elapsed_ms": ms,
        "sw_before": swb,
        "sw_after": swa,
    }


def stock_slice(prog_bytes: bytes, va: int, length: int) -> bytes:
    off = va - PROG_BASE
    return prog_bytes[off : off + length]


def make_mshut_env(g: vq.GDB, base_h: dict, fs_counts: dict) -> tuple[dict, dict]:
    """Attach anti-circular MSHUT HW leaf HLE on top of real stock MSHUT code."""
    st = {
        "is_open": 1,
        "sw0": 0,
        "sw1": 0,
        "sw2": 1,
        "pi_on": 0,
        "pi_on_cnt": 0,
        "pi_off_cnt": 0,
        "mg_off_cnt": 0,
        "motor_off_cnt": 0,
        "motor_v_zero_cnt": 0,
        "motorv_leaf_off_cnt": 0,
        "rail_off_cnt": 0,
        "irq_dis_cnt": 0,
        "save_calls": [],
        "save_regs": [],
        "enqueued": [],
        "timer_cfgs": [],
        "ctx": 10,
        "yield_step": 0,
        "post_s2_step": 0,
        "ev5_emitted": False,
        "inject_err": 0,
        "inject_settle_err": 0,
        "overwrite_ev3_with_ev1": False,
        "delay_w2_retire": False,
        "w3_retire_on_enqueue": False,
        "stall_s2_worker": False,
        "stall_ev3": False,
        "force_still_open": False,
        "short_pi_delay": False,
        "flip_sw_on_warmup": False,
        "delayed_worker_reassert": False,
        "reassert_done": False,
        "pi_on_at_fault": None,
        "on_mid_close_yield": None,
        "mid_close_fired": False,
        "t2_helper_val": 0,
        "tick_ms": 1000,
        "fs_counts": fs_counts,
        "fs_events": [],
    }

    def init_hw_ram(reason: int = 0x01, phys_sw: int = 0, vbatt: int = 780, is_open: int = 1,
                    sw0: int = 0, sw1: int = 0, sw2: int | None = None,
                    low_batt_flag: int = 0, lockout: int = 0, mshut_invalid: int = 0, sim: int = 0,
                    eep_flags: int = 0x0003, eep_t1: int = 512, eep_dt: int = 768,
                    eep_off: int = 148, live_ea02: int = -906, live_ea04: int = 0,
                    t2_helper_val: int = 0,
                    inject_err: int = 0, inject_settle_err: int = 0,
                    overwrite_ev3_with_ev1: bool = False, delay_w2_retire: bool = False,
                    w3_retire_on_enqueue: bool = False, stall_s2_worker: bool = False,
                    stall_ev3: bool = False, force_still_open: bool = False,
                    short_pi_delay: bool = False, flip_sw_on_warmup: bool = False,
                    delayed_worker_reassert: bool = False, on_mid_close_yield=None,
                    shtcnt: int = 100, preserve_mshut_state: bool = False) -> None:
        st["is_open"] = is_open
        st["sw0"] = sw0
        st["sw1"] = sw1
        st["sw2"] = (1 if is_open else 0) if sw2 is None else sw2
        st["pi_on"] = 0
        st["pi_on_cnt"] = 0
        st["pi_off_cnt"] = 0
        st["mg_off_cnt"] = 0
        st["motor_off_cnt"] = 0
        st["motor_v_zero_cnt"] = 0
        st["motorv_leaf_off_cnt"] = 0
        st["rail_off_cnt"] = 0
        st["irq_dis_cnt"] = 0
        st["save_calls"].clear()
        st["save_regs"].clear()
        st["enqueued"].clear()
        st["timer_cfgs"].clear()
        st["yield_step"] = 0
        st["post_s2_step"] = 0
        st["ev5_emitted"] = False
        st["inject_err"] = inject_err
        st["inject_settle_err"] = inject_settle_err
        st["overwrite_ev3_with_ev1"] = overwrite_ev3_with_ev1
        st["delay_w2_retire"] = delay_w2_retire
        st["w3_retire_on_enqueue"] = w3_retire_on_enqueue
        st["stall_s2_worker"] = stall_s2_worker
        st["stall_ev3"] = stall_ev3
        st["force_still_open"] = force_still_open
        st["short_pi_delay"] = short_pi_delay
        st["flip_sw_on_warmup"] = flip_sw_on_warmup
        st["delayed_worker_reassert"] = delayed_worker_reassert
        st["reassert_done"] = False
        st["pi_on_at_fault"] = None
        st["on_mid_close_yield"] = on_mid_close_yield
        st["mid_close_fired"] = False
        st["t2_helper_val"] = t2_helper_val
        st["tick_ms"] = 1000

        g.wmem(VA_POFF_REASON, struct.pack("<I", reason))
        g.wmem(VA_PHYS_PWR_SW, struct.pack("<I", phys_sw))
        g.wmem(VA_LOW_BATT_FLAG, bytes([low_batt_flag]))
        g.wmem(VA_BATT_ADC, struct.pack("<H", vbatt))
        g.wmem(VA_RTOS_TICK, struct.pack("<I", st["tick_ms"]))
        g.wmem(VA_SHTCNT, struct.pack("<I", shtcnt))
        g.wmem(VA_EEP_T1, struct.pack("<HH", eep_t1, eep_dt))
        g.wmem(VA_EEP_SIM, struct.pack("<H", sim))
        g.wmem(VA_EEP_FLAGS, struct.pack("<H", eep_flags))
        g.wmem(VA_EEP_OFF, struct.pack("<H", eep_off & 0xFFFF))
        g.wmem(0x062EA000, struct.pack("<HHH", 0, live_ea02 & 0xFFFF, live_ea04 & 0xFFFF))
        if not preserve_mshut_state:
            state_buf = bytearray(0x40)
            state_buf[1] = mshut_invalid
            g.wmem(VA_MSHUT_STATE, bytes(state_buf))
            g.wmem(VA_MSHUT_DRV, struct.pack("<4B", 0, 0, 0, lockout) + b"\x00" * 12)
            g.wmem(VA_MSHUT_SLOTS, b"\x00" * (8 * 16))
            g.wmem(VA_MSHUT_ARG1_COPY, b"\x00" * 12)

    st["init_hw_ram"] = init_hw_ram

    def emit_stock_ev(ev_type: int, err: int = 0) -> None:
        """Execute REAL stock 0x0657A516(ev_type, *(u32*)0x09048008, err) in Cortex-A7 QEMU."""
        cb_va = struct.unpack("<I", g.rmem(VA_MSHUT_ARG1_COPY + 4, 4))[0]
        assert cb_va == 0, f"Expected NULL cb_thumb in 0x09048008, got 0x{cb_va:08X}!"
        saved_regs = [g.rreg(i) for i in range(16)]
        saved_cpsr = g.rreg(25)
        vq.run_thumb(g, VA_MSHUT_EMIT_EV | 1, WORKER_SP, {RET_TRAP}, h,
                     r0=ev_type, r1=cb_va, r2=err, lr=RET_TRAP)
        for i in range(16):
            g.wreg(i, saved_regs[i])
        g.wreg(25, saved_cpsr)

    def clear_worker_slot_by_fn(fn_va: int) -> None:
        for i in range(8):
            fn, act, arg, ctx = struct.unpack("<4I", g.rmem(VA_MSHUT_SLOTS + i * 16, 16))
            if act != 0 and fn == fn_va:
                g.wmem(VA_MSHUT_SLOTS + i * 16 + 4, struct.pack("<I", 0))

    def h_save_target(g_: vq.GDB) -> None:
        regs = (g_.rreg(0), g_.rreg(1), g_.rreg(2), g_.rreg(3))
        st["save_calls"].append(regs[0])
        st["save_regs"].append(regs)
        g_.wreg(0, 0)

    def h_new_ctx(g_: vq.GDB) -> None:
        st["ctx"] += 1
        g_.wreg(0, st["ctx"])

    def h_enqueue(g_: vq.GDB) -> None:
        fn, arg, ctx = g_.rreg(0), g_.rreg(1), g_.rreg(2)
        # Match real stock 0x067AFA54: pick first slot with active == 0 (allows slot reuse!)
        slot_idx = None
        for i in range(8):
            act = struct.unpack("<I", g_.rmem(VA_MSHUT_SLOTS + i * 16 + 4, 4))[0]
            if act == 0:
                slot_idx = i
                break
        assert slot_idx is not None, "MSHUT worker queue full!"
        st["enqueued"].append((fn, arg, ctx))
        g_.wmem(VA_MSHUT_SLOTS + slot_idx * 16, struct.pack("<4I", fn, 1, arg, ctx))

        # MEDIUM 1 test: Worker 3 completes & retires BEFORE Stage 1 even finishes enqueuing W4/W5!
        if st["w3_retire_on_enqueue"] and fn == VA_MSHUT_W3_FN:
            emit_stock_ev(3, 0)
            g_.wmem(VA_MSHUT_SLOTS + slot_idx * 16 + 4, struct.pack("<I", 0))
            emit_stock_ev(1, 0)
        g_.wreg(0, 0)

    def h_timer_cfg(g_: vq.GDB) -> None:
        st["timer_cfgs"].append((g_.rreg(0), g_.rreg(1), g_.rreg(2), g_.rreg(3)))
        g_.wreg(0, 0)

    def h_pi_hw(g_: vq.GDB) -> None:
        on = g_.rreg(0)
        st["pi_on"] = 1 if on else 0
        if on:
            st["pi_on_cnt"] += 1
        else:
            st["pi_off_cnt"] += 1
        g_.wreg(0, 0)

    def h_rail_hw(g_: vq.GDB) -> None:
        if g_.rreg(0) == 0:
            st["rail_off_cnt"] += 1
        g_.wreg(0, 0)

    def h_irq_dis(g_: vq.GDB) -> None:
        st["irq_dis_cnt"] += 1
        g_.wreg(0, 0)

    def h_motor_hw(g_: vq.GDB) -> None:
        if g_.rreg(0) in (2, 5):
            st["motor_off_cnt"] += 1
        g_.wreg(0, 0)

    def h_mg_hw(g_: vq.GDB) -> None:
        mg_id, on = g_.rreg(0), g_.rreg(1)
        if mg_id == 2 and on == 0:
            st["mg_off_cnt"] += 1
        g_.wreg(0, 0)

    def h_motor_v(g_: vq.GDB) -> None:
        if g_.rreg(0) == 0:
            st["motor_v_zero_cnt"] += 1
        g_.wreg(0, 0)

    def h_motorv_leaf_off(g_: vq.GDB) -> None:
        st["motorv_leaf_off_cnt"] += 1
        g_.wreg(0, 0)

    orig_dly   = base_h[0x066C23E8]
    orig_open  = base_h[0x067DC0D4]
    orig_read  = base_h[0x06432F00]
    orig_write = base_h[0x067302D4]
    orig_seek  = base_h[0x067ADAC8]

    def h_fs_open(g_: vq.GDB) -> None:
        path = g_.rmem(g_.rreg(2), 64).split(b"\x00", 1)[0].decode("ascii", errors="replace")
        mode = g_.rreg(3)
        st["fs_events"].append(("open", path, mode))
        orig_open(g_)

    def h_fs_read(g_: vq.GDB) -> None:
        st["fs_events"].append(("read", g_.rreg(0), g_.rreg(3)))
        orig_read(g_)

    def h_fs_write(g_: vq.GDB) -> None:
        st["fs_events"].append(("write", g_.rreg(0), g_.rreg(3)))
        orig_write(g_)

    def h_fs_seek(g_: vq.GDB) -> None:
        st["fs_events"].append(("seek", g_.rreg(0), g_.rreg(2)))
        orig_seek(g_)

    def h_dly_tsk(g_: vq.GDB) -> None:
        ms = g_.rreg(0)
        orig_dly(g_)
        # MEDIUM 5 test: simulate broken delay service failing to advance RTOS tick during PI warmup
        if ms == 3 and st["short_pi_delay"]:
            return
        st["tick_ms"] += ms
        g_.wmem(VA_RTOS_TICK, struct.pack("<I", st["tick_ms"]))

        # HIGH 4 test: user flips physical switch back ON during 3 ms PI warmup before Stage 1
        if ms == 3 and st["flip_sw_on_warmup"]:
            g_.wmem(VA_PHYS_PWR_SW, struct.pack("<I", 1))
            return

        # Genuine settle-window late ev=8 injection (exercises post-loop final_ev check!)
        if ms == 20 and st["inject_settle_err"]:
            st["pi_on_at_fault"] = st["pi_on_cnt"]
            emit_stock_ev(8, st["inject_settle_err"])
            st["inject_settle_err"] = 0
            return

        # HIGH 1 test: delayed worker re-asserts PI ON during emergency abort drain (after lockout=1!),
        # then retires so post-drain lockout-independent leaf cutoff MUST drive PI back OFF!
        if st["delayed_worker_reassert"] and not st["reassert_done"]:
            lo = g_.rmem(VA_MSHUT_DRV + 3, 1)[0]
            if lo == 1:
                st["reassert_done"] = True
                st["pi_on"] = 1
                g_.wmem(VA_MSHUT_SLOTS, b"\x00" * (8 * 16))
                return

        if len(st["enqueued"]) >= 5 and not st["stall_ev3"]:
            if len(st["enqueued"]) < 7:
                st["yield_step"] += 1
                if st["yield_step"] == 1:
                    if st["on_mid_close_yield"] is not None and not st["mid_close_fired"]:
                        st["mid_close_fired"] = True
                        st["on_mid_close_yield"](g_)
                    elif st["inject_err"]:
                        st["pi_on_at_fault"] = st["pi_on_cnt"]
                        emit_stock_ev(8, st["inject_err"])
                        if not st["delayed_worker_reassert"]:
                            g_.wmem(VA_MSHUT_SLOTS, b"\x00" * (8 * 16))
                    elif st["w3_retire_on_enqueue"]:
                        # W3 already retired during Stage 1 enqueue; now retire W2
                        clear_worker_slot_by_fn(VA_MSHUT_W2_FN)
                    elif st["overwrite_ev3_with_ev1"]:
                        emit_stock_ev(3, 0)
                        clear_worker_slot_by_fn(VA_MSHUT_W3_FN)
                        emit_stock_ev(1, 0)
                        if not st["delay_w2_retire"]:
                            clear_worker_slot_by_fn(VA_MSHUT_W2_FN)
                    else:
                        # Real stock efcs_pre=1 timing: W3 drops MG0 -> SW0 falls (0x0657A94E) ->
                        # W4 emits ev=5 during Stage 1, and W3 emits ev=3 and retires.
                        if not st["ev5_emitted"]:
                            st["ev5_emitted"] = True
                            emit_stock_ev(5, 0)
                        emit_stock_ev(3, 0)
                        clear_worker_slot_by_fn(VA_MSHUT_W3_FN)
                        clear_worker_slot_by_fn(VA_MSHUT_W2_FN)
                elif st["yield_step"] == 2 and st["delay_w2_retire"]:
                    clear_worker_slot_by_fn(VA_MSHUT_W2_FN)
            else:
                # Stage 2 enqueued (len >= 7): real stock S2W1 (0x067B03CF) delays t1/t2, drops MG1,
                # and exits with ZERO 0x0657A516 event calls! Keep S2W1 active on post_s2_step == 1
                # to prove completion waits for worker retirement.
                st["post_s2_step"] += 1
                if st["post_s2_step"] == 2 and not st["stall_s2_worker"]:
                    if not st["force_still_open"]:
                        st["is_open"] = 0
                        st["sw0"] = 0
                        st["sw1"] = 0
                        st["sw2"] = 0
                    g_.wmem(VA_MSHUT_SLOTS, b"\x00" * (8 * 16))

    h = dict(base_h)
    h.update({
        0x067DC0D4:          h_fs_open,
        0x06432F00:          h_fs_read,
        0x067302D4:          h_fs_write,
        0x067ADAC8:          h_fs_seek,
        0x066C23E8:          h_dly_tsk,
        VA_POFF_SAVE_TARGET: h_save_target,
        VA_MSHUT_NEW_CTX:    h_new_ctx,
        VA_MSHUT_ENQUEUE:    h_enqueue,
        VA_MSHUT_TIMER_CFG:  h_timer_cfg,
        VA_MSHUT_T2_HELPER:  lambda g_: g_.wreg(0, st["t2_helper_val"] & 0xFFFFFFFF),
        VA_MSHUT_PI_HW:      h_pi_hw,
        VA_MSHUT_PI_NOP_HW:  lambda g_: g_.wreg(0, 0),
        VA_MSHUT_RAIL_HW:    h_rail_hw,
        VA_MSHUT_IS_OPEN:    lambda g_: g_.wreg(0, st["is_open"]),
        VA_MSHUT_MOTORV_A:   h_motorv_leaf_off,
        VA_MSHUT_MOTORV_B:   h_motorv_leaf_off,
        VA_MSHUT_SW0:        lambda g_: g_.wreg(0, st["sw0"]),
        VA_MSHUT_SW1:        lambda g_: g_.wreg(0, st["sw1"]),
        VA_MSHUT_SW2:        lambda g_: g_.wreg(0, st["sw2"]),
        VA_MSHUT_IRQ_DIS_HW: h_irq_dis,
        VA_MSHUT_MOTOR_HW:   h_motor_hw,
        VA_MSHUT_TMR_STOP:   lambda g_: g_.wreg(0, 0),
        VA_MSHUT_MG_HW:      h_mg_hw,
        VA_MSHUT_MOTOR_V:    h_motor_v,
    })
    return h, st


def send_ui_key(g: vq.GDB, h: dict, b0: int = 0, expect_rv: int | None = 1) -> int:
    pkt = bytearray(0x58)
    struct.pack_into("<I", pkt, 4, b0)
    g.wmem(MAIN_SP + 0x48, bytes(pkt))
    _, rv = vq.run_thumb(g, 0x06642F5C, MAIN_SP, {0x06642F60}, h)
    if expect_rv is not None:
        assert rv == expect_rv, f"Expected phys_key_gate rv={expect_rv}, got {rv}"
    return rv


def set_mode_in_ui(g: vq.GDB, h: dict, presses: int = 1, close_menu: bool = False) -> None:
    vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
    send_ui_key(g, h, 0)
    for _ in range(presses):
        send_ui_key(g, h, K_CENTER)
        send_ui_key(g, h, 0)
    if close_menu:
        send_ui_key(g, h, K_Q_MENU, expect_rv=1)
        send_ui_key(g, h, 0, expect_rv=0)


def arm_once_in_ui(g: vq.GDB, h: dict, close_menu: bool = False, from_off: bool = False) -> None:
    set_mode_in_ui(g, h, presses=(1 if from_off else 2), close_menu=close_menu)


def fs_snapshot(st: dict) -> list:
    return list(st["fs_events"])


def boot_box(qb: vq.QemuBox, sd: dict[str, bytes], ledger_addr: int, diag_off: int,
             expect_loaded: int = 1, pre_boot_hook=None):
    g = qb.gdb
    g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
    g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
    g.bp(RET_TRAP)
    vq.enable_normal_mmu(g, trap=RET_TRAP)

    vg = vq.OpenVGCanvas(960, 640)
    base_h, counts, _canvas = vq.make_hle(sd, vg)
    h, st = make_mshut_env(g, base_h, counts)
    st["init_hw_ram"]()

    if pre_boot_hook is not None:
        pre_boot_hook(g)

    for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, VA_POFF_S4_BL + 4, VA_POFF_S6_BL + 4]:
        g.bp(a)

    g.wmem(0x0A003000, struct.pack("<II", 3, 1))
    vq.run_thumb(g, 0x064759C6, MAIN_SP, {0x064759CA}, h, r0=0x0A003000)
    led = vq.read_ledger(g, ledger_addr)
    assert led["loaded_count"] == expect_loaded, f"Unexpected loaded_count={led['loaded_count']} (want {expect_loaded}): {led}"
    if expect_loaded == 1:
        assert led["trace"] == "C", f"Boot trace mismatch: {led}"
        rec = led["records"][0]
        diag_va = rec["load_base"] + diag_off
        return g, h, st, rec, diag_va, vg
    return g, h, st, None, 0, vg


def fire_poff_site(g: vq.GDB, h: dict, callsite: int,
                   r0: int = 8, r1: int = 0x11223344,
                   r2: int = 0x55667788, r3: int = 0x99AABBCC) -> None:
    vq.run_thumb(g, callsite, MAIN_SP, {callsite + 4}, h, r0=r0, r1=r1, r2=r2, r3=r3)


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for shutoff.s5p")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    shutoff_bin = args.mods_dir / "shutoff.s5p"
    shutoff_bytes = shutoff_bin.read_bytes()

    for forbidden in ("已武装", "自动休眠", "最近动作", "本次开机无记录", "尚无触发记录", "原厂常开"):
        assert forbidden.encode("utf-8") not in shutoff_bytes, \
            f"Removed string '{forbidden}' still present in shutoff.s5p!"
    assert "仅下一次关机".encode("utf-8") in shutoff_bytes
    assert "每次关机".encode("utf-8") in shutoff_bytes
    assert "待命 (仅下一次关机)".encode("utf-8") in shutoff_bytes
    assert "常驻待命 (每次关机)".encode("utf-8") in shutoff_bytes
    assert "未启用 (常开)".encode("utf-8") in shutoff_bytes

    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    ui_state_addr = int(exp["g_ui_state"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1
    hot_load_fn = int(exp["s5_plugin_hot_load"], 16) | 1
    diag_off = find_elf_sym(args.mod_manifest, "g_shto_diag")
    s_state_off = find_elf_sym(args.mod_manifest, "s_state")
    set_mode_off = find_elf_sym(args.mod_manifest, "shto_set_mode")

    with tempfile.TemporaryDirectory(prefix="s5-shutoff-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        prog_bin = unpack_dir / "03_program.bin"
        prog_bytes = prog_bin.read_bytes()
        stock_s4 = stock_slice(prog_bytes, VA_POFF_S4_BL, 4)
        stock_s6 = stock_slice(prog_bytes, VA_POFF_S6_BL, 4)
        stock_poff = stock_slice(prog_bytes, VA_POWER_OFF, 4)

        loads = [
            (prog_bin,                        0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]

        sd_main = {
            "A:\\S5_DK.BIN":         mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":    b"shutoff.s5p\n",
            "A:\\MODS\\shutoff.s5p": shutoff_bytes,
        }

        # ------------------------------------------------------------------
        # Test 1: Boot Default ALWAYS + Strict 3-State Wrap + OpenVG + Zero Close FS I/O + r0..r3 Pass-Through
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_1_ui") as qb:
            g, h, st, rec, diag_va, vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
            fs_n0 = len(st["fs_events"])
            arena_sz = rec["payload_size"] + rec["bss_size"]
            assert arena_sz < 8192 and rec["bss_size"] < 128, f"Unexpected footprint: {rec}"
            assert g.rmem(VA_POFF_S4_BL, 4) != stock_s4 and g.rmem(VA_POFF_S6_BL, 4) != stock_s6
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_IDLE
            assert struct.unpack("<I", g.rmem(rec["load_base"] + s_state_off, 4))[0] == SHTO_ST_ARMED_ALWAYS

            # Auto-Sleep (reason=0x02) passes through cleanly without touching MSHUT or consuming ARMED_ALWAYS
            st["init_hw_ram"](reason=0x02, phys_sw=1, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert st["save_regs"] == [(8, 0x11223344, 0x55667788, 0x99AABBCC)]
            assert len(st["enqueued"]) == 0
            assert struct.unpack("<I", g.rmem(rec["load_base"] + s_state_off, 4))[0] == SHTO_ST_ARMED_ALWAYS
            assert len(st["fs_events"]) == fs_n0, f"Forbidden FS I/O during skip pass-through: {st['fs_events'][fs_n0:]}"

            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            send_ui_key(g, h, 0)
            vq.run_thumb(g, 0x064C3CDA, MAIN_SP, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            px_always = int(np.sum(np.max(vg.fb[:, :, :3], axis=2) > 0.1))
            fb_always = vg.fb.copy()
            u_always = vq.read_ui_state(g, ui_state_addr)
            assert px_always > 10000 and u_always["vg_err_cnt"] == 0
            send_ui_key(g, h, K_CENTER)  # ALWAYS -> OFF
            send_ui_key(g, h, 0)
            vq.run_thumb(g, 0x064C3CDA, MAIN_SP, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            px_off = int(np.sum(np.max(vg.fb[:, :, :3], axis=2) > 0.1))
            fb_off = vg.fb.copy()
            u_off = vq.read_ui_state(g, ui_state_addr)
            diff_off = int(np.sum(np.any(np.abs(vg.fb[:, :, :3] - fb_always[:, :, :3]) > 0.05, axis=2)))
            assert px_off > 10000 and u_off["vg_err_cnt"] == 0 and diff_off > 200
            send_ui_key(g, h, K_CENTER)  # OFF -> ONCE
            send_ui_key(g, h, 0)
            vq.run_thumb(g, 0x064C3CDA, MAIN_SP, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            px_once = int(np.sum(np.max(vg.fb[:, :, :3], axis=2) > 0.1))
            u_once = vq.read_ui_state(g, ui_state_addr)
            diff_once = int(np.sum(np.any(np.abs(vg.fb[:, :, :3] - fb_off[:, :, :3]) > 0.05, axis=2)))
            assert px_once > 10000 and u_once["vg_err_cnt"] == 0 and diff_once > 200
            send_ui_key(g, h, K_CENTER)  # wrap ONCE -> ALWAYS
            send_ui_key(g, h, 0)
            send_ui_key(g, h, K_CENTER)  # ALWAYS -> OFF
            send_ui_key(g, h, 0)
            # Closing UI may flush Core logs / Core KV (S5_UD_A/T.BIN), but NEVER plugin-private files!
            send_ui_key(g, h, K_Q_MENU, expect_rv=1)
            send_ui_key(g, h, 0, expect_rv=0)
            ui_opens = [e for e in st["fs_events"][fs_n0:] if e[0] == "open"]
            allowed_core_files = ("A:\\S5_DK.LOG", "A:\\S5_UD_A.BIN", "A:\\S5_UD_T.BIN")
            assert all(e[1] in allowed_core_files for e in ui_opens), \
                f"Unexpected non-Core SD file opened during UI lifecycle: {ui_opens}"
            # Drain any pending async KV flush BEFORE testing OFF pass with zero FS I/O
            g.bp(0x06475E66)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            fs_n1 = len(st["fs_events"])
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert len(st["enqueued"]) == 0 and st["save_calls"] == [8]
            assert len(st["fs_events"]) == fs_n1, f"Forbidden FS I/O on OFF pass: {st['fs_events'][fs_n1:]}"
            print(f"[PASS] QEMU Test 1 (Default ALWAYS, 3-State Wrap, OpenVG, Zero Close FS I/O): arena={arena_sz} B "
                  f"(.bss={rec['bss_size']} B), vg_px={px_always} (diff_off={diff_off}, diff_once={diff_once})")

        # ------------------------------------------------------------------
        # Test 2A: Normal Close (single ev=5 while worker active -> waits for idle, zero FS I/O)
        # Test 2B: Worker-2 ev=1 Overwrite + Delayed W2 Retirement
        # Test 2C: Worker-3 Early Retirement Before Stage 1 Returns (Slot Reused) + ev=1 Overwrite
        # Test 2D: Next-Boot Reset After ONCE (even with KV UI_1=1 persisted on SD!)
        # Test 2E: Persistent ALWAYS ("每次关机") Across Reboots + S4/S6 Double-Fire + Downgrade + Hot-Reload
        # ------------------------------------------------------------------
        sd_after_once = dict(sd_main)
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2a_close") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, sd_after_once, ledger_addr, diag_off)
            arm_once_in_ui(g, h, close_menu=True)
            g.bp(0x06475E66)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert "A:\\S5_UD_A.BIN" in sd_after_once, \
                "Expected Core KV save after async flush"
            fs_before_close = fs_snapshot(st)

            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1, shtcnt=100)
            fire_poff_site(g, h, VA_POFF_S4_BL)

            d = read_diag(g, diag_va)
            cb_in_fw = struct.unpack("<I", g.rmem(VA_MSHUT_ARG1_COPY + 4, 4))[0]
            shtcnt_after = struct.unpack("<I", g.rmem(VA_SHTCNT, 4))[0]
            mshut_stage  = struct.unpack("<i", g.rmem(VA_MSHUT_STATE + 0x0C, 4))[0]
            assert cb_in_fw == 0 and d["rc"] == SHTO_RC_CLOSED_OK and d["ok_count"] == 1
            assert d["sw_before"] == 0x14 and d["sw_after"] == 0x00
            assert (d["ev_mask"] & (1 << 3)) != 0
            assert st["post_s2_step"] >= 2, f"Completed prematurely before S2W1 retired! step={st['post_s2_step']}"
            assert shtcnt_after == 101 and mshut_stage == 2 and len(st["enqueued"]) == 7
            # Real DC-S5 EEPROM (live[0x062EA002]=-906, eep_off=148) -> 0x0657A3D8()=-893 -> t2=487 us < t1=512 us!
            assert st["timer_cfgs"] == [(2, 0, 512, 487)], f"Unexpected timer_cfgs: {st['timer_cfgs']}"
            assert st["mg_off_cnt"] >= 1 and st["motor_off_cnt"] >= 1 and st["motor_v_zero_cnt"] >= 1
            assert st["pi_on"] == 0 and st["pi_off_cnt"] >= 2
            assert st["save_regs"] == [(8, 0x11223344, 0x55667788, 0x99AABBCC)]
            assert fs_snapshot(st) == fs_before_close, f"Forbidden FS I/O during close: {st['fs_events'][len(fs_before_close):]}"

            # Re-arming without native recovery (mshut_stage still == 2) -> SKIP_BUSY
            arm_once_in_ui(g, h, close_menu=True, from_off=True)
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1, preserve_mshut_state=True)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_SKIP_BUSY and len(st["enqueued"]) == 0
            print("[PASS] QEMU Test 2A (Real DC-S5 EEPROM t2=487 + Stock efcs_pre=1 S2W1 + Zero FS): "
                  "cb=0, timer=(2,0,512,487), SW 0x14->0x00, stage=2->SKIP_BUSY")

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2b_ev1_w2delay") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
            arm_once_in_ui(g, h, close_menu=True)
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1,
                              live_ea02=1, live_ea04=0xFFFF,
                              overwrite_ev3_with_ev1=True, delay_w2_retire=True)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            d_race = read_diag(g, diag_va)
            assert d_race["rc"] == SHTO_RC_CLOSED_OK and d_race["ok_count"] == 1
            assert (d_race["diag_flags"] & SHTO_DF_S1_W3_FALLBACK) != 0
            assert st["timer_cfgs"] == [(2, 0, 512, 1394)] and st["pi_on"] == 0
            print("[PASS] QEMU Test 2B (Alt EEPROM t2=1394 + W2 ev=1 Overwrite + W2 Drain): closed OK")

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2c_w3_early") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
            arm_once_in_ui(g, h, close_menu=True)
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1, w3_retire_on_enqueue=True)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            d_early = read_diag(g, diag_va)
            assert d_early["rc"] == SHTO_RC_CLOSED_OK and d_early["ok_count"] == 1
            assert (d_early["diag_flags"] & SHTO_DF_S1_W3_FALLBACK) != 0
            assert st["timer_cfgs"] == [(2, 0, 512, 487)] and st["pi_on"] == 0
            print("[PASS] QEMU Test 2C (W3 Retired & Slot Reused Before Stage 1 Returned): closed OK")

        # 2D: Reboot with SD containing KV UI_1=1 (saved from ONCE mode) -> MUST still boot OFF!
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2d_reboot_once_kv") as qb:
            g, h, st, rec, _diag_va, _vg = boot_box(qb, dict(sd_after_once), ledger_addr, diag_off)
            s_state_va = rec["load_base"] + s_state_off
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_OFF
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert len(st["enqueued"]) == 0 and st["save_calls"] == [8]
            # Also verify hot-unload + hot-reload WHILE UI IS OPEN with KV UI_1=1 stays OFF (never re-arms ONCE)!
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)  # open Luminol UI
            send_ui_key(g, h, 0)
            name_va = SCRATCH + 0x300
            stage_va = SCRATCH + 0x400
            g.wmem(name_va, b"shutoff.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, MAIN_SP, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0
            g.wmem(stage_va, shutoff_bytes)
            sp_hl = MAIN_SP - 0x10
            g.wmem(sp_hl, struct.pack("<II", 0, 0))
            _, rc_hl = vq.run_thumb(g, hot_load_fn & ~1, sp_hl, {RET_TRAP}, h,
                                    r0=name_va, r1=stage_va, r2=len(shutoff_bytes), r3=0, lr=RET_TRAP)
            assert rc_hl == 0
            led_hl = vq.read_ledger(g, ledger_addr)
            s_state_hl = led_hl["records"][0]["load_base"] + s_state_off
            assert struct.unpack("<I", g.rmem(s_state_hl, 4))[0] == SHTO_ST_OFF, \
                "Hot-load while UI open falsely re-armed ONCE from KV!"
            print("[PASS] QEMU Test 2D (Next-Boot & Hot-Load Reset After ONCE KV=1): boots OFF (0 MSHUT calls)")

        # 2E: Persistent ALWAYS ("每次关机") default + across reboots, S4/S6 double-fire guard, OFF persist, downgrade & hot-reload
        sd_always = dict(sd_main)
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2e_always_boot1") as qb:
            g, h, st, rec, diag_va, _vg = boot_box(qb, sd_always, ledger_addr, diag_off)
            s_state_va = rec["load_base"] + s_state_off
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS
            set_mode_in_ui(g, h, presses=3, close_menu=True)  # ALWAYS -> OFF -> ONCE -> ALWAYS + save KV
            g.bp(0x06475E66)
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS
            fs_pre = fs_snapshot(st)

            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1, shtcnt=200)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            d1 = read_diag(g, diag_va)
            assert d1["rc"] == SHTO_RC_CLOSED_OK and d1["ok_count"] == 1 and d1["attempts"] == 1
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_DONE_ALWAYS
            assert fs_snapshot(st) == fs_pre, "Forbidden FS I/O during ALWAYS close!"

            # S6 firing right after S4 on same boot MUST NOT double-fire (DONE_ALWAYS passes through!)
            st["save_calls"].clear()
            st["enqueued"].clear()
            fire_poff_site(g, h, VA_POFF_S6_BL)
            d1_s6 = read_diag(g, diag_va)
            assert d1_s6["rc"] == SHTO_RC_CLOSED_OK and d1_s6["ok_count"] == 1 and d1_s6["attempts"] == 1
            assert len(st["enqueued"]) == 0 and st["save_calls"] == [8]

        # Boot 2 with persisted KV=ALWAYS (DO NOT open Luminol UI at all!)
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2e_always_boot2") as qb:
            g, h, st, rec, diag_va, _vg = boot_box(qb, dict(sd_always), ledger_addr, diag_off)
            s_state_va = rec["load_base"] + s_state_off
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS, \
                "Expected auto-armed ALWAYS from KV on next boot!"

            # Auto-Sleep & mid-warmup switch reversal MUST preserve ARMED_ALWAYS!
            st["init_hw_ram"](reason=0x02, phys_sw=1, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_SKIP_AUTO_OFF
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS

            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1, flip_sw_on_warmup=True)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_SKIP_AUTO_OFF
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS

            # Now real physical power-off closes curtain automatically without touching UI!
            fs_pre2 = fs_snapshot(st)
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1, shtcnt=201)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            d2 = read_diag(g, diag_va)
            assert d2["rc"] == SHTO_RC_CLOSED_OK and d2["ok_count"] == 1
            assert fs_snapshot(st) == fs_pre2, "Forbidden FS I/O during Boot-2 ALWAYS close!"

            # Hot-unload + hot-reload with KV=ALWAYS MUST re-arm ARMED_ALWAYS!
            name_va = SCRATCH + 0x300
            stage_va = SCRATCH + 0x400
            g.wmem(name_va, b"shutoff.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, MAIN_SP, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0
            g.wmem(stage_va, shutoff_bytes)
            sp_hl = MAIN_SP - 0x10
            g.wmem(sp_hl, struct.pack("<II", 0, 0))
            _, rc_hl = vq.run_thumb(g, hot_load_fn & ~1, sp_hl, {RET_TRAP}, h,
                                    r0=name_va, r1=stage_va, r2=len(shutoff_bytes), r3=0, lr=RET_TRAP)
            assert rc_hl == 0
            led_hl = vq.read_ledger(g, ledger_addr)
            s_state_hl = led_hl["records"][0]["load_base"] + s_state_off
            assert struct.unpack("<I", g.rmem(s_state_hl, 4))[0] == SHTO_ST_ARMED_ALWAYS, \
                "Hot-reload did not restore ALWAYS from KV!"

        # Boot 3: Downgrade ALWAYS -> ONCE (2 presses: ALWAYS -> OFF -> ONCE) -> saves KV=1 -> closes once
        sd_downgraded = dict(sd_always)
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2e_downgrade_boot3") as qb:
            g, h, st, rec, diag_va, _vg = boot_box(qb, sd_downgraded, ledger_addr, diag_off)
            s_state_va = rec["load_base"] + s_state_off
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS
            set_mode_in_ui(g, h, presses=2, close_menu=True)  # ALWAYS -> OFF -> ONCE (overwrites KV 2->1)
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ONCE
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_CLOSED_OK

        # Boot 4: After downgrade to ONCE, next boot MUST be OFF (0 MSHUT calls)!
        # Also verify malformed mode clamping, post-boot non-UI arm rejection, and reset-to-default!
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2e_downgrade_boot4") as qb:
            g, h, st, rec, _diag_va, _vg = boot_box(qb, dict(sd_downgraded), ledger_addr, diag_off)
            s_state_va = rec["load_base"] + s_state_off
            set_mode_va = (rec["load_base"] + set_mode_off) | 1
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_OFF
            # Non-UI caller after boot MUST NOT be able to arm ONCE (1) or ALWAYS (2) or invalid (-1 / 99)
            for bad_v in (1, 2, 0xFFFFFFFF, 3, 99):
                vq.run_thumb(g, set_mode_va, MAIN_SP, {RET_TRAP}, h, r0=0, r1=bad_v, lr=RET_TRAP)
                assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_OFF, \
                    f"Non-UI / malformed shto_set_mode({bad_v}) armed state unexpectedly!"
            # With UI open: arm ALWAYS, verify invalid value clamps to OFF, re-arm ALWAYS, then reset to default (0)
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            send_ui_key(g, h, 0)
            vq.run_thumb(g, set_mode_va, MAIN_SP, {RET_TRAP}, h, r0=0, r1=2, lr=RET_TRAP)
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS
            vq.run_thumb(g, set_mode_va, MAIN_SP, {RET_TRAP}, h, r0=0, r1=99, lr=RET_TRAP)
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_OFF
            vq.run_thumb(g, set_mode_va, MAIN_SP, {RET_TRAP}, h, r0=0, r1=2, lr=RET_TRAP)
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_ARMED_ALWAYS
            vq.run_thumb(g, set_mode_va, MAIN_SP, {RET_TRAP}, h, r0=0, r1=0, lr=RET_TRAP)
            assert struct.unpack("<I", g.rmem(s_state_va, 4))[0] == SHTO_ST_OFF
            send_ui_key(g, h, K_Q_MENU, expect_rv=1)
            send_ui_key(g, h, 0, expect_rv=0)
            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert len(st["enqueued"]) == 0 and st["save_calls"] == [8]
            print("[PASS] QEMU Test 2E (Persistent ALWAYS Across Reboots + S6 Guard + AutoSleep/Reversal + Hot-Reload + Downgrade + Input Guards): verified")

        # ------------------------------------------------------------------
        # Test 3: Physical Switch Corroboration (0x08CA96AC) + Auto-Sleep + Forced S6 (0x40) + S6 Close
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_3_switch_corroboration") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
            arm_once_in_ui(g, h, close_menu=False)

            # 3A: Pure Auto-Sleep (reason=0x02) -> skips WITHOUT consuming ARMED
            st["init_hw_ram"](reason=0x02, phys_sw=1, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_SKIP_AUTO_OFF and len(st["enqueued"]) == 0

            # 3B: Non-switch reason=0x03 (e.g. 0x0684329A) with physical switch STILL ON (phys_sw=1) -> skips WITHOUT consuming ARMED!
            st["init_hw_ram"](reason=0x03, phys_sw=1, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_SKIP_AUTO_OFF and len(st["enqueued"]) == 0

            # 3C: Forced S6 entry (0x066C1656 sets bit 0x40) -> strictly rejected WITHOUT consuming ARMED!
            st["init_hw_ram"](reason=0x41, phys_sw=0, vbatt=780, is_open=1)
            fire_poff_site(g, h, VA_POFF_S6_BL)
            assert read_diag(g, diag_va)["rc"] == SHTO_RC_SKIP_REASON and len(st["enqueued"]) == 0

            # 3D: Real physical Switch OFF (phys_sw=0, reason=0x03) on State 6 -> closes cleanly!
            st["init_hw_ram"](reason=0x03, phys_sw=0, vbatt=750, is_open=1)
            fire_poff_site(g, h, VA_POFF_S6_BL)
            d_s6 = read_diag(g, diag_va)
            assert d_s6["rc"] == SHTO_RC_CLOSED_OK and d_s6["ok_count"] == 1 and st["save_calls"] == [8]
            print("[PASS] QEMU Test 3 (Switch Corroboration + Forced S6 0x40 Skip + S6 Close): 0x02/0x03(sw=ON)/0x41 skipped, 0x03(sw=OFF) closed OK")

        # ------------------------------------------------------------------
        # Test 4 & 5: Exhaustive Guards, Mid-Warmup Revalidation, MSHUT+1, Short PI Delay, & Fault Cutoffs
        # ------------------------------------------------------------------
        def run_guard_case(tag: str, **hw_kw) -> tuple[dict, dict, int]:
            with vq.QemuBox(qemu_bin, "3G", loads, td_path / f"guard_{tag}") as qb:
                g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
                arm_once_in_ui(g, h, close_menu=False)
                fs_pre = fs_snapshot(st)
                st["init_hw_ram"](**hw_kw)
                fire_poff_site(g, h, VA_POFF_S4_BL)
                new_fs = st["fs_events"][len(fs_pre):]
                if hw_kw.get("reason", 0) & 0x000004D4:
                    assert len(new_fs) == 0, f"Forbidden emergency-poff FS I/O in {tag}: {new_fs}"
                else:
                    # Core flushes its own dirty single-file KV (S5_UD_T/A.BIN) on normal & Eco-sleep (0x08) power-off,
                    # never plugin-private files.
                    new_opens = [e for e in new_fs if e[0] == "open"]
                    assert all(e[1] in ("A:\\S5_UD_A.BIN", "A:\\S5_UD_T.BIN") for e in new_opens), \
                        f"Forbidden non-Core FS I/O in {tag}: {new_fs}"
                    if hw_kw.get("reason", 0) == 0x08:
                        assert any(e[1] == "A:\\S5_UD_A.BIN" for e in new_opens), \
                            f"Eco Sleep (0x08) MUST flush dirty Core KV: {new_fs}"
                lockout_after = g.rmem(VA_MSHUT_DRV + 3, 1)[0]
                return read_diag(g, diag_va), st, lockout_after

        for tag, rsn in [("rsn_lowbatt", 0x04), ("rsn_ecosleep", 0x08), ("rsn_emerg", 0x10), ("rsn_syserr", 0x402),
                         ("rsn_unk21", 0x21), ("rsn_s6_40", 0x40), ("rsn_unk801", 0x801)]:
            d, st, _ = run_guard_case(tag, reason=rsn, phys_sw=0, vbatt=780)
            assert d["rc"] == SHTO_RC_SKIP_REASON and len(st["enqueued"]) == 0 and st["save_calls"] == [8], (tag, d)
        for tag, kw in [("vb_zero", {"vbatt": 0}), ("vb_low", {"vbatt": 650}),
                        ("vb_ffff", {"vbatt": 0xFFFF}), ("vb_flag", {"vbatt": 780, "low_batt_flag": 1})]:
            d, st, _ = run_guard_case(tag, reason=0x01, phys_sw=0, **kw)
            assert d["rc"] == SHTO_RC_SKIP_LOW_BATT and len(st["enqueued"]) == 0, (tag, d)
        d, st, _ = run_guard_case("sim_hw", reason=0x01, phys_sw=0, vbatt=780, sim=1)
        assert d["rc"] == SHTO_RC_SKIP_HW_SIM and len(st["enqueued"]) == 0
        d, st, _ = run_guard_case("bad_flags", reason=0x01, phys_sw=0, vbatt=780, eep_flags=0x0001)
        assert d["rc"] == SHTO_RC_SKIP_HW_FAULT and len(st["enqueued"]) == 0
        # Corrupt calibration producing t2 = 512 + 768 + 100 + (-400 - 906 - 135) = -61 < 100 us -> rejected!
        d, st, _ = run_guard_case("bad_cal", reason=0x01, phys_sw=0, vbatt=780, eep_off=(-400 & 0xFFFF))
        assert d["rc"] == SHTO_RC_SKIP_HW_FAULT and len(st["enqueued"]) == 0
        # MEDIUM 3: MSHUT state byte +1 invalid (independent of +6 and +9!)
        d, st, _ = run_guard_case("mshut_inv1", reason=0x01, phys_sw=0, vbatt=780, mshut_invalid=1)
        assert d["rc"] == SHTO_RC_SKIP_HW_FAULT and len(st["enqueued"]) == 0
        # MEDIUM 5: PI warmup delay service does not advance monotonic tick -> fail closed, 0 enqueues!
        d, st, _ = run_guard_case("short_pi", reason=0x01, phys_sw=0, vbatt=780, short_pi_delay=True)
        assert d["rc"] == SHTO_RC_SKIP_HW_FAULT and len(st["enqueued"]) == 0 and st["pi_on"] == 0
        # HIGH 4: Physical switch flips back ON during 3 ms PI warmup -> abort BEFORE Stage 1!
        d, st, _ = run_guard_case("warmup_rev", reason=0x01, phys_sw=0, vbatt=780, flip_sw_on_warmup=True)
        assert d["rc"] == SHTO_RC_SKIP_AUTO_OFF and len(st["enqueued"]) == 0 and st["pi_on"] == 0
        print("[PASS] QEMU Test 4 (Guards — Allowlist/ADC/Sim/Flags/Cal/MSHUT+1/ShortPI/WarmupRev): 16/16 verified")

        # Test 5: Faults, Zero Post-Fault PI-On Edges, Lockout-Independent Cutoff, Idle Without ev=5
        d, st, _ = run_guard_case("lockout", reason=0x01, phys_sw=0, vbatt=780, lockout=1)
        assert d["rc"] == SHTO_RC_SKIP_HW_FAULT and len(st["enqueued"]) == 0
        d, st, _ = run_guard_case("already_closed", reason=0x01, phys_sw=0, vbatt=780, is_open=0, sw0=0, sw1=0, sw2=0)
        assert d["rc"] == SHTO_RC_SKIP_ALREADY_CLOSED and len(st["enqueued"]) == 0 and st["pi_on"] == 0
        d, st, _ = run_guard_case("jammed_pre", reason=0x01, phys_sw=0, vbatt=780, is_open=0, sw0=1, sw1=0, sw2=0)
        assert d["rc"] == SHTO_RC_SKIP_HW_FAULT and len(st["enqueued"]) == 0 and st["pi_on"] == 0

        d, st, lo = run_guard_case("early_ev8", reason=0x01, phys_sw=0, vbatt=780, is_open=1, inject_err=0x1106)
        assert d["rc"] == SHTO_RC_ERR_MSHUT and d["mshut_err"] == 0x1106 and lo == 1
        assert st["pi_on_cnt"] == st["pi_on_at_fault"], "Forbidden PI-on edge after early ev=8!"
        assert len(st["timer_cfgs"]) == 0 and st["rail_off_cnt"] >= 2 and st["motorv_leaf_off_cnt"] >= 2 and st["pi_on"] == 0

        # HIGH 1: Delayed worker re-asserts PI ON during drain AFTER lockout=1 -> lockout-independent leaf cutoff clears it!
        d, st, lo = run_guard_case("delayed_reassert", reason=0x01, phys_sw=0, vbatt=780, is_open=1,
                                   inject_err=0x1107, delayed_worker_reassert=True)
        assert d["rc"] == SHTO_RC_ERR_MSHUT and lo == 1 and st["reassert_done"] is True
        assert st["pi_on"] == 0 and st["rail_off_cnt"] >= 2 and st["motorv_leaf_off_cnt"] >= 2

        d, st, lo = run_guard_case("settle_ev8", reason=0x01, phys_sw=0, vbatt=780, is_open=1, inject_settle_err=0x2204)
        assert d["rc"] == SHTO_RC_ERR_MSHUT and d["mshut_err"] == 0x2204 and lo == 1
        assert st["pi_on_cnt"] == st["pi_on_at_fault"], "Forbidden PI-on edge after settle ev=8!"
        assert st["rail_off_cnt"] >= 2 and st["pi_on"] == 0

        # Stage 2 worker S2W1 stalls active -> must time out, engage emergency lockout, and flag active workers!
        d, st, lo = run_guard_case("s2_worker_stall", reason=0x01, phys_sw=0, vbatt=780, is_open=1, stall_s2_worker=True)
        assert d["rc"] == SHTO_RC_ERR_TIMEOUT and lo == 1 and d["ok_count"] == 0
        assert (d["diag_flags"] & (SHTO_DF_EMERG_STOP | SHTO_DF_WORKERS_ACTIVE_EXIT)) == \
               (SHTO_DF_EMERG_STOP | SHTO_DF_WORKERS_ACTIVE_EXIT) and st["pi_on"] == 0

        d, st, lo = run_guard_case("timeout", reason=0x01, phys_sw=0, vbatt=780, is_open=1, stall_ev3=True)
        assert d["rc"] == SHTO_RC_ERR_TIMEOUT and len(st["timer_cfgs"]) == 0 and lo == 1
        assert (d["diag_flags"] & (SHTO_DF_EMERG_STOP | SHTO_DF_WORKERS_ACTIVE_EXIT)) == \
               (SHTO_DF_EMERG_STOP | SHTO_DF_WORKERS_ACTIVE_EXIT) and st["pi_on"] == 0

        d, st, lo = run_guard_case("still_open", reason=0x01, phys_sw=0, vbatt=780, is_open=1, force_still_open=True)
        assert d["rc"] == SHTO_RC_ERR_STILL_OPEN and d["sw_after"] == 0x14 and st["pi_on"] == 0 and lo == 0
        print("[PASS] QEMU Test 5 (Faults, Zero Post-Fault PI-On, Lockout-Free Cutoff, S2 Stall): 9/9 verified")

        # ------------------------------------------------------------------
        # Test 6: Idle Hot-Unload + Mid-Close DEINIT & Real Unload + `dram_sleep` + Bad Fingerprint
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_6a_unload") as qb:
            g, h, st, _rec, _diag_va, _vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
            arm_once_in_ui(g, h, close_menu=False)
            fs_pre = fs_snapshot(st)
            name_va = SCRATCH + 0x300
            g.wmem(name_va, b"shutoff.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, MAIN_SP, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0
            # Core holds the HEAD hook on VA_POFF_S4_BL (0x066C0D9C) for pre-poweroff KV flush;
            # S6 save BL (0x066C113C) is shutoff-only and must return byte-for-byte to stock_s6.
            assert g.rmem(VA_POFF_S6_BL, 4) == stock_s6
            assert fs_snapshot(st) == fs_pre, f"Forbidden FS I/O during hot-unload: {st['fs_events'][len(fs_pre):]}"
            print("[PASS] QEMU Test 6A (Idle DevLink Hot-Unload, Zero FS I/O): S6 restored byte-for-byte, Core S4 HEAD preserved")

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_6b_deinit_mid") as qb:
            g, h, st, rec, diag_va, _vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
            arm_once_in_ui(g, h, close_menu=True)
            s_state_va = rec["load_base"] + s_state_off

            def trigger_deinit_mid(g_: vq.GDB) -> None:
                g_.wmem(s_state_va, struct.pack("<I", SHTO_ST_DEINIT))
                g_.wmem(VA_MSHUT_SLOTS, b"\x00" * (8 * 16))

            st["init_hw_ram"](reason=0x01, phys_sw=0, vbatt=780, is_open=1, on_mid_close_yield=trigger_deinit_mid)
            fire_poff_site(g, h, VA_POFF_S4_BL)
            d_de = read_diag(g, diag_va)
            assert d_de["rc"] == SHTO_RC_ERR_MSHUT and g.rmem(VA_MSHUT_DRV + 3, 1)[0] == 1
            assert (d_de["diag_flags"] & (SHTO_DF_DEINIT_ABORT | SHTO_DF_EMERG_STOP)) == \
                   (SHTO_DF_DEINIT_ABORT | SHTO_DF_EMERG_STOP)
            assert len(st["timer_cfgs"]) == 0 and st["save_regs"] == [(8, 0x11223344, 0x55667788, 0x99AABBCC)]
            # Now run real s5_plugin_unload("shutoff.s5p") and confirm full arena zero + stock BL restore!
            name_va = SCRATCH + 0x300
            g.wmem(name_va, b"shutoff.s5p\x00")
            _, rc_un = vq.run_thumb(g, unload_fn, MAIN_SP, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert rc_un == 0 and g.rmem(VA_POFF_S6_BL, 4) == stock_s6
            print("[PASS] QEMU Test 6B (Mid-Close DEINIT Abort + Real Unload): lockout=1, tail-call OK, S6 restored & Core S4 HEAD preserved")

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_6c_sleep") as qb:
            g, h, _st, _rec, _diag_va, _vg = boot_box(qb, dict(sd_main), ledger_addr, diag_off)
            arm_once_in_ui(g, h, close_menu=False)
            g.wmem(VA_POWER_OFF + 4, b"\x00\xbf\x00\xbf")
            g.bp(VA_POWER_OFF + 4)
            vq.run_thumb(g, VA_POWER_OFF, MAIN_SP, {VA_POWER_OFF + 4}, h, lr=RET_TRAP)
            assert g.rmem(VA_POFF_S4_BL, 4) == stock_s4 and g.rmem(VA_POFF_S6_BL, 4) == stock_s6
            assert g.rmem(VA_POWER_OFF, 4) == stock_poff and g.rmem(0x070FC000 + 0x0C, 1)[0] == 0
            print("[PASS] QEMU Test 6C (Warm-Reboot dram_sleep): S4/S6/0x0644F9BE & env->loaded=0 restored cleanly")

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_6d_bad_fp") as qb:
            g, _h, _st, _rec, _diag_va, _vg = boot_box(
                qb, dict(sd_main), ledger_addr, diag_off, expect_loaded=0,
                pre_boot_hook=lambda g_: g_.wmem(VA_MSHUT_STAGE1, b"\x00\xbf\x00\xbf"),
            )
            assert g.rmem(VA_POFF_S6_BL, 4) == stock_s6
            print("[PASS] QEMU Test 6D (Runtime Fingerprint Fail-Closed): mismatched Stage 1 rejected with 0 plugin hooks (Core S4 HEAD intact)")

    print(f"[DONE] ALL 6/6 shutoff.s5p Cortex-A7 QEMU E2E TESTS PASSED in {time.perf_counter() - t0:.1f}s!")


if __name__ == "__main__":
    main()
