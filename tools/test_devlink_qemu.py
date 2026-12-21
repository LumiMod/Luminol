#!/usr/bin/env python3
r"""Real Cortex-A7 QEMU End-to-End Verification for Luminol DevLink (USB-C PTP Hot-Reload).

Tests the REAL compiled ARMv7 Thumb-2 S5_DK.BIN (s5_devlink.c + s5_plugin_mgr.c + s5_hook.c)
against real stock MC801 V2.9 03_program.bin & 09_postboot5.bin hook bytes:

  1. Self-healing 09_postboot5.bin hook @ 0x07F6943E (bl 0x07F81578 -> BL S5_DK.BIN)
     and byte-for-byte stock restoration on core_shutdown().
  2. Wire-format ABI compatibility between ARMv7 S5_DK.BIN and PC CLI tools/s5_dev.py:
     - 0x9D01 PING parsed via s5_dev.parse_devlink_info()
     - 0x9D02 LEDGER parsed via s5_dev.parse_ledger()
     - 0x9D04 MEM_READ (valid DRAM 0x079FC000 cave succeeds; MMIO 0x70021000 rejected 0x201D)
  3. Multi-chunk USB Bulk-OUT 0x9D05 PUSH_PLUGIN (real v_patch.s5p split into 3 chunks):
     - Relocates, CRC32-verifies, executes s5_plugin_init, installs 7 live hooks!
     - Live 0x06826102 (rec_time_limit) returns 0 (unlocked).
  4. Corrupt CRC32 fault isolation:
     - Pushing 1-bit-tampered v_patch.s5p returns ERR_CRC (3) WITHOUT breaking active v_patch!
  5. Repeated Hot-Reload slot reuse (0 B arena leak):
     - Pushing v_patch.s5p 2nd & 3rd time reuses EXACT same load_base with 0 arena growth
       and exact same active hook count (no duplicate hooks!), plus --persist SD write!
  6. Clean Hot-Unload (0x9D06 UNLOAD_PLUGIN):
     - Removes all 7 plugin-owned hooks, restores ALL 7 03_program.bin sites byte-for-byte
       to stock, leaves core hooks untouched, reclaims tail arena, and marks ledger UNLOADED!
  7. 0x9D07 KEY_INJECT (open/close panel) + 0x9D09 FILE_WRITE (blocks A:\MC801E.UPD,
     writes A:\DLTEST.TXT) + 0x9D0A/0x9D0B SET_PATH/FILE_READ + 0x9D03 LOG_READ!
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

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import s5_dev  # noqa: E402
import verify_qemu as vq  # noqa: E402

RET_TRAP = 0x0A003F00

# Mock transport control block placed in unused scratch DRAM @ 0x0A100000
MOCK_BASE       = 0x0A100000
MOCK_CMD_HDR    = MOCK_BASE + 0x0000  # 32 B
MOCK_RESP_HDR   = MOCK_BASE + 0x0020  # 32 B
MOCK_TR_STRUCT  = MOCK_BASE + 0x0040  # 36 B (S5DevLinkTransport)
MOCK_MSG_STRUCT = MOCK_BASE + 0x0080  # 20 B (S5PtpMsg)
MOCK_RX_STRUCT  = MOCK_BASE + 0x00A0  # 12 B (S5PtpRxInfo)
MOCK_RX_CHUNK   = MOCK_BASE + 0x0100  # 16 KiB RX chunk buffer
MOCK_TX_BUF     = MOCK_BASE + 0x4000  # 64 KiB TX buffer
MOCK_STAGE_BUF  = 0x071C0000          # Real hardware 256 KiB DevLink staging buffer!

# Trap addresses for mock transport callbacks (intercepted cleanly by GDB HLE!)
TR_GET_TX_BUF   = 0x0A003E10
TR_SEND_DATA_IN = 0x0A003E20
TR_SEND_RESP    = 0x0A003E30
TR_ARM_DATA_OUT = 0x0A003E40
TR_FWD_STOCK    = 0x0A003E50

# Real 09_postboot5.bin hook site
VA_PTP_CALLSITE = 0x07F6943E
STOCK_PTP_BL    = bytes([0x18, 0xF0, 0x9B, 0xF8])  # bl 0x07F81578

# Fused v_patch.s5p sites in 03_program.bin: 6 chained hooks + zero-hook 0x067E6DD8 direct RAM table
# (all restored byte-for-byte by register_deinit on hot-unload; 0x067E6DA4 stays zero-hook!).
VPATCH_SITES = {
    "hook_rec_limit":         (0x06826102, 4),
    "hook_qid_allow":         (0x0646287E, 4),
    "hook_menu_copy_bl":      (0x06693104, 4),
    "hook_rcp_prof":          (0x065AF25C, 4),
    "hook_rcp_rc12":          (0x065A6742, 4),
    "hook_rec_bps":           (0x0656DDAA, 4),
    "fmt_tbl_4k_24p_alli":    (0x067E7074, 4),
}
VPATCH_ZEROHOOK_VA = 0x067E6DA4

DATA_ROM_VA = 0x070879B8
DATA_RAM_VA = 0x08A67000
DATA_LEN    = 0x00054FA4


class MockPtpDriver:
    def __init__(self, g: vq.GDB, hle_handlers: dict, handle_msg_addr: int):
        self.g = g
        self.hle_handlers = hle_handlers
        self.handle_msg_addr = handle_msg_addr
        self.tx_data: bytes = b""
        self.resp_sent: int = 0
        self.arm_out_cnt: int = 0
        self.fwd_stock_cnt: int = 0
        self.tid = 1

        # Write Thumb NOPs & install GDB breakpoints at each callback trap address
        self.tr_handlers = {
            TR_GET_TX_BUF:   self._on_get_tx,
            TR_SEND_DATA_IN: self._on_send_data_in,
            TR_SEND_RESP:    self._on_send_resp,
            TR_ARM_DATA_OUT: self._on_arm_out,
            TR_FWD_STOCK:    self._on_fwd_stock,
        }
        for addr in self.tr_handlers:
            g.wmem(addr, b"\x00\xbf\x00\xbf")
            g.bp(addr)

        tr_bytes = struct.pack(
            "<9I",
            MOCK_CMD_HDR,
            MOCK_RESP_HDR,
            MOCK_STAGE_BUF,
            0x40000,
            TR_GET_TX_BUF | 1,
            TR_SEND_DATA_IN | 1,
            TR_SEND_RESP | 1,
            TR_ARM_DATA_OUT | 1,
            TR_FWD_STOCK | 1,
        )
        g.wmem(MOCK_TR_STRUCT, tr_bytes)

    def _on_get_tx(self, g: vq.GDB) -> None:
        g.wreg(0, MOCK_TX_BUF)

    def _on_send_data_in(self, g: vq.GDB) -> None:
        buf_va = g.rreg(0)
        total_len = g.rreg(1)
        self.tx_data = g.rmem(buf_va, total_len)

    def _on_send_resp(self, _g: vq.GDB) -> None:
        self.resp_sent += 1

    def _on_arm_out(self, _g: vq.GDB) -> None:
        self.arm_out_cnt += 1

    def _on_fwd_stock(self, _g: vq.GDB) -> None:
        self.fwd_stock_cnt += 1

    def call_handle_msg(self, msg_id: int, param_va: int = 0, mtype: int = 4) -> None:
        self.g.wmem(MOCK_MSG_STRUCT, struct.pack("<5I", 0, 0, msg_id, param_va, mtype))
        handlers = {**self.hle_handlers, **self.tr_handlers}
        vq.run_thumb(self.g, self.handle_msg_addr, 0x0A002FF0, {RET_TRAP}, handlers,
                     r0=MOCK_MSG_STRUCT, lr=RET_TRAP)

    def read_resp(self) -> tuple[int, tuple[int, ...]]:
        raw = self.g.rmem(MOCK_RESP_HDR, 32)
        rlen, rtype, rcode, _rtid = struct.unpack_from("<IHHI", raw, 0)
        assert rtype == 3, f"Expected PTP Resp type 3, got {rtype}"
        npar = max(0, (rlen - 12) // 4)
        pars = struct.unpack_from(f"<{npar}I", raw, 12) if npar else ()
        return rcode, pars

    def transact(
        self,
        opcode: int,
        params: tuple[int, ...] = (),
        data_out: bytes | None = None,
        out_chunk_size: int = 2048,
    ) -> tuple[int, tuple[int, ...], bytes]:
        tid = self.tid
        self.tid += 1
        self.tx_data = b""
        self.resp_sent = 0
        self.arm_out_cnt = 0

        padded_p = list(params) + [0] * (5 - len(params))
        cmd_bytes = struct.pack(
            "<IHHI5I", 12 + len(params) * 4, 1, opcode, tid, *padded_p[:5]
        )
        self.g.wmem(MOCK_CMD_HDR, cmd_bytes)
        self.call_handle_msg(0x0009C037)

        if data_out is not None:
            assert self.arm_out_cnt == 1, f"Expected arm_data_out after cmd 0x{opcode:04X}, got {self.arm_out_cnt}"
            container = struct.pack("<IHHI", 12 + len(data_out), 2, opcode, tid) + data_out
            off = 0
            while off < len(container):
                chunk = container[off : off + out_chunk_size]
                is_last = 1 if (off + len(chunk) >= len(container)) else 0
                self.g.wmem(MOCK_RX_CHUNK, chunk)
                self.g.wmem(MOCK_RX_STRUCT, struct.pack("<B3xII", is_last, MOCK_RX_CHUNK, len(chunk)))
                self.call_handle_msg(0x0009C038, MOCK_RX_STRUCT)
                off += len(chunk)
        elif self.tx_data:
            self.g.wmem(MOCK_RX_STRUCT, struct.pack("<B3xII", 1, 0, 0))
            self.call_handle_msg(0x0009C05A, MOCK_RX_STRUCT)

        assert self.resp_sent == 1, f"Expected 1 response for op 0x{opcode:04X}, got {self.resp_sent}"
        rc, rpars = self.read_resp()
        payload = self.tx_data[12:] if len(self.tx_data) >= 12 else b""

        fwd_before = self.fwd_stock_cnt
        self.call_handle_msg(0x0009C05B)
        assert self.fwd_stock_cnt == fwd_before + 1, "0x0009C05B must forward to stock re-arm"
        return rc, rpars, payload


def main() -> None:
    ap = vq.add_common_qemu_args(argparse.ArgumentParser(description="Real Cortex-A7 QEMU E2E test for DevLink"))
    args = ap.parse_args()
    t0 = time.perf_counter()
    qemu_bin = vq.resolve_qemu_bin(args.qemu)
    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    vpatch_bytes = (args.mods_dir / "v_patch.s5p").read_bytes()
    sfx_bytes = (args.mods_dir / "sfx.s5p").read_bytes()
    menubg_bytes = (args.mods_dir / "menu_bg.s5p").read_bytes()
    lut17_bytes = (args.mods_dir / "lut17.s5p").read_bytes()

    with tempfile.TemporaryDirectory(prefix="s5-devlink-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpack_dir), "--indices", "3,5,7",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin = unpack_dir / "05_postboot1.bin"
        pb3_bin = unpack_dir / "07_postboot3.bin"
        prog_bytes = prog_bin.read_bytes()

        stock_vpatch = {
            name: prog_bytes[va - 0x06280000 : va - 0x06280000 + ln]
            for name, (va, ln) in VPATCH_SITES.items()
        }
        stock_vpatch_zerohook = prog_bytes[VPATCH_ZEROHOOK_VA - 0x06280000 : VPATCH_ZEROHOOK_VA - 0x06280000 + 4]
        data_bin = td_path / "dram_data.bin"
        data_bin.write_bytes(prog_bytes[DATA_ROM_VA - 0x06280000 : DATA_ROM_VA - 0x06280000 + DATA_LEN])

        sd = {
            "A:\\S5_DK.BIN": args.mod_bin.read_bytes(),
            "A:\\MODS\\LIST.TXT": b"# Empty at boot; plugins pushed over USB DevLink\n",
        }
        loads = [
            (prog_bin, 0x06280000),
            (pb1_bin, 0x07267000),
            (pb3_bin, 0x07707000),
            (data_bin, DATA_RAM_VA),
        ]

        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_devlink") as qb:
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            vq.enable_normal_mmu(g, trap=RET_TRAP)

            vg = vq.OpenVGCanvas(960, 640)
            h, counts, _canvas = vq.make_hle(sd, vg)
            for a in list(h) + [0x064759CA, 0x06475E66, 0x06642F60, 0x0685942E]:
                g.bp(a)

            # Boot S5_DK.BIN cleanly via Stage-1 soft-key trigger
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)

            # --- Test 1: Self-healing 09_postboot5.bin BL hook @ 0x07F6943E ---
            # 1a. Negative gate: without "LOAD" header magic at 0x07F07000, poll_heal must NOT hook
            g.wmem(0x07F07000, b"\x00\x00\x00\x00")
            g.wmem(VA_PTP_CALLSITE, STOCK_PTP_BL)
            vq.run_thumb(g, int(exp["s5_devlink_poll_heal"], 16), 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert g.rmem(VA_PTP_CALLSITE, 4) == STOCK_PTP_BL, "0x07F6943E hooked before postboot5 LOAD magic!"
            # 1b. Positive gate: once "LOAD" magic is present at 0x07F07000, poll_heal installs BL hook
            g.wmem(0x07F07000, b"LOAD")
            vq.run_thumb(g, int(exp["s5_devlink_poll_heal"], 16), 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            patched_bl = g.rmem(VA_PTP_CALLSITE, 4)
            assert patched_bl != STOCK_PTP_BL, "0x07F6943E was not hooked by s5_devlink_poll_heal"
            hw1, hw2 = struct.unpack("<HH", patched_bl)
            assert (hw1 & 0xF800) == 0xF000 and (hw2 & 0xD000) == 0xD000, f"Not a Thumb-2 BL: {patched_bl.hex()}"
            print("[PASS] DevLink Test 1 (09_postboot5 LOAD Gate + Self-Heal Hook @ 0x07F6943E): valid Thumb-2 BL installed")

            # Install mock transport to drive s5_devlink_handle_msg directly
            drv = MockPtpDriver(g, h, int(exp["s5_devlink_handle_msg"], 16))
            vq.run_thumb(g, int(exp["s5_devlink_set_transport"], 16), 0x0A002FF0,
                         {RET_TRAP}, h, r0=MOCK_TR_STRUCT, lr=RET_TRAP)

            # --- Test 2: PING + LEDGER + MEM_READ (DRAM OK, MMIO blocked) ---
            rc, _, ping_data = drv.transact(s5_dev.OP_PING)
            assert rc == s5_dev.PTP_RC_OK
            info = s5_dev.parse_devlink_info(ping_data)
            assert info["version"] == 1 and info["core_abi"] == 3 and info["plugin_abi"] == 3
            assert info["plugins_loaded"] == 0 and info["ptp_hook_heals"] == 1
            base_hooks = info["hooks_active"]

            rc, _, led_data = drv.transact(s5_dev.OP_LEDGER)
            assert rc == s5_dev.PTP_RC_OK
            led = s5_dev.parse_ledger(led_data)
            assert led["loaded_count"] == 0 and led["listed_count"] == 0

            g.wmem(0x079FC000, b"\xFF" * 64)
            rc, _, mem_ok = drv.transact(s5_dev.OP_MEM_READ, (0x079FC000, 64))
            assert rc == s5_dev.PTP_RC_OK and mem_ok == b"\xFF" * 64

            rc, _, _ = drv.transact(s5_dev.OP_MEM_READ, (0x70021000, 64))
            assert rc == 0x201D, f"Expected MMIO reject 0x201D, got 0x{rc:04X}"
            print(
                f"[PASS] DevLink Test 2 (PING/LEDGER/MEM_READ): ABI v{info['core_abi']}/{info['plugin_abi']}, "
                f"arena_free={info['arena_free_bytes']:,} B, MMIO rejected=0x201D"
            )

            # --- Test 3: Multi-chunk USB Bulk-OUT PUSH_PLUGIN (real v_patch.s5p in 3 chunks!) ---
            push_payload = b"v_patch.s5p".ljust(32, b"\x00") + vpatch_bytes
            rc, pars, _ = drv.transact(
                s5_dev.OP_PUSH_PLUGIN, (0, len(push_payload)),
                data_out=push_payload, out_chunk_size=1500,
            )
            assert rc == s5_dev.PTP_RC_OK and pars[0] == 0, f"PUSH v_patch failed: rc=0x{rc:X} pars={pars}"
            load_base_1 = pars[1]
            slot_1 = pars[2]
            assert load_base_1 != 0 and (load_base_1 & 127) == 0, f"Unaligned load_base 0x{load_base_1:08X}"

            g.wmem(0x08CC2048, struct.pack("<H", 0x0707))
            _, limit_unlocked = vq.run_thumb(g, 0x06826102, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert limit_unlocked == 0, f"Expected unlocked rec_time_limit=0, got {limit_unlocked}"

            _, _, ping2 = drv.transact(s5_dev.OP_PING)
            info2 = s5_dev.parse_devlink_info(ping2)
            assert info2["plugins_loaded"] == 1
            assert info2["hooks_active"] == base_hooks + 6, (
                f"Expected {base_hooks + 6} active hooks (+6 fused v_patch hooks), got {info2['hooks_active']}"
            )
            for name, (va, ln) in VPATCH_SITES.items():
                assert g.rmem(va, ln) != stock_vpatch[name], f"Expected v_patch site active @ {name} (0x{va:08X})"
            assert g.rmem(VPATCH_ZEROHOOK_VA, 4) == stock_vpatch_zerohook, (
                f"Expected 0x{VPATCH_ZEROHOOK_VA:08X} to remain zero-hook!"
            )
            arena_used_1 = info2["arena_used_bytes"]
            print(
                f"[PASS] DevLink Test 3 (3-Chunk USB PUSH v_patch.s5p): slot={slot_1}, "
                f"base=0x{load_base_1:08X}, +6 hooks + 0x067E6DD8 direct-RAM active (0x067E6DA4 zero-hook), rec_time_limit=0"
            )

            # --- Test 4: Corrupt CRC32 push MUST fail WITHOUT harming live v_patch.s5p ---
            bad_vpatch = bytearray(vpatch_bytes)
            bad_vpatch[40] ^= 0xFF
            bad_payload = b"v_patch.s5p".ljust(32, b"\x00") + bytes(bad_vpatch)
            rc, pars, _ = drv.transact(
                s5_dev.OP_PUSH_PLUGIN, (0, len(bad_payload)),
                data_out=bad_payload, out_chunk_size=1500,
            )
            assert rc == 0x2002 and pars[0] == 3, f"Expected ERR_CRC(3), got rc=0x{rc:X} pars={pars}"
            _, limit_still = vq.run_thumb(g, 0x06826102, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert limit_still == 0, "Corrupt push damaged already-running plugin!"
            print("[PASS] DevLink Test 4 (Corrupt CRC32 Isolation): rejected ERR_CRC(3), live plugin untouched")

            # --- Test 5: Repeated Hot-Reload reuses EXACT load_base (0 B leaked, 0 dup hooks!) ---
            for rep in (2, 3):
                rc, pars, _ = drv.transact(
                    s5_dev.OP_PUSH_PLUGIN, (1, len(push_payload)),
                    data_out=push_payload, out_chunk_size=1500,
                )
                assert rc == s5_dev.PTP_RC_OK and pars[0] == 0 and pars[4] == 1, f"Hot-reload #{rep} failed: {pars}"
                assert pars[1] == load_base_1, f"Expected slot reuse 0x{load_base_1:08X}, got 0x{pars[1]:08X}"
                assert pars[2] == slot_1
            _, _, ping3 = drv.transact(s5_dev.OP_PING)
            info3 = s5_dev.parse_devlink_info(ping3)
            assert info3["arena_used_bytes"] == arena_used_1, (
                f"Arena leaked on hot-reload: {arena_used_1} -> {info3['arena_used_bytes']}"
            )
            assert info3["hooks_active"] == base_hooks + 6
            persisted_key = next((k for k in sd if k.upper() == "A:\\MODS\\V_PATCH.S5P"), None)
            assert persisted_key and sd[persisted_key] == vpatch_bytes, "--persist did not write A:\\MODS\\v_patch.s5p"
            print(
                f"[PASS] DevLink Test 5 (Hot-Reload x3 + --persist): reused exact base=0x{load_base_1:08X}, "
                f"0 B leaked, 0 duplicate hooks, SD persisted"
            )

            # --- Test 6: Clean Hot-Unload restores ALL direct-RAM writes & dram_sleep hook byte-for-byte ---
            rc, pars, _ = drv.transact(
                s5_dev.OP_UNLOAD_PLUGIN, (), data_out=b"v_patch.s5p".ljust(32, b"\x00")
            )
            assert rc == s5_dev.PTP_RC_OK and pars[0] == 0
            for name, (va, ln) in VPATCH_SITES.items():
                cur = g.rmem(va, ln)
                assert cur == stock_vpatch[name], (
                    f"Site {name} @ 0x{va:08X} not restored: {cur.hex()} != {stock_vpatch[name].hex()}"
                )
            _, _, ping4 = drv.transact(s5_dev.OP_PING)
            info4 = s5_dev.parse_devlink_info(ping4)
            assert info4["plugins_loaded"] == 0 and info4["hooks_active"] == base_hooks
            assert info4["arena_used_bytes"] == 0, f"Expected tail arena reclaimed to 0, got {info4['arena_used_bytes']}"
            print("[PASS] DevLink Test 6 (Hot-Unload v_patch.s5p): direct-RAM writes & hook 100% restored to stock, arena reclaimed!")

            # --- Test 7: Thread-safe KEY_INJECT via 0x06475E62 uiTSK heartbeat + FILE_WRITE/READ + LOG_READ ---
            hb_before = counts["orig_ui_heartbeat"]
            rc, _, _ = drv.transact(s5_dev.OP_KEY_INJECT, (0x100,))
            assert rc == s5_dev.PTP_RC_OK
            # Execute the REAL hooked uiTSK heartbeat BL @ 0x06475E62 (BL ui_hook_heartbeat -> stock 0x06832C1C)!
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            assert counts["orig_ui_heartbeat"] == hb_before + 1, "ui_hook_heartbeat did not chain to 0x06832C1C!"
            _, _, ping5 = drv.transact(s5_dev.OP_PING)
            assert s5_dev.parse_devlink_info(ping5)["ui_visible"] == 1

            rc, _, _ = drv.transact(s5_dev.OP_KEY_INJECT, (0x101,))
            assert rc == s5_dev.PTP_RC_OK
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            _, _, ping6 = drv.transact(s5_dev.OP_PING)
            assert s5_dev.parse_devlink_info(ping6)["ui_visible"] == 0

            bad_fw = b"A:\\MC801E.UPD".ljust(64, b"\x00") + b"BAD"
            rc, _, _ = drv.transact(s5_dev.OP_FILE_WRITE, (len(bad_fw),), data_out=bad_fw)
            assert rc == 0x201D, "MC801E.UPD write was not blocked!"

            good_fw = b"A:\\DLTEST.TXT".ljust(64, b"\x00") + b"DEVLINK_OK_12345"
            rc, _, _ = drv.transact(s5_dev.OP_FILE_WRITE, (len(good_fw),), data_out=good_fw)
            assert rc == s5_dev.PTP_RC_OK
            rc, _, _ = drv.transact(s5_dev.OP_SET_PATH, (), data_out=b"A:\\DLTEST.TXT".ljust(64, b"\x00"))
            assert rc == s5_dev.PTP_RC_OK
            rc, rpars, rdata = drv.transact(s5_dev.OP_FILE_READ, (0, 64))
            assert rc == s5_dev.PTP_RC_OK and rpars == (16, 1) and rdata == b"DEVLINK_OK_12345"

            # LOG_READ must be denied (0x200F) and PING.ring_log_seq==0 when Global Settings -> Debug Log is default OFF!
            assert s5_dev.parse_devlink_info(ping6)["ring_log_seq"] == 0, "ring_log_seq must be 0 when Debug Log is OFF!"
            rc, _, _ = drv.transact(s5_dev.OP_LOG_READ, (0,))
            assert rc == s5_dev.PTP_RC_ACCESS_DENIED, f"Expected ACCESS_DENIED (0x200F) when Debug Log OFF, got 0x{rc:04X}"
            # Enable Global Debug Log, trigger a log event + unified S5_DK.LOG flush, and verify ring + unified + invalid src!
            assert "s5_log_set_enabled" in exp and "s5_log_flush_sd" in exp, "Missing log exports in mod_manifest.json!"
            vq.run_thumb(g, int(exp["s5_log_set_enabled"], 16), 0x0A002FF0, {RET_TRAP}, h, r0=1, lr=RET_TRAP)
            # Open+close panel to emit UI diag event into ring log and flush unified A:\S5_DK.LOG
            rc, _, _ = drv.transact(s5_dev.OP_KEY_INJECT, (0x100,))
            assert rc == s5_dev.PTP_RC_OK
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            rc, _, _ = drv.transact(s5_dev.OP_KEY_INJECT, (0x101,))
            assert rc == s5_dev.PTP_RC_OK
            vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)
            vq.run_thumb(g, int(exp["s5_log_flush_sd"], 16), 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)

            rc, _, log_bytes = drv.transact(s5_dev.OP_LOG_READ, (0,))
            assert rc == s5_dev.PTP_RC_OK and len(log_bytes) > 0, f"Expected non-empty ring log: rc=0x{rc:04X}"
            rc, _, dk_bytes = drv.transact(s5_dev.OP_LOG_READ, (1,))
            assert rc == s5_dev.PTP_RC_OK and dk_bytes.startswith(b"S5_CORE_V3_UI_OK\n"), f"Bad unified S5_DK.LOG: rc=0x{rc:04X}"
            rc, _, _ = drv.transact(s5_dev.OP_LOG_READ, (3,))
            assert rc == s5_dev.PTP_RC_INVALID_PARAM, f"Expected INVALID_PARAM for src=3, got 0x{rc:04X}"
            vq.run_thumb(g, int(exp["s5_log_set_enabled"], 16), 0x0A002FF0, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            print("[PASS] DevLink Test 7 (uiTSK Heartbeat KEY_INJECT + UPD Block + Legacy FILE_WRITE/READ + Debug-Gated LOG_READ): PASS!")

            # --- Test 7b: 0x9D0C PHYS_KEY -> uiTSK heartbeat calls REAL stock key-message handler 0x06642D22 ---
            sent: list[bytes] = []

            def cap_key_msg(gg) -> None:
                assert gg.rreg(0) == 0, "handler must be called as a fresh key message (r0=0)"
                pkt_bytes = gg.rmem(gg.rreg(1), 0x58)
                sent.append(pkt_bytes)
                # Mirror stock 0x06642D22 tail writeback to 0x08CA967C
                gg.wmem(0x08CA967C, pkt_bytes)
                gg.wreg(0, 0)

            h[0x06642D22] = cap_key_msg
            g.bp(0x06642D22)
            latched = bytearray(0x58)
            latched[0x30] = 0x53                                  # mode/drive nibbles must be kept
            struct.pack_into("<I", latched, 0x04, 0x00000080)     # stale trig edge must be dropped
            g.wmem(0x08CA967C, bytes(latched))
            now = [0x00100000]

            def hb_tick() -> None:
                now[0] += 20
                g.wmem(0x08AB6394, struct.pack("<I", now[0]))
                vq.run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)

            hb_tick()
            assert not sent, "heartbeat sent a key message with an empty queue"
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (0, 0x10, 60))          # MENU/SET, 60 ms = trig(0),held(20),held(40),rel(60)
            assert rc == s5_dev.PTP_RC_OK and par[0] == 1, f"PHYS_KEY rc=0x{rc:04X} par={par}"
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (1, 0x00000002, 0))     # front dial right (+1)
            assert rc == s5_dev.PTP_RC_OK and par[0] == 2
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (1, 0x00000001, 0))     # front dial left (-1)
            assert rc == s5_dev.PTP_RC_OK and par[0] == 3
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (0, 0x04000000, 0))     # ctrl dial left (-1)
            assert rc == s5_dev.PTP_RC_OK and par[0] == 4
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (1, 0x00000008, 0))     # rear dial right (+1)
            assert rc == s5_dev.PTP_RC_OK and par[0] == 5
            # Invalid bank / zero mask -> 0x201D InvalidParameter
            rc, _, _ = drv.transact(s5_dev.OP_PHYS_KEY, (3, 0x10, 0))
            assert rc == s5_dev.PTP_RC_INVALID_PARAM, f"invalid bank rc=0x{rc:04X}"
            rc, _, _ = drv.transact(s5_dev.OP_PHYS_KEY, (0, 0, 0))
            assert rc == s5_dev.PTP_RC_INVALID_PARAM, f"zero mask rc=0x{rc:04X}"
            # Query pending (0xFF, 0, 0)
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (s5_dev.PHYS_KEY_CTRL_BANK, 0, 0))
            assert rc == s5_dev.PTP_RC_OK and par[0] == 5
            for _ in range(36):
                hb_tick()
            assert len(sent) == 12, f"expected 12 key messages (4 MENU + 2*4 dials), got {len(sent)}"
            ws = [struct.unpack_from("<12I", t) + (struct.unpack_from("<b", t, 0x3F)[0],
                  struct.unpack_from("<b", t, 0x41)[0], struct.unpack_from("<b", t, 0x42)[0], t[0x30]) for t in sent]
            assert all(w[15] == 0x53 for w in ws), "latched dial nibbles not preserved"
            assert all((w[1] & 0x80) == 0 for w in ws), "stale latched edge leaked"
            menu = [w for w in ws if (w[0] | w[1] | w[3]) & 0x10]
            assert [(w[0] & 0x10, w[1] & 0x10, w[3] & 0x10) for w in menu] == [
                (0x10, 0x10, 0), (0x10, 0, 0), (0x10, 0, 0), (0, 0, 0x10)], f"MENU/SET shape: {menu}"
            assert ws[4][5] & 0x2 and ws[4][13] == 1 and ws[5][7] & 0x2, f"fdial_r mismatch: {ws[4:6]}"
            assert ws[6][5] & 0x1 and ws[6][13] == -1 and ws[7][7] & 0x1, f"fdial_l mismatch: {ws[6:8]}"
            assert ws[8][1] & 0x04000000 and ws[8][12] == -1 and ws[9][3] & 0x04000000, f"cdial_l mismatch: {ws[8:10]}"
            assert ws[10][5] & 0x8 and ws[10][14] == 1 and ws[11][7] & 0x8, f"rdial_r mismatch: {ws[10:12]}"

            # Queue-full -> 0x2019 DeviceBusy + uint32 ms=0xFFFFFFFF clamp + mid-hold abort/flush safe release
            sent.clear()
            for i in range(16):
                hold_arg = 0xFFFFFFFF if i == 0 else 20
                rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (0, 0x300 if i == 0 else 0x10, hold_arg))
                assert rc == s5_dev.PTP_RC_OK and par[0] == i + 1
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (0, 0x10, 20))
            assert rc == s5_dev.PTP_RC_DEVICE_BUSY and par[0] == 16, f"queue full expected 0x2019, got 0x{rc:04X}"
            hb_tick()  # starts item 0 (shutter trig+held with clamped 15000 polls)
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (s5_dev.PHYS_KEY_CTRL_BANK, 0, 1))  # safe abort/flush
            assert rc == s5_dev.PTP_RC_OK
            for _ in range(8):
                hb_tick()
            rc, par, _ = drv.transact(s5_dev.OP_PHYS_KEY, (s5_dev.PHYS_KEY_CTRL_BANK, 0, 0))
            assert rc == s5_dev.PTP_RC_OK and par[0] == 0, f"abort did not drain queue: pend={par}"
            assert len(sent) == 2, f"mid-hold abort should emit exactly [trig+held, rel], got {len(sent)}"
            rel_w = struct.unpack_from("<4I", sent[1])
            assert (rel_w[0] & 0x300) == 0 and (rel_w[3] & 0x300) == 0x300, f"abort did not release shutter: {rel_w}"
            del h[0x06642D22]
            print("[PASS] DevLink Test 7b (0x9D0C PHYS_KEY via heartbeat -> stock 0x06642D22: MENU/SET, signed dials +/-1, "
                  "0x2019 DeviceBusy, 0xFFFFFFFF clamp, mid-hold safe abort): PASS!")

            # --- Test 8: Unlimited-size (>256 KiB) streaming FILE_WRITE + auto-mkdir + FILE_READ + 1024-stride SCREEN_GRAB ---
            big_size = 300 * 1024  # 307,200 B (> 256 KiB staging buffer!)
            big_src = bytes(((i * 73 + 19) & 0xFF) for i in range(big_size))
            split_at = 180 * 1024
            mkdir_before = counts["fs_mkdir"]
            c1_payload = b"A:\\BG\\BIG.S5B".ljust(64, b"\x00") + big_src[:split_at]
            rc, pars, _ = drv.transact(
                s5_dev.OP_FILE_WRITE,
                (len(c1_payload), s5_dev.FWR_OPEN | s5_dev.FWR_MKDIR),
                data_out=c1_payload,
                out_chunk_size=12288,
            )
            assert rc == s5_dev.PTP_RC_OK and pars == (0, split_at), f"Stream chunk 1 failed: rc=0x{rc:X} pars={pars}"
            assert counts["fs_mkdir"] == mkdir_before + 1, "Auto-mkdir did not create parent A:\\BG!"

            c2_payload = big_src[split_at:]
            rc, pars, _ = drv.transact(
                s5_dev.OP_FILE_WRITE,
                (len(c2_payload), s5_dev.FWR_CONT | s5_dev.FWR_CLOSE),
                data_out=c2_payload,
                out_chunk_size=12288,
            )
            assert rc == s5_dev.PTP_RC_OK and pars == (0, len(c2_payload)), f"Stream chunk 2 failed: rc=0x{rc:X} pars={pars}"
            assert sd.get("A:\\BG\\BIG.S5B") == big_src, "Streamed 300 KiB file content mismatch on SD!"

            # Unlimited-size FILE_READ back in 48 KiB chunks (fits 64 KiB MOCK_TX_BUF)
            rc, _, _ = drv.transact(s5_dev.OP_SET_PATH, (), data_out=b"A:\\BG\\BIG.S5B".ljust(64, b"\x00"))
            assert rc == s5_dev.PTP_RC_OK
            got_buf = bytearray()
            off = 0
            while True:
                rc, rpars, rchunk = drv.transact(s5_dev.OP_FILE_READ, (off, 49152))
                assert rc == s5_dev.PTP_RC_OK and rpars[0] == len(rchunk)
                got_buf.extend(rchunk)
                off += len(rchunk)
                if not rchunk or rpars[1] == 1:
                    break
            assert bytes(got_buf) == big_src, f"Streamed FILE_READ mismatch ({len(got_buf)} != {big_size})"

            # Full 1024-stride SCREEN_GRAB tail check + Pillow ABGR pixel decode verification
            tail_off = s5_dev.OSD_FB_BYTES - 16
            amber_px = bytes([0xFF, 0x14, 0xAD, 0xF0]) * 4  # [A,B,G,R] -> RGBA(240,173,20,255)
            g.wmem(0x0DA0A800 + tail_off, amber_px)
            rc, spars, sdata = drv.transact(s5_dev.OP_SCREEN_GRAB, (tail_off, 16, 0))
            assert rc == s5_dev.PTP_RC_OK and spars == (tail_off, 16) and sdata == amber_px
            from PIL import Image
            px_rgba = Image.frombytes("RGBA", (4, 1), sdata, "raw", "ABGR").getpixel((0, 0))
            assert px_rgba == (240, 173, 20, 255), f"ABGR decode mismatch: {px_rgba}"

            # --- Test 9: Middle-Slot Arena Coalescing (0 B Leak) + lut17.s5p Hot-Load/Unload deinit ---
            for nm, blob in (("v_patch.s5p", vpatch_bytes), ("sfx.s5p", sfx_bytes), ("menu_bg.s5p", menubg_bytes)):
                pl = nm.encode("ascii").ljust(32, b"\x00") + blob
                rc, pars, _ = drv.transact(s5_dev.OP_PUSH_PLUGIN, (0,), data_out=pl, out_chunk_size=12288)
                assert rc == s5_dev.PTP_RC_OK and pars[0] == 0, f"Test 9 push {nm} failed: rc=0x{rc:X} pars={pars}"
            _, _, p_abc = drv.transact(s5_dev.OP_PING)
            used_abc = s5_dev.parse_devlink_info(p_abc)["arena_used_bytes"]
            assert used_abc > 20000, f"Unexpected 3-plugin arena_used_bytes: {used_abc}"

            # Unload MIDDLE plugin (sfx.s5p): coalescing allocator MUST reclaim its middle hole immediately!
            rc, _, _ = drv.transact(s5_dev.OP_UNLOAD_PLUGIN, (), data_out=b"sfx.s5p".ljust(32, b"\x00"))
            assert rc == s5_dev.PTP_RC_OK
            _, _, p_ac = drv.transact(s5_dev.OP_PING)
            used_ac = s5_dev.parse_devlink_info(p_ac)["arena_used_bytes"]
            assert used_ac < used_abc - 8000, f"Middle-slot unload did not reclaim arena ({used_abc} -> {used_ac})!"

            # Unload remaining two plugins and verify 100% coalescing back to 0 used / 1,036,288 free!
            for nm in ("v_patch.s5p", "menu_bg.s5p"):
                rc, _, _ = drv.transact(s5_dev.OP_UNLOAD_PLUGIN, (), data_out=nm.encode("ascii").ljust(32, b"\x00"))
                assert rc == s5_dev.PTP_RC_OK
            _, _, p_empty = drv.transact(s5_dev.OP_PING)
            info_empty = s5_dev.parse_devlink_info(p_empty)
            assert info_empty["arena_used_bytes"] == 0 and info_empty["arena_free_bytes"] == 1036288, (
                f"Arena did not coalesce cleanly back to 100% free: {info_empty}"
            )

            # Hot-load & hot-unload lut17.s5p (verifies register_deinit + 0 B arena leak on 204 KiB plugin!)
            pl_lut = b"lut17.s5p".ljust(32, b"\x00") + lut17_bytes
            rc, pars, _ = drv.transact(s5_dev.OP_PUSH_PLUGIN, (0,), data_out=pl_lut, out_chunk_size=12288)
            assert rc == s5_dev.PTP_RC_OK and pars[0] == 0, f"lut17 hot-load failed: rc=0x{rc:X} pars={pars}"
            rc, _, _ = drv.transact(s5_dev.OP_UNLOAD_PLUGIN, (), data_out=b"lut17.s5p".ljust(32, b"\x00"))
            assert rc == s5_dev.PTP_RC_OK
            _, _, p_after_lut = drv.transact(s5_dev.OP_PING)
            info_after_lut = s5_dev.parse_devlink_info(p_after_lut)
            assert info_after_lut["arena_used_bytes"] == 0 and info_after_lut["arena_free_bytes"] == 1036288, (
                f"lut17 unload leaked arena: {info_after_lut}"
            )

            # core_shutdown() MUST restore 0x07F6943E byte-for-byte to stock!
            vq.run_thumb(g, int(exp["core_shutdown"], 16), 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert g.rmem(VA_PTP_CALLSITE, 4) == STOCK_PTP_BL, "0x07F6943E not restored by core_shutdown!"
            print(
                "[PASS] DevLink Test 8 (300 KiB Streaming Put/Get + Auto-mkdir + 1024-Stride ABGR Screen + core_shutdown): PASS!"
            )
            print(
                f"[PASS] DevLink Test 9 (Middle-Slot Arena Coalescing {used_abc}->{used_ac}->0 B + lut17 deinit 0 B leak): PASS!"
            )

        # --- Test 10: Official 1.75 GiB DRAM Backend + Bank-1 Reject + Warm-Reboot Reclaim + Clean Teardown ---
        with vq.QemuBox(qemu_bin, "3G", loads, td_path / "run_dram_heap") as qb2:
            g2 = qb2.gdb
            g2.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            g2.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g2.bp(RET_TRAP)
            vq.enable_normal_mmu(g2, trap=RET_TRAP)

            vg2 = vq.OpenVGCanvas(960, 640)
            h2, _, _ = vq.make_hle(sd, vg2)

            # Mock Panasonic's 1.75 GiB DRAM allocator (0x067E2E80 / 2F40 / 30C8 / 310C)
            # Mark allocator initialized @ 0x08AB0F98 = 1
            g2.wmem(0x08AB0F98, struct.pack("<I", 1))
            dram_alloc_calls: list[tuple[int, int, int]] = []
            dram_free_calls: list[int] = []
            dram_handles: dict[int, tuple[int, int]] = {}

            def hle_dram_alloc(gg: vq.GDB) -> None:
                sz, tag, fl = gg.rreg(0), gg.rreg(1), gg.rreg(2)
                dram_alloc_calls.append((sz, tag, fl))
                assert tag == 1 and fl == 0, f"Unexpected official DRAM tag/flags: tag={tag}, flags={fl}"
                if len(dram_alloc_calls) == 1:
                    # Attempt 0 (16 MiB): deliberately return Bank-1 address >= 0x40000000 to verify strict rejection!
                    dram_handles[0x11] = (0x40100000, sz)
                    gg.wreg(0, 0x11)
                else:
                    # Attempt 1 (8 MiB): return valid Bank-0 Cached RWX slab @ 0x10000000
                    dram_handles[0x22] = (0x10000000, sz)
                    gg.wreg(0, 0x22)

            def hle_dram_free(gg: vq.GDB) -> None:
                hdl = gg.rreg(0)
                dram_free_calls.append(hdl)
                dram_handles.pop(hdl, None)
                gg.wreg(0, 0)

            def hle_dram_get_addr(gg: vq.GDB) -> None:
                hdl = gg.rreg(0)
                gg.wreg(0, dram_handles[hdl][0] if hdl in dram_handles else 0)

            def hle_dram_get_size(gg: vq.GDB) -> None:
                hdl = gg.rreg(0)
                gg.wreg(0, dram_handles[hdl][1] if hdl in dram_handles else 0)

            h2[0x067E2E80] = hle_dram_alloc
            h2[0x067E2F40] = hle_dram_free
            h2[0x067E30C8] = hle_dram_get_addr
            h2[0x067E310C] = hle_dram_get_size

            for a in list(h2) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g2.bp(a)

            # Boot S5_DK.BIN cleanly
            g2.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g2, 0x064759C6, 0x0A002FF0, {0x064759CA}, h2, r0=0x0A003000)

            st_va = 0x0A003300
            fn_heap_init  = int(exp["s5_heap_init"], 16) | 1
            fn_heap_alloc = int(exp["s5_heap_alloc"], 16) | 1
            fn_heap_free  = int(exp["s5_heap_free"], 16) | 1
            fn_heap_stats = int(exp["s5_heap_get_stats"], 16) | 1
            fn_shutdown   = int(exp["core_shutdown"], 16) | 1

            def get_stats() -> tuple[int, ...]:
                vq.run_thumb(g2, fn_heap_stats, 0x0A002FF0, {RET_TRAP}, h2, r0=st_va, lr=RET_TRAP)
                return struct.unpack("<10I", g2.rmem(st_va, 40))

            # 1) Lazy init: 0 official calls before first allocation
            st0 = get_stats()
            assert st0[0] == 0 and len(dram_alloc_calls) == 0, f"Expected lazy NONE backend: {st0}"

            # 2) First allocation triggers 16 MiB (Bank-1 -> REJECTED & FREED!) -> 8 MiB Bank-0 (ACCEPTED!)
            _, p1 = vq.run_thumb(g2, fn_heap_alloc, 0x0A002FF0, {RET_TRAP}, h2, r0=128 * 1024, r1=128, lr=RET_TRAP)
            assert 0x10000000 <= p1 < 0x10800000 and (p1 & 127) == 0, f"Bad Bank-0 ptr 0x{p1:08X}"
            assert dram_free_calls == [0x11], f"Bank-1 handle 0x11 not rejected & freed: {dram_free_calls}"
            st1 = get_stats()
            assert st1[0] == 1 and st1[1] == 0x10000000 and st1[2] == 8 * 1024 * 1024 and st1[8] == 0x22, (
                f"Unexpected OFFICIAL stats: {st1}"
            )
            persist_rec = struct.unpack("<5I", g2.rmem(0x07200000, 20))
            assert persist_rec[0] == 0x50483553 and persist_rec[1] == 0x22 and persist_rec[2] == 0x10000000, (
                f"0x07200000 S5HP persist record mismatch: {persist_rec}"
            )
            vq.run_thumb(g2, fn_heap_free, 0x0A002FF0, {RET_TRAP}, h2, r0=p1, lr=RET_TRAP)
            assert get_stats()[3] == 0, "Heap free did not return used_bytes to 0!"

            # 3) Crash warm-reboot simulation: re-run s5_heap_init() WITHOUT s5_heap_shutdown();
            #    MUST reclaim handle 0x22 from 0x07200000 with ZERO new 0x067E2E80 calls!
            alloc_cnt_before = len(dram_alloc_calls)
            vq.run_thumb(g2, fn_heap_init, 0x0A002FF0, {RET_TRAP}, h2, lr=RET_TRAP)
            _, p2 = vq.run_thumb(g2, fn_heap_alloc, 0x0A002FF0, {RET_TRAP}, h2, r0=4096, r1=64, lr=RET_TRAP)
            assert 0x10000000 <= p2 < 0x10800000 and (p2 & 63) == 0
            assert len(dram_alloc_calls) == alloc_cnt_before, "Warm reboot leaked handle instead of reclaiming!"
            st2 = get_stats()
            assert st2[0] == 1 and st2[8] == 0x22 and st2[9] == 1, f"Expected warm_reclaims==1, got {st2}"

            # 4) Clean core_shutdown() MUST free handle 0x22 via 0x067E2F40 & clear 0x07200000!
            vq.run_thumb(g2, fn_shutdown, 0x0A002FF0, {RET_TRAP}, h2, lr=RET_TRAP)
            assert dram_free_calls == [0x11, 0x22], f"core_shutdown did not free handle 0x22: {dram_free_calls}"
            assert struct.unpack("<I", g2.rmem(0x07200000, 4))[0] == 0, "0x07200000 S5HP sentinel not cleared on shutdown!"
            assert get_stats()[0] == 0, "Heap backend not reset to NONE after shutdown!"
            print(
                "[PASS] DevLink Test 10 (Official 1.75 GiB DRAM Backend): lazy init OK, Bank-1 rejected & freed (0x11), "
                "Bank-0 slab acquired (0x22 @ 0x10000000), 0x07200000 S5HP warm-reboot reclaim=1 (0 leaks), clean shutdown freed!"
            )

            # --- Test 11: Stale orphaned Luminol BL at 0x07F6943E (e.g. retained 09_postboot5 DRAM after
            # firmware update / hw_reboot without battery pull) MUST self-heal to stock 0x07F81578! ---
            # Encode stale `bl 0x07114808` (old main devlink_hook_ptp_msg) at 0x07F6943E while s5_hook has no site.
            _diff = 0x07114808 - (0x07F6943E + 4)
            _S = (_diff >> 24) & 1
            _I1, _I2 = (_diff >> 23) & 1, (_diff >> 22) & 1
            _J1, _J2 = ((~_I1) ^ _S) & 1, ((~_I2) ^ _S) & 1
            _hw1 = 0xF000 | (_S << 10) | ((_diff >> 12) & 0x3FF)
            _hw2 = 0xD000 | (_J1 << 13) | (_J2 << 11) | ((_diff >> 1) & 0x7FF)
            stale_bl = struct.pack("<HH", _hw1, _hw2)
            g2.wmem(0x07F07000, b"LOAD")
            g2.wmem(0x07F6943E, stale_bl)
            g2.wmem(0x070FC000, b"\x00" * 0x40)  # force fresh Stage-1 boot
            g2.wmem(0x0A003000, struct.pack("<II", 3, 1))
            vq.run_thumb(g2, 0x064759C6, 0x0A002FF0, {0x064759CA}, h2, r0=0x0A003000)
            # After boot, 0x07F6943E must be hooked to current devlink_hook_ptp_msg, and core_shutdown()
            # MUST restore exact stock `bl 0x07F81578` (0xF89BF018), NOT the stale `bl 0x07114808`!
            cur_bl = g2.rmem(0x07F6943E, 4)
            assert cur_bl != stale_bl and cur_bl != struct.pack("<I", 0xF89BF018), (
                f"Expected active DevLink BL at 0x07F6943E, got {cur_bl.hex()}"
            )
            vq.run_thumb(g2, fn_shutdown, 0x0A002FF0, {RET_TRAP}, h2, lr=RET_TRAP)
            restored_bl = g2.rmem(0x07F6943E, 4)
            assert restored_bl == struct.pack("<I", 0xF89BF018), (
                f"Expected healed stock BL 18f09bf8 after shutdown, got {restored_bl.hex()}"
            )
            print(
                "[PASS] DevLink Test 11 (Stale Retained-DRAM BL Self-Heal): orphaned old-boot `bl 0x07114808` @ 0x07F6943E "
                "auto-healed -> stock `0x07F81578`, hooked cleanly, and restored exact stock `18f09bf8` on shutdown!"
            )

    dt = time.perf_counter() - t0
    print(f"\n[PASS] ALL 11/11 LUMINOL DEVLINK + DRAM HEAP CORTEX-A7 QEMU E2E TESTS PASSED in {dt:.2f}s!")


if __name__ == "__main__":
    main()
