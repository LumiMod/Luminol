#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for qsleep.s5p (Quick Sleep).

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN + qsleep.s5p against real decrypted stock
MC801 V2.90 03_program.bin + 05_postboot1.bin + 07_postboot3.bin, executing REAL stock
firmware sleep code (0x06844BEE Power-Save LVF immediate sleep -> 0x068449A6 Eco FSM ->
0x06844A2C -> 0x066C1486(8), 0x06844F66 hidden sleep-key 5s delay, and 0x06844CCA mon-off check):

  1. Boot Default (ON, Short Press, Instant Sleep), Footprint, OpenVG Render, Menu/Playback Passthrough & KV Save.
  2. Mode 0 (Instant True Sleep): Short-Press DISP in LiveView -> consumed in phys_dispatch_main,
     deferred execution on 0x06475E62 heartbeat -> REAL stock 0x06844BEE -> 0x068449A6 -> 0x066C1486(8),
     *(u8*)0x08AA0D00 == 5, *(u16*)0x062B5C4C == 1.
  3. Safety Guards: Gate Blocked (0x06844862 != 9), Busy Blocked (0x066ABCDC != 0),
     Physical Power Switch OFF (0x08CA96AC bit 0 == 0), Active Power-Off Reason, Already Sleeping, Debounce.
  4. Mode 1 (5s Delay Sleep): Release-Cancellation Prevention (stays armed while DISP held;
     fires ONLY after DISP RELEASE + 20 ms settle) -> REAL stock 0x06844F66 -> state=4, UI 0x23, timer stop(1).
  5. Mode 2 (Core s5_pwr Soft Screen Standby) + EVF Eye-Sensor Suppression + Long-Press Mode:
     - Native Auto-LVF-Off OFF (state[1]==0) -> Core s5_pwr enters standby cleanly WITHOUT mutating
       eco_state[1], sets disp_mon_mask bit 1 + lv_standby=1, calls 0x06842A8E(1) + 0x066AE118(1,2)
       + 0x0667B842(), and suppresses EVF eye-sensor packet bit 2 at 0x06642E30!
     - Long-Press mode: short DISP tap passes through intact (S5_KEY_PASS); 550 ms hold consumes & sleeps!
  6. Manual "Sleep Now" Action & dram_sleep Pure-RAM Teardown (0 firmware calls / 0 SD I/O).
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
MAIN_SP      = 0x0A002FF0
PKT_BUF      = 0x0A003100
SCRATCH      = 0x0A120000

# Firmware functions (stock 03_program.bin)
VA_PHYS_DISP_MAIN  = 0x0663EB5A
VA_UI_HEARTBEAT    = 0x06475E62
VA_POWER_OFF       = 0x0644F9BE

VA_ECO_CAN_SLEEP   = 0x06844862
VA_ECO_PS_LVF      = 0x06844BEE
VA_ECO_IS_MON_OFF  = 0x06844CCA
VA_ECO_TIMER_RESET = 0x06844DD4
VA_ECO_TIMER_STOP  = 0x06842A8E
VA_ECO_BUSY_CHECK  = 0x066ABCDC
VA_ECO_5MIN_RESET  = 0x066BE4AE
VA_DISP_SUPPRESS   = 0x066AE0E6
VA_DISP_MON_OFF    = 0x066AE118
VA_LV_STANDBY_IN   = 0x0667B842
VA_LV_STANDBY_EX   = 0x0667B8A2
VA_EYE_SENSOR_CALL = 0x06642E30
VA_EYE_SENSOR_TGT  = 0x06642056
VA_UI_FLAG_SET     = 0x0681490A
VA_UI_FLAG_POST    = 0x068147B8
VA_POFF_REQUEST    = 0x066C1486

# Firmware RAM variables
VA_GUI_SCREEN_ID   = 0x08A9288C
VA_GUI_LV_ACTIVE   = 0x08A928B4
VA_GUI_DISP_EN     = 0x08AA0F96
VA_GUI_DISP_SUPP   = 0x08AA0FF8
VA_UI_MODE_REC     = 0x08AA1110
VA_UI_MODE_BUSY    = 0x08AA1120
VA_LV_DISP_MODE    = 0x08AA0CA7

VA_ECO_STATE_BASE  = 0x08AA0D00
VA_DISP_MON_MASK   = 0x08AA0CC6
VA_LV_STANDBY_VAR  = 0x08AA68DC
VA_PREV_EYE_BYTE   = 0x08CA9656
VA_POFF_REASON     = 0x08AA1130
VA_PHYS_PWR_SW     = 0x08CA96AC
VA_SLEEP_LVF_FLAG  = 0x062B5C4C
VA_RTOS_TICK       = 0x08AB6394

# Physical key bitmasks (bank 0)
K_DOWN   = 0x00000008
K_CENTER = 0x00000010
K_DISP   = 0x00000040
K_Q_MENU = 0x00002000

QSLEEP_RC_IDLE          = 0
QSLEEP_RC_SLEEP_IMM     = 1
QSLEEP_RC_SLEEP_5S      = 2
QSLEEP_RC_STANDBY       = 3
QSLEEP_RC_SKIP_DISABLED = 4
QSLEEP_RC_SKIP_UI_OPEN  = 5
QSLEEP_RC_SKIP_NOT_LV   = 6
QSLEEP_RC_SKIP_POFF     = 7
QSLEEP_RC_SKIP_ALREADY  = 8
QSLEEP_RC_SKIP_BUSY     = 9
QSLEEP_RC_SKIP_GATE     = 10


def find_elf_sym(mod_manifest_path: Path, name: str) -> int:
    elf_path = mod_manifest_path.parent / "plg_qsleep.elf"
    if not elf_path.is_file():
        elf_path = DEVKIT_ROOT / "build" / "plg_qsleep.elf"
    with elf_path.open("rb") as f:
        symtab = ELFFile(f).get_section_by_name(".symtab")
        for s in symtab.iter_symbols():
            if s.name == name:
                return int(s["st_value"])
    raise RuntimeError(f"{name} symbol not found in {elf_path}")


def read_diag(g: vq.GDB, diag_va: int) -> dict:
    raw = g.rmem(diag_va, 32)
    magic, press, attempts, ok_cnt, rc, mode, gate, eco = struct.unpack("<8I", raw)
    assert magic == 0x504C5351, f"Bad QsleepDiagState magic 0x{magic:08X} @ 0x{diag_va:08X}"
    return {
        "press": press,
        "attempts": attempts,
        "ok_count": ok_cnt,
        "rc": rc,
        "mode": mode,
        "gate": gate,
        "eco": eco,
    }


def set_screen(g: vq.GDB, kind: str = "liveview") -> None:
    if kind == "liveview":
        g.wmem(VA_GUI_SCREEN_ID, struct.pack("<H", 0x1001))
        g.wmem(VA_GUI_LV_ACTIVE, struct.pack("<I", 1))
        g.wmem(VA_GUI_DISP_EN,   b"\x01")
        g.wmem(VA_GUI_DISP_SUPP, struct.pack("<I", 0))
        g.wmem(VA_UI_MODE_REC,   struct.pack("<I", 1))
        g.wmem(VA_UI_MODE_BUSY,  struct.pack("<I", 0))
        g.wmem(VA_LV_DISP_MODE,  b"\x00")
    elif kind == "menu":
        g.wmem(VA_GUI_SCREEN_ID, struct.pack("<H", 0x7001))
        g.wmem(VA_UI_MODE_BUSY,  struct.pack("<I", 1))
    elif kind == "playback":
        g.wmem(VA_GUI_SCREEN_ID, struct.pack("<H", 0x3001))
        g.wmem(VA_UI_MODE_REC,   struct.pack("<I", 2))
        g.wmem(VA_LV_DISP_MODE,  b"\x02")
    else:
        raise ValueError(f"Unknown screen kind: {kind}")


def set_tick(g: vq.GDB, ms: int) -> None:
    g.wmem(VA_RTOS_TICK, struct.pack("<I", ms & 0xFFFFFFFF))


def make_qsleep_env(g: vq.GDB, base_h: dict) -> tuple[dict, dict]:
    st = {
        "gate_ret": 9,
        "busy_ret": 0,
        "poff_calls": [],
        "timer_stop_calls": [],
        "timer_reset_calls": 0,
        "eco_5min_calls": 0,
        "disp_supp_calls": [],
        "disp_mon_off_calls": [],
        "lv_standby_calls": 0,
        "lv_standby_exit_calls": 0,
        "eye_seen_bytes": [],
        "ui_flag_set_calls": [],
        "ui_flag_post_calls": [],
        "phys_orig_pkts": [],
        "fs_events": [],
    }

    def init_hw_ram(eco0: int = 1, eco1: int = 1, phys_sw: int = 1,
                    poff_reason: int = 0, sleep_lvf: int = 0, tick_ms: int = 1000) -> None:
        g.wmem(VA_ECO_STATE_BASE, bytes([eco0 & 0xFF, eco1 & 0xFF, 1, 0]))
        g.wmem(VA_DISP_MON_MASK,  struct.pack("<H", 0))
        g.wmem(VA_LV_STANDBY_VAR, bytes([0]))
        g.wmem(VA_PREV_EYE_BYTE,  bytes([0]))
        g.wmem(VA_PHYS_PWR_SW,    struct.pack("<I", phys_sw))
        g.wmem(VA_POFF_REASON,    struct.pack("<I", poff_reason))
        g.wmem(VA_SLEEP_LVF_FLAG, struct.pack("<H", sleep_lvf))
        set_tick(g, tick_ms)
        set_screen(g, "liveview")

    st["init_hw_ram"] = init_hw_ram

    orig_open = base_h[0x067DC0D4]

    def h_fs_open(g_: vq.GDB) -> None:
        rel_ptr = g_.rreg(2)
        raw = g_.rmem(rel_ptr, 64)
        rel = raw.split(b"\x00", 1)[0].decode("ascii", "replace")
        st["fs_events"].append(("open", rel))
        orig_open(g_)

    def h_can_sleep(g_: vq.GDB) -> None:
        assert g_.rreg(0) == 9 and g_.rreg(1) == 0, f"Unexpected eco_can_sleep args ({g_.rreg(0)}, {g_.rreg(1)})"
        g_.wreg(0, st["gate_ret"])

    def h_busy_check(g_: vq.GDB) -> None:
        g_.wreg(0, st["busy_ret"])

    def h_poff_req(g_: vq.GDB) -> None:
        rsn = g_.rreg(0)
        st["poff_calls"].append(rsn)
        cur = struct.unpack("<I", g_.rmem(VA_POFF_REASON, 4))[0]
        g_.wmem(VA_POFF_REASON, struct.pack("<I", cur | rsn))

    def h_timer_stop(g_: vq.GDB) -> None:
        st["timer_stop_calls"].append(g_.rreg(0))

    def h_timer_reset(g_: vq.GDB) -> None:
        st["timer_reset_calls"] += 1
        g_.wmem(VA_ECO_STATE_BASE, bytes([1, 1, 1, 0]))

    def h_eco_5min(g_: vq.GDB) -> None:
        st["eco_5min_calls"] += 1

    def h_disp_supp(g_: vq.GDB) -> None:
        st["disp_supp_calls"].append((g_.rreg(0), g_.rreg(1)))

    def h_disp_mon_off(g_: vq.GDB) -> None:
        en, mask = g_.rreg(0), g_.rreg(1)
        st["disp_mon_off_calls"].append((en, mask))
        cur = struct.unpack("<H", g_.rmem(VA_DISP_MON_MASK, 2))[0]
        cur = (cur | mask) if en else (cur & ~mask)
        g_.wmem(VA_DISP_MON_MASK, struct.pack("<H", cur))

    def h_lv_standby(g_: vq.GDB) -> None:
        st["lv_standby_calls"] += 1
        g_.wmem(VA_LV_STANDBY_VAR, bytes([1]))

    def h_lv_standby_exit(g_: vq.GDB) -> None:
        st["lv_standby_exit_calls"] += 1
        g_.wmem(VA_LV_STANDBY_VAR, bytes([0]))

    def h_eye_tgt(g_: vq.GDB) -> None:
        pkt_va = g_.rreg(0)
        b = g_.rmem(pkt_va + 0x32, 1)[0]
        st["eye_seen_bytes"].append(b)

    def h_ui_flag_set(g_: vq.GDB) -> None:
        st["ui_flag_set_calls"].append(g_.rreg(0))

    def h_ui_flag_post(g_: vq.GDB) -> None:
        st["ui_flag_post_calls"].append(g_.rreg(0))

    h = dict(base_h)
    h.update({
        0x067DC0D4:         h_fs_open,
        VA_ECO_CAN_SLEEP:   h_can_sleep,
        VA_ECO_BUSY_CHECK:  h_busy_check,
        VA_POFF_REQUEST:    h_poff_req,
        VA_ECO_TIMER_STOP:  h_timer_stop,
        VA_ECO_TIMER_RESET: h_timer_reset,
        VA_ECO_5MIN_RESET:  h_eco_5min,
        VA_DISP_SUPPRESS:   h_disp_supp,
        VA_DISP_MON_OFF:    h_disp_mon_off,
        VA_LV_STANDBY_IN:   h_lv_standby,
        VA_LV_STANDBY_EX:   h_lv_standby_exit,
        VA_EYE_SENSOR_TGT:  h_eye_tgt,
        VA_UI_FLAG_SET:     h_ui_flag_set,
        VA_UI_FLAG_POST:    h_ui_flag_post,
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


def send_phys_pkt(g: vq.GDB, h: dict, held: int = 0, trig: int = 0, rep: int = 0, rel: int = 0) -> tuple[int, tuple[int, int, int, int]]:
    pkt = bytearray(0x58)
    struct.pack_into("<4I", pkt, 0, held, trig, rep, rel)
    g.wmem(MAIN_SP + 0x48, bytes(pkt))
    _, gate_rv = vq.run_thumb(g, 0x06642F5C, MAIN_SP, {0x06642F60}, h)
    post = struct.unpack("<4I", g.rmem(MAIN_SP + 0x48, 16))
    return gate_rv, post


def tick_heartbeat(g: vq.GDB, h: dict) -> None:
    vq.run_thumb(g, VA_UI_HEARTBEAT, MAIN_SP, {VA_UI_HEARTBEAT + 4}, h)


def boot_box(qb: vq.QemuBox, sd: dict[str, bytes], ledger_addr: int, diag_off: int,
             expect_loaded: int = 1, pre_boot_hook=None):
    g = qb.gdb
    g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
    g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
    g.bp(RET_TRAP)
    vq.enable_normal_mmu(g, trap=RET_TRAP)

    vg = vq.OpenVGCanvas(960, 640)
    base_h, _counts, _canvas = vq.make_hle(sd, vg)
    h, st = make_qsleep_env(g, base_h)
    st["init_hw_ram"]()

    if pre_boot_hook is not None:
        pre_boot_hook(g)

    for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E, VA_UI_HEARTBEAT + 4, VA_EYE_SENSOR_CALL + 4]:
        g.bp(a)

    g.wmem(0x0A003000, struct.pack("<II", 3, 1))
    vq.run_thumb(g, 0x064759C6, MAIN_SP, {0x064759CA}, h, r0=0x0A003000)
    led = vq.read_ledger(g, ledger_addr)
    assert led["loaded_count"] == expect_loaded, f"Unexpected loaded_count={led['loaded_count']} (want {expect_loaded}): {led}"
    if expect_loaded == 1:
        assert led["trace"] == "Q", f"Boot trace mismatch: {led}"
        rec = led["records"][0]
        diag_va = rec["load_base"] + diag_off
        return g, h, st, rec, diag_va, vg
    return g, h, st, None, 0, vg


def main() -> None:
    ap = vq.add_common_qemu_args(
        argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for qsleep.s5p")
    )
    args = ap.parse_args()
    t0 = time.perf_counter()

    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    fw_bin = args.firmware
    mod_bin = args.mod_bin
    qsleep_bin = args.mods_dir / "qsleep.s5p"
    qsleep_bytes = qsleep_bin.read_bytes()

    assert "一键休眠".encode("utf-8") in qsleep_bytes
    assert "立即真休眠".encode("utf-8") in qsleep_bytes
    assert "5秒延迟休眠".encode("utf-8") in qsleep_bytes
    assert "仅关屏待机".encode("utf-8") in qsleep_bytes

    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    ui_state_addr = int(exp["g_ui_state"], 16)
    unload_fn = int(exp["s5_plugin_unload"], 16) | 1
    diag_off = find_elf_sym(args.mod_manifest, "g_qsleep_diag")

    with tempfile.TemporaryDirectory(prefix="s5-qsleep-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(fw_bin), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)

        loads = [
            (unpack_dir / "03_program.bin",   0x06280000),
            (unpack_dir / "05_postboot1.bin", 0x07267000),
            (unpack_dir / "07_postboot3.bin", 0x07707000),
        ]
        sd_base = {
            "A:\\S5_DK.BIN":        mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT":   b"qsleep.s5p\n",
            "A:\\MODS\\qsleep.s5p": qsleep_bytes,
        }

        # ------------------------------------------------------------------
        # Test 1: Boot, Footprint, Menu/Playback Passthrough, OpenVG UI & KV Save
        # ------------------------------------------------------------------
        sd_kv = dict(sd_base)
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_1_ui") as qb:
            g, h, st, rec, diag_va, vg = boot_box(qb, sd_kv, ledger_addr, diag_off)
            arena_sz = rec["payload_size"] + rec["bss_size"]
            assert arena_sz < 8192 and rec["bss_size"] < 128, f"Unexpected footprint: {rec}"
            assert read_diag(g, diag_va)["rc"] == QSLEEP_RC_IDLE

            # Menu & Playback scopes MUST pass DISP straight through untouched!
            for scope_kind in ("menu", "playback"):
                set_screen(g, scope_kind)
                gate_rv, post = send_phys_pkt(g, h, held=K_DISP, trig=K_DISP)
                assert gate_rv == 0 and post[1] == K_DISP, f"DISP was wrongly consumed in {scope_kind}: rv={gate_rv}, post={post}"
                tick_heartbeat(g, h)
                assert st["poff_calls"] == [] and read_diag(g, diag_va)["press"] == 0

            # Open Luminol UI, render OpenVG, cycle Trigger (Short->Long->Short) & Mode (0->1) & save KV
            set_screen(g, "liveview")
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            send_ui_key(g, h, 0)
            vq.run_thumb(g, 0x064C3CDA, MAIN_SP, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            px = int(np.sum(np.max(vg.fb[:, :, :3], axis=2) > 0.1))
            u = vq.read_ui_state(g, ui_state_addr)
            assert px > 10000 and u["vg_err_cnt"] == 0, f"OpenVG render failed: px={px}, u={u}"
            # Navigate down to row 2 (Mode) and toggle 0 -> 1 (5s Delay), then close to persist KV
            send_ui_key(g, h, K_DOWN); send_ui_key(g, h, 0)
            send_ui_key(g, h, K_DOWN); send_ui_key(g, h, 0)
            send_ui_key(g, h, K_CENTER); send_ui_key(g, h, 0)
            send_ui_key(g, h, K_Q_MENU, expect_rv=1); send_ui_key(g, h, 0, expect_rv=0)
            tick_heartbeat(g, h)
            assert "A:\\S5_UD_A.BIN" in sd_kv and "A:\\S5_UD_B.BIN" not in sd_kv and "A:\\S5_UD_T.BIN" not in sd_kv, \
                f"Single-file KV not saved on async flush: {list(sd_kv.keys())}"
            print(f"[PASS] QEMU Test 1 (Boot, Menu/Playback Passthrough, OpenVG, KV): arena={arena_sz} B (.bss={rec['bss_size']} B), vg_px={px}")

        # ------------------------------------------------------------------
        # Test 2: Mode 0 Instant True Sleep (REAL stock 0x06844BEE -> 0x068449A6 -> 0x066C1486(8))
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_2_instant") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_base), ledger_addr, diag_off)
            st["init_hw_ram"](eco0=1, eco1=1, phys_sw=1, poff_reason=0, sleep_lvf=0, tick_ms=1000)
            st["phys_orig_pkts"].clear()

            # Short-press DISP in LiveView -> consumed cleanly; NO synchronous sleep inside key dispatch!
            gate_rv, post = send_phys_pkt(g, h, held=K_DISP, trig=K_DISP)
            assert gate_rv == 1 and (post[1] & K_DISP) == 0, \
                f"DISP press was not consumed in LiveView: rv={gate_rv}, post={post}"
            assert st["poff_calls"] == [], "Sleep must be deferred to heartbeat, not synchronous!"

            # Tick uiTSK heartbeat -> deferred job executes REAL stock 0x06844BEE -> 0x068449A6 -> 0x066C1486(8)!
            tick_heartbeat(g, h)
            eco0_after = g.rmem(VA_ECO_STATE_BASE, 1)[0]
            lvf_flag = struct.unpack("<H", g.rmem(VA_SLEEP_LVF_FLAG, 2))[0]
            d = read_diag(g, diag_va)
            assert st["poff_calls"] == [8], f"Expected 0x066C1486(8), got {st['poff_calls']}"
            assert eco0_after == 5, f"Expected eco_state==5 (committed sleep), got {eco0_after}"
            assert lvf_flag == 1, f"Expected [0x062B5C4C]==1 (fast LVF sleep flag), got {lvf_flag}"
            assert st["ui_flag_post_calls"] == [], "0x062B5C4C==1 should skip 0x068147B8(0x23)!"
            assert d["rc"] == QSLEEP_RC_SLEEP_IMM and d["ok_count"] == 1 and d["press"] == 1
            print(f"[PASS] QEMU Test 2 (Instant True Sleep via REAL stock 0x06844BEE -> 0x066C1486(8)): eco={eco0_after}, lvf_flag={lvf_flag}")

        # ------------------------------------------------------------------
        # Test 3: Safety Guards (Gate Blocked, Busy, Switch OFF, Active POFF, Already Sleeping, Debounce)
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_3_guards") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_base), ledger_addr, diag_off)
            t_ms = 2000

            # 3A: Gate blocked (e.g. recording / USB active -> 0x06844862 returns 0)
            st["init_hw_ram"](tick_ms=t_ms); st["gate_ret"] = 0; st["busy_ret"] = 0
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP); tick_heartbeat(g, h)
            assert read_diag(g, diag_va)["rc"] == QSLEEP_RC_SKIP_GATE and st["poff_calls"] == []

            # 3B: Debounce within 400 ms suppresses duplicate press_count
            t_ms += 100; set_tick(g, t_ms); st["gate_ret"] = 9
            prev_press = read_diag(g, diag_va)["press"]
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP); tick_heartbeat(g, h)
            assert read_diag(g, diag_va)["press"] == prev_press and st["poff_calls"] == []

            # 3C: Busy check blocked (0x066ABCDC returns 1)
            t_ms += 500; set_tick(g, t_ms); st["busy_ret"] = 1
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP); tick_heartbeat(g, h)
            d3c = read_diag(g, diag_va)
            assert d3c["rc"] == QSLEEP_RC_SKIP_BUSY and st["poff_calls"] == [], f"3C got {d3c}, poff={st['poff_calls']}"

            # 3D: Physical power switch OFF (0x08CA96AC bit 0 == 0)
            t_ms += 500; st["init_hw_ram"](phys_sw=0, tick_ms=t_ms); st["busy_ret"] = 0
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP); tick_heartbeat(g, h)
            assert read_diag(g, diag_va)["rc"] == QSLEEP_RC_SKIP_POFF and st["poff_calls"] == []

            # 3E: Power-off already in progress (reason != 0)
            t_ms += 500; st["init_hw_ram"](phys_sw=1, poff_reason=1, tick_ms=t_ms)
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP); tick_heartbeat(g, h)
            assert read_diag(g, diag_va)["rc"] == QSLEEP_RC_SKIP_POFF and st["poff_calls"] == []

            # 3F: Eco state already committed (eco0 == 5)
            t_ms += 500; st["init_hw_ram"](eco0=5, phys_sw=1, poff_reason=0, tick_ms=t_ms)
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP); tick_heartbeat(g, h)
            assert read_diag(g, diag_va)["rc"] == QSLEEP_RC_SKIP_ALREADY and st["poff_calls"] == []
            print("[PASS] QEMU Test 3 (All 6 Safety Guards: Gate/Debounce/Busy/SwitchOFF/ActivePOFF/AlreadySleeping)")

        # ------------------------------------------------------------------
        # Test 4: Mode 1 (5s Delay Sleep via KV Restore) + Release-Cancellation Prevention
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_4_delay5s") as qb:
            # Boot using sd_kv from Test 1 (Mode=1 persisted in KV!)
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_kv), ledger_addr, diag_off)
            st["init_hw_ram"](eco0=1, eco1=1, tick_ms=3000)

            # Press DISP and keep holding -> MUST NOT fire sleep yet!
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP)
            tick_heartbeat(g, h)
            assert st["ui_flag_set_calls"] == [] and read_diag(g, diag_va)["attempts"] == 0, \
                "5s Delay Sleep must wait for DISP release to avoid release-cancellation!"

            # Now release DISP -> consumed, schedules 20 ms settle
            gate_rv, post = send_phys_pkt(g, h, held=0, rel=K_DISP)
            assert gate_rv == 1 and (post[3] & K_DISP) == 0, \
                f"DISP release was not consumed: rv={gate_rv}, post={post}"

            # Advance SYSTIM +25 ms and tick heartbeat -> executes REAL stock 0x06844F66!
            set_tick(g, 3025)
            tick_heartbeat(g, h)
            eco0_after = g.rmem(VA_ECO_STATE_BASE, 1)[0]
            d = read_diag(g, diag_va)
            assert eco0_after == 4, f"Expected eco_state==4 from real stock 0x06844F66, got {eco0_after}"
            assert st["ui_flag_set_calls"] == [0x23], f"Expected UI 0x23 toast, got {st['ui_flag_set_calls']}"
            assert st["timer_stop_calls"] == [1], f"Expected Eco Timer #1 stop, got {st['timer_stop_calls']}"
            assert st["disp_supp_calls"] == [(1, 2)] and st["disp_mon_off_calls"] == [(0, 2)]
            assert d["rc"] == QSLEEP_RC_SLEEP_5S and d["ok_count"] == 1
            print("[PASS] QEMU Test 4 (KV-Restored Mode 1 5s Delay Sleep via REAL stock 0x06844F66 + Release Guard)")

        # ------------------------------------------------------------------
        # Test 5: Mode 2 (Soft Standby with native Auto-LVF-Off=0 -> REAL 0x06844CCA()==1) + Long-Press Mode
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_5_standby_lp") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_base), ledger_addr, diag_off)
            # Open UI: switch Mode 0 -> 2 (Screen Standby)
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            send_ui_key(g, h, 0)
            send_ui_key(g, h, K_DOWN); send_ui_key(g, h, 0)
            send_ui_key(g, h, K_DOWN); send_ui_key(g, h, 0)
            send_ui_key(g, h, K_CENTER); send_ui_key(g, h, 0)  # 0 -> 1
            send_ui_key(g, h, K_CENTER); send_ui_key(g, h, 0)  # 1 -> 2
            send_ui_key(g, h, K_Q_MENU, expect_rv=1); send_ui_key(g, h, 0, expect_rv=0)

            # Native Auto-LVF-Off menu is OFF (eco1 == 0)! Core s5_pwr MUST preserve eco1 == 0!
            st["init_hw_ram"](eco0=0, eco1=0, tick_ms=4000)
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP)
            send_phys_pkt(g, h, held=0, rel=K_DISP)
            set_tick(g, 4025)
            tick_heartbeat(g, h)

            eco_bytes = g.rmem(VA_ECO_STATE_BASE, 2)
            assert eco_bytes == b"\x02\x00", f"Expected Core s5_pwr eco_state=[2,0], got {list(eco_bytes)}"
            assert st["timer_stop_calls"] == [1]
            assert st["disp_mon_off_calls"] == [(1, 2)]
            assert st["lv_standby_calls"] == 1
            assert read_diag(g, diag_va)["rc"] == QSLEEP_RC_STANDBY

            # Verify Core s5_pwr EVF eye-sensor hook at 0x06642E30 masks pkt[0x32] bit 2 (0x04 -> 0x00)
            # while keeping unrelated bits (e.g. 0x10) intact!
            pkt_va = 0x0A008100
            pkt_buf = bytearray(0x60)
            pkt_buf[0x32] = 0x14
            g.wmem(pkt_va, bytes(pkt_buf))
            g.wmem(VA_PREV_EYE_BYTE, bytes([0x00]))
            vq.run_thumb(g, VA_EYE_SENSOR_CALL, MAIN_SP, {VA_EYE_SENSOR_CALL + 4}, h, r0=pkt_va)
            assert st["eye_seen_bytes"] == [0x10], f"EVF eye-sensor bit not suppressed: {st['eye_seen_bytes']}"

            # Now test DevLink hot-unload while in soft standby -> MUST wake display via Core s5_pwr_wake_standby!
            name_va = SCRATCH
            g.wmem(name_va, b"qsleep.s5p\x00")
            _, urc = vq.run_thumb(g, unload_fn, MAIN_SP, {RET_TRAP}, h, r0=name_va, lr=RET_TRAP)
            assert urc == 0 and st["timer_reset_calls"] == 1 and st["lv_standby_exit_calls"] == 1, \
                f"Expected hot-unload to wake soft standby! urc={urc}, resets={st['timer_reset_calls']}, exits={st['lv_standby_exit_calls']}"
            assert (1, 2) in st["disp_mon_off_calls"] and (0, 2) in st["disp_mon_off_calls"]
            print("[PASS] QEMU Test 5A (Core s5_pwr Soft Standby + EVF Suppression + Hot-Unload Wake Safety)")

        # 5B: Long-Press Trigger Mode (short DISP passes through; 550 ms hold sleeps!)
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_5b_longpress") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_base), ledger_addr, diag_off)
            # Switch Trigger: Short (0) -> Long (1), keep Mode = Instant Sleep (0)
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            send_ui_key(g, h, 0)
            send_ui_key(g, h, K_DOWN); send_ui_key(g, h, 0)      # row 1: Key Trigger
            send_ui_key(g, h, K_CENTER); send_ui_key(g, h, 0)    # Short -> Long
            send_ui_key(g, h, K_Q_MENU, expect_rv=1); send_ui_key(g, h, 0, expect_rv=0)

            st["init_hw_ram"](tick_ms=5000)
            # Short tap (100 ms): DISP press MUST pass through to native firmware!
            gate_rv, post = send_phys_pkt(g, h, held=K_DISP, trig=K_DISP)
            assert gate_rv == 0 and post[1] == K_DISP, f"Short tap should pass through in Long-Press mode: rv={gate_rv}, post={post}"
            set_tick(g, 5100)
            send_phys_pkt(g, h, held=0, rel=K_DISP)
            tick_heartbeat(g, h)
            assert st["poff_calls"] == []

            # Long press (550 ms): starts tracking at 5500, crosses 500 ms threshold at 6050 -> sleeps!
            set_tick(g, 5500)
            send_phys_pkt(g, h, held=K_DISP, trig=K_DISP)
            set_tick(g, 6050)
            send_phys_pkt(g, h, held=K_DISP, trig=0)
            tick_heartbeat(g, h)
            assert st["poff_calls"] == [8] and read_diag(g, diag_va)["rc"] == QSLEEP_RC_SLEEP_IMM
            print("[PASS] QEMU Test 5B (Long-Press Mode: Short DISP Passthrough + 550ms Hold Instant Sleep)")

        # ------------------------------------------------------------------
        # Test 6: Manual "Sleep Now" Action, dram_sleep Pure-RAM Teardown, & Fingerprint Fail-Closed
        # ------------------------------------------------------------------
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_6_manual_poff") as qb:
            g, h, st, _rec, diag_va, _vg = boot_box(qb, dict(sd_base), ledger_addr, diag_off)
            st["init_hw_ram"](tick_ms=7000)
            # Open menu, go down 4 rows to "Sleep Now" (item 5), press CENTER -> closes menu & sleeps after 150 ms
            vq.run_thumb(g, 0x0685942A, MAIN_SP, {0x0685942E}, h, r0=0, r1=1)
            send_ui_key(g, h, 0)
            for _ in range(4):
                send_ui_key(g, h, K_DOWN); send_ui_key(g, h, 0)
            send_ui_key(g, h, K_CENTER, expect_rv=1)
            set_tick(g, 7160)
            tick_heartbeat(g, h)
            assert st["poff_calls"] == [8] and read_diag(g, diag_va)["rc"] == QSLEEP_RC_SLEEP_IMM

            # Verify dram_sleep (S5_DEINIT_POWER_OFF) is 100% pure-RAM (0 FS I/O, 0 timer_reset calls)
            fs_before = len(st["fs_events"])
            resets_before = st["timer_reset_calls"]
            g.wmem(VA_POWER_OFF + 4, b"\x70\x47")  # bx lr stub after Core's inline hook returns
            vq.run_thumb(g, VA_POWER_OFF, MAIN_SP, {RET_TRAP}, h, lr=RET_TRAP)
            assert len(st["fs_events"]) == fs_before, f"Forbidden FS I/O during dram_sleep: {st['fs_events'][fs_before:]}"
            assert st["timer_reset_calls"] == resets_before, "Forbidden 0x06844DD4 call during POWER_OFF!"
            print("[PASS] QEMU Test 6 (Manual Sleep Now & dram_sleep Pure-RAM Teardown)")

    print(f"[DONE] ALL 6/6 qsleep.s5p Cortex-A7 QEMU E2E TESTS PASSED in {time.perf_counter() - t0:.1f}s!")


if __name__ == "__main__":
    main()
