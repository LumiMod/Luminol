#!/usr/bin/env python3
"""Cross-platform Panasonic Lumix DC-S5 (MC801 V2.90) USB Service Mode Deploy Tool.

Supports two identical-protocol transports (opcodes 0x5C, 0x9B, 0x9C):
  1. Real Hardware USB (04DA:2370, Interface 0 alt 0, Bulk OUT 0x01 / IN 0x82) via pyusb
     (works on Linux, macOS, and Windows with WinUSB/Zadig).
  2. Offline QEMU pvc03v out-of-band service socket (`--qemu-svc <unix_sock>` or
     `S5_QEMU_SVC=<path>`), requiring ZERO external dependencies.

Safety Design:
  - Strictly read-only by default: `exchange()` refuses opcode 0x9C unless
    explicitly called via `exchange_write()`.
  - Never flashes NAND, never injects/executes foreign ARM payloads in camera RAM.
  - `unlock-flash` requires:
      1) Exact confirmation token `--confirm UNLOCK_S5_V29`
      2) Verified 512 KiB live EEPROM backup manifest (`--backup-dir`) whose
         recomputed SHA-256s match `eeprom_backup_manifest.json`
      3) Confirmed MC801 V2.90 body version (`0x863B0000/02 == 0x0290`) and
         expected stock instruction at `0x866924F4` (`0x2102` or already `0x2104`)
  - Every RAM write is 2-byte aligned, uses read-modify-write (preserving sibling
    bytes/bits verified from V2.90 disassembly), and performs mandatory read-back
    verification.
  - Saves pre-unlock original halfwords to `unlock_snapshot.json` so `restore-ram`
    can revert volatile RAM byte-for-byte without rebooting.

Hardware Addresses (verified against MC801 V2.90 03_program.bin disassembly):
  - Body version: `0x863B0000`, `0x863B0002`, `0x863181E2` (0x0290)
  - Live EEPROM mirrors (512 KiB + 4 KiB eep_act):
      0x862A0000 (128 KiB) eep_ow_a
      0x862C0000 (128 KiB) eep_ow_b
      0x862E0000 (128 KiB) eep_adj   <-- unique per-body factory calibration!
      0x86300000 (128 KiB) eep_fix
      0x86320000 (  4 KiB) eep_act   (eep_act_a 2 KiB + eep_act_b 2 KiB)
  - Volatile RAM first-time unlock switches (Phase C only copies eep_fix sectors
    0xBF/0xFF, NOT sector 0xC0 where 0x1801A/0x1801C live, so NAND stays clean):
      0x8631801A u16 = 0x0001  (skip ECDSA check during first flash)
      0x8631801C u16 = 0x0001  (official 0x0681E99E menu version gate override ->
                                paired with Ver 3.0 shell `S5___V30.BIN` -> Ver 2.0 body)
      7 firmware-update menu grey-out flags (`0x066924F2..0x06692554`):
        0x88AA0DE4[7:0]  -> 0x00 (0x06475082 USB/service-mode lock)
        0x88CC0DCC[7:0]  -> 0x00 (0x06692508)
        0x88CC0DCA[15:8] -> 0x00 (0x06692510, byte at odd VA 0x88CC0DCB)
        0x88CC1C80 u32   -> 0x00000000 (0x0669251A)
        0x88CC1C7C u32   -> 0x00000000 (0x06692524)
        0x88CA96AC & 0x0300 -> 0x0000 (0x066419C2)
        0x88CC1DA0[7:0]  -> 0x00 (0x06692542)
      Menu item status byte & default opcode:
        0x88A749BE[7:0]  -> 0x04 (0x08A749BC + 2: 2=grey, 4=enabled)
        0x866924F4 u16   -> 0x2104 (orig 0x2102 `movs r1, #2` -> `movs r1, #4`)
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import socket
import struct
import sys
import time
from pathlib import Path
from typing import Any

VID = 0x04DA
PID = 0x2370
EP_OUT = 0x01
EP_IN = 0x82

BLOCK_FRAME_LEN = 1030
BLOCK_DATA_LEN = 1024
READ_OPCODES = frozenset({0x35, 0x38, 0x5C, 0x75, 0x9B})

EXPECTED_BODY_VER = 0x0290
CONFIRM_TOKEN = "UNLOCK_S5_V29"
MANIFEST_NAME = "eeprom_backup_manifest.json"
SNAPSHOT_NAME = "unlock_snapshot.json"

ADDR_BODY_VER_0 = 0x863B0000
ADDR_BODY_VER_1 = 0x863B0002
ADDR_MIN_VER = 0x863B0012
ADDR_EEP_FIX_VER = 0x863181E2
ADDR_SIG_SKIP = 0x8631801A
ADDR_VER_SKIP = 0x8631801C
ADDR_MENU_INSN = 0x866924F4
ORIG_MENU_INSN = 0x2102
UNLOCKED_MENU_INSN = 0x2104

EEPROM_LIVE_BASE = 0x862A0000
EEPROM_LIVE_SIZE = 512 * 1024  # 0x862A0000..0x8631FFFF
EEPROM_REGIONS = (
    ("eep_ow_a", 0x862A0000, 128 * 1024, "eep_ow_a_128k.bin", "Operational settings mirror A"),
    ("eep_ow_b", 0x862C0000, 128 * 1024, "eep_ow_b_128k.bin", "Operational settings mirror B"),
    ("eep_adj",  0x862E0000, 128 * 1024, "eep_adj_128k.bin",  "CRITICAL unique per-body factory sensor/WB/IBIS calibration"),
    ("eep_fix",  0x86300000, 128 * 1024, "eep_fix_128k.bin",  "Fixed factory config, model & persist-DB masks"),
    ("eep_act",  0x86320000,   4 * 1024, "eep_act_4k.bin",    "Actuator calibration mirrors (eep_act_a + eep_act_b)"),
)

# Each entry: (key, aligned_u16_addr, bit_mask, target_bits, description)
# All addresses are strictly 2-byte aligned; untouched bits outside `bit_mask` are preserved!
UNLOCK_OPS: tuple[tuple[str, int, int, int, str], ...] = (
    ("sig_skip_switch",   0x8631801A, 0xFFFF, 0x0001, "Volatile RAM ECDSA bypass (first flash only)"),
    ("ver_skip_switch",   0x8631801C, 0xFFFF, 0x0001, "Official 0x0681E99E menu version override (paired with S5___V30.BIN)"),
    ("gate1_usb_service", 0x88AA0DE4, 0x00FF, 0x0000, "Gate 1 (0x06475082): USB/service-mode lock byte"),
    ("gate2_flag_2c",     0x88CC0DCC, 0x00FF, 0x0000, "Gate 2 (0x06692508): 0x08CC0DA0+0x2C byte"),
    ("gate3_flag_2b",     0x88CC0DCA, 0xFF00, 0x0000, "Gate 3 (0x06692510): 0x08CC0DA0+0x2B (high byte of 0x88CC0DCA)"),
    ("gate4_wifi_lo",     0x88CC1C80, 0xFFFF, 0x0000, "Gate 4a (0x0669251A): 0x08CC1C80 u32 low halfword"),
    ("gate4_wifi_hi",     0x88CC1C82, 0xFFFF, 0x0000, "Gate 4b (0x0669251A): 0x08CC1C80 u32 high halfword"),
    ("gate5_bt_lo",       0x88CC1C7C, 0xFFFF, 0x0000, "Gate 5a (0x06692524): 0x08CC1C7C u32 low halfword"),
    ("gate5_bt_hi",       0x88CC1C7E, 0xFFFF, 0x0000, "Gate 5b (0x06692524): 0x08CC1C7C u32 high halfword"),
    ("gate6_status_bits", 0x88CA96AC, 0x0300, 0x0000, "Gate 6 (0x066419C2): 0x08CA96AC & 0x0300 mask"),
    ("gate7_flag_da0",    0x88CC1DA0, 0x00FF, 0x0000, "Gate 7 (0x06692542): 0x08CC1DA0 byte"),
    ("menu_item_state",   0x88A749BE, 0x00FF, 0x0004, "Menu item 0x08A749BC+2 status (2=grey -> 4=enabled)"),
    ("menu_default_insn", 0x866924F4, 0xFFFF, 0x2104, "0x066924F4 movs r1, #2 (0x2102) -> movs r1, #4 (0x2104)"),
)


def checksum(frame: bytes | bytearray) -> int:
    return sum(frame[1:-2]) & 0xFF


def build_0x5c(addr: int, length: int = BLOCK_DATA_LEN) -> bytes:
    if (addr & 0x3FF) != 0 or addr < 0 or addr + length > 0xFFFFFFFF or length != BLOCK_DATA_LEN:
        raise ValueError(f"0x5C read requires 1 KiB-aligned u32 address (got 0x{addr:08X}, len={length})")
    f = bytearray(BLOCK_FRAME_LEN)
    f[0] = 0x01
    f[1] = 0x00
    f[2] = 0xFF
    f[3] = 0x5C
    struct.pack_into("<II", f, 4, addr, addr + length)
    f[-2] = checksum(f)
    f[-1] = 0x00
    return bytes(f)


def build_0x9b(addr: int) -> bytes:
    if not (0 <= addr <= 0xFFFFFFFF):
        raise ValueError(f"address out of u32 range: 0x{addr:X}")
    f = bytearray(16)
    f[0] = 0x08
    f[1] = 0x00
    f[2] = 0xFF
    f[3] = 0x9B
    struct.pack_into("<I", f, 4, addr)
    f[14] = checksum(f)
    f[15] = 0x00
    return bytes(f)


def build_0x9c(addr: int, value: int) -> bytes:
    if not (0 <= addr <= 0xFFFFFFFF) or (addr & 1) != 0:
        raise ValueError(f"0x9C write requires 2-byte aligned u32 address (got 0x{addr:08X})")
    if not (0 <= value <= 0xFFFF):
        raise ValueError(f"0x9C value out of u16 range: 0x{value:X}")
    f = bytearray(16)
    f[0] = 0x08
    f[1] = 0x00
    f[2] = 0xFF
    f[3] = 0x9C
    struct.pack_into("<IH", f, 4, addr, value)
    f[14] = checksum(f)
    f[15] = 0x00
    return bytes(f)


def _validate_request(frame: bytes, allow_write: bool) -> tuple[int, int]:
    if len(frame) not in (16, BLOCK_FRAME_LEN):
        raise ValueError(f"unreviewed frame size: {len(frame)}")
    op = frame[3]
    if op == 0x9C:
        if not allow_write:
            raise RuntimeError("REFUSED: opcode 0x9C write blocked on read-only path")
    elif op not in READ_OPCODES:
        raise RuntimeError(f"REFUSED: opcode 0x{op:02X} is not allow-listed")
    if frame[-1] != 0 or frame[-2] != checksum(frame):
        raise RuntimeError("REFUSED: request checksum/terminator invalid")
    kind = frame[0]
    expected_len = BLOCK_FRAME_LEN if kind == 0x01 else 16
    if len(frame) != expected_len:
        raise ValueError(f"frame length {len(frame)} does not match kind 0x{kind:02X}")
    return kind, expected_len


def _validate_reply(reply: bytes, kind: int, expected_len: int) -> None:
    if len(reply) != expected_len:
        raise RuntimeError(f"short service reply: {len(reply)}/{expected_len}")
    if reply[0] != kind or reply[1] != 0x00 or reply[2] != 0xFF:
        raise RuntimeError(f"bad service reply header: {reply[:8].hex()}")
    if reply[-1] != 0x00 or reply[-2] != checksum(reply):
        raise RuntimeError(f"bad service reply checksum/terminator: {reply[:8].hex()}..{reply[-4:].hex()}")


class BaseServiceTransport:
    """Common read/write primitives on top of a concrete transport."""

    transport_name = "base"

    def open(self) -> "BaseServiceTransport":
        return self

    def close(self) -> None:
        pass

    def __enter__(self) -> "BaseServiceTransport":
        return self.open()

    def __exit__(self, *exc: Any) -> None:
        self.close()

    def exchange(self, frame: bytes, allow_write: bool = False) -> bytes:
        raise NotImplementedError

    def exchange_write(self, frame: bytes) -> bytes:
        return self.exchange(frame, allow_write=True)

    def read_block(self, addr: int) -> bytes:
        req = build_0x5c(addr)
        rep = self.exchange(req, allow_write=False)
        if rep[3] != 0x05:
            raise RuntimeError(f"0x5C read rejected at 0x{addr:08X}: {rep[:16].hex()}")
        data = rep[4:-2]
        if data == req[4:-2]:
            raise RuntimeError(f"0x5C buffer unchanged at 0x{addr:08X} (camera likely rejected read)")
        return data

    def read_bytes(self, addr: int, count: int, progress_cb=None) -> bytes:
        if count <= 0:
            return b""
        aligned = addr & ~0x3FF
        skip = addr - aligned
        total_aligned = ((skip + count + 1023) // 1024) * 1024
        out = bytearray()
        for off in range(0, total_aligned, 1024):
            cur = aligned + off
            out += self.read_block(cur)
            if progress_cb is not None:
                progress_cb(min(count, max(0, len(out) - skip)), count)
        return bytes(out[skip:skip + count])

    def read_halfword(self, addr: int) -> int:
        if (addr & 1) != 0:
            raise ValueError(f"halfword read requires 2-byte aligned address (got 0x{addr:08X})")
        req = build_0x9b(addr)
        rep = self.exchange(req, allow_write=False)
        if rep[3] != 0x36:
            raise RuntimeError(f"0x9B read rejected at 0x{addr:08X}: {rep.hex()}")
        return struct.unpack_from("<H", rep, 4)[0]

    def write_halfword(self, addr: int, value: int, verify: bool = True) -> int:
        req = build_0x9c(addr, value)
        rep = self.exchange_write(req)
        if rep[3] != 0x01 or any(rep[4:14]):
            raise RuntimeError(f"0x9C write rejected at 0x{addr:08X}=0x{value:04X}: {rep.hex()}")
        if verify:
            rb = self.read_halfword(addr)
            if rb != value:
                raise RuntimeError(
                    f"0x9C read-back mismatch at 0x{addr:08X}: wrote 0x{value:04X}, read 0x{rb:04X}"
                )
            return rb
        return value

    def rmw_halfword(self, addr: int, mask: int, target_bits: int) -> tuple[int, int]:
        """2-byte aligned read-modify-write preserving bits outside `mask`."""
        old_val = self.read_halfword(addr)
        new_val = (old_val & (~mask & 0xFFFF)) | (target_bits & mask)
        if new_val != old_val:
            self.write_halfword(addr, new_val, verify=True)
        return old_val, new_val


class QemuSvcTransport(BaseServiceTransport):
    """Zero-dependency transport over QEMU pvc03v out-of-band Unix socket."""

    transport_name = "qemu-svc"

    def __init__(self, sock_path: str, connect_timeout: float = 10.0, io_timeout: float = 5.0):
        self.sock_path = sock_path
        self.connect_timeout = connect_timeout
        self.io_timeout = io_timeout
        self._sock: socket.socket | None = None

    def open(self) -> "QemuSvcTransport":
        deadline = time.time() + self.connect_timeout
        last_err: Exception | None = None
        while True:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(self.io_timeout)
            try:
                s.connect(self.sock_path)
                self._sock = s
                return self
            except OSError as exc:
                last_err = exc
                s.close()
                if time.time() >= deadline:
                    raise RuntimeError(
                        f"Cannot connect to QEMU pvc03v service socket {self.sock_path!r}: {last_err}"
                    ) from exc
                time.sleep(0.1)

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self._sock.close()
            self._sock = None

    def _recv_exact(self, size: int) -> bytes:
        if self._sock is None:
            raise RuntimeError("QEMU pvc03v service socket is not open")
        out = bytearray()
        while len(out) < size:
            chunk = self._sock.recv(size - len(out))
            if not chunk:
                raise RuntimeError("QEMU pvc03v service socket closed unexpectedly")
            out += chunk
        return bytes(out)

    def exchange(self, frame: bytes, allow_write: bool = False) -> bytes:
        if self._sock is None:
            raise RuntimeError("QEMU pvc03v service socket is not open")
        kind, size = _validate_request(frame, allow_write)
        self._sock.sendall(frame)
        reply = self._recv_exact(size)
        _validate_reply(reply, kind, size)
        return reply


def _import_pyusb():
    try:
        import usb.core  # type: ignore
        import usb.util  # type: ignore
        return usb.core, usb.util
    except ImportError as exc:
        raise RuntimeError(
            "pyusb is required for real-hardware USB (04DA:2370) access.\n"
            "Install it with:  pip install pyusb\n"
            "  - Linux:   ensure libusb-1.0 is installed and udev grants access to 04da:2370 (or run with sudo)\n"
            "  - macOS:   brew install libusb && pip install pyusb\n"
            "  - Windows: bind 04DA:2370 Interface 0 to WinUSB via Zadig, install libusb-1.0.dll & pyusb\n"
            "Tip: for offline QEMU testing, pass --qemu-svc <socket> (zero external dependencies)."
        ) from exc


class UsbServiceTransport(BaseServiceTransport):
    """Cross-platform pyusb transport for real DC-S5 USB Service Mode (04DA:2370)."""

    transport_name = "usb-04da:2370"

    def __init__(self, serial: str | None = None, settle: float = 0.002, timeout_ms: int = 1500):
        self.serial = serial
        self.settle = settle
        self.timeout_ms = timeout_ms
        self._usb_core, self._usb_util = _import_pyusb()
        self.dev = None
        self._claimed = False
        self._intf_num = 0

    def open(self) -> "UsbServiceTransport":
        devs = list(self._usb_core.find(find_all=True, idVendor=VID, idProduct=PID) or [])
        if not devs:
            raise RuntimeError(
                "No Panasonic 04DA:2370 camera found.\n"
                "Enter USB Service Mode: Left drive dial -> Single, hold AF-ON + PLAY, power ON, connect USB.\n"
                "(Note: camera auto-powers off after ~4-7 minutes idle in service mode.)"
            )
        if self.serial:
            devs = [d for d in devs if getattr(d, "serial_number", None) == self.serial]
            if not devs:
                raise RuntimeError(f"No 04DA:2370 camera matching serial {self.serial!r}")
        if len(devs) != 1:
            raise RuntimeError(f"Expected 1 camera (04DA:2370), found {len(devs)}; pass --serial to select one")
        dev = devs[0]
        speed = getattr(dev, "speed", None)
        bcd_usb = getattr(dev, "bcdUSB", 0) or 0
        if (isinstance(speed, int) and speed >= 4) or bcd_usb >= 0x0300:
            print(
                "[WARN] USB 3.0 SuperSpeed detected (speed=%r, bcdUSB=0x%04X). "
                "DC-S5 service mode (04DA:2370) frequently resets on SuperSpeed; "
                "switch to a USB 2.0 cable or USB 2.0 port/hub if transfers fail." % (speed, bcd_usb),
                file=sys.stderr,
            )
        try:
            cfg = dev.get_active_configuration()
        except self._usb_core.USBError:
            dev.set_configuration(1)
            cfg = dev.get_active_configuration()
        intf = cfg[(0, 0)]
        try:
            if dev.is_kernel_driver_active(intf.bInterfaceNumber):
                dev.detach_kernel_driver(intf.bInterfaceNumber)
        except (NotImplementedError, self._usb_core.USBError):
            pass
        self._usb_util.claim_interface(dev, intf.bInterfaceNumber)
        self.dev = dev
        self._intf_num = intf.bInterfaceNumber
        self._claimed = True
        return self

    def close(self) -> None:
        if self.dev is not None:
            if self._claimed:
                try:
                    self._usb_util.release_interface(self.dev, self._intf_num)
                except self._usb_core.USBError:
                    pass
                self._claimed = False
            self._usb_util.dispose_resources(self.dev)
            self.dev = None

    def _prepare(self, index: int) -> None:
        if self.dev is None:
            raise RuntimeError("USB service device is not open")
        n = self.dev.ctrl_transfer(0x40, 0, 0, index, b"", timeout=self.timeout_ms)
        if n not in (0, None):
            raise RuntimeError(f"unexpected prepare({index}) reply length: {n}")

    def exchange(self, frame: bytes, allow_write: bool = False) -> bytes:
        if self.dev is None:
            raise RuntimeError("USB service device is not open")
        kind, size = _validate_request(frame, allow_write)
        try:
            self._prepare(0)
            written = self.dev.write(EP_OUT, frame, timeout=self.timeout_ms)
            if written != len(frame):
                raise RuntimeError(f"short USB bulk OUT: {written}/{len(frame)}")
            if self.settle > 0:
                time.sleep(self.settle)
            self._prepare(1)
            resp_type = bytes(self.dev.read(EP_IN, 1, timeout=self.timeout_ms))
            if resp_type != bytes([kind]):
                raise RuntimeError(f"unexpected USB response type {resp_type.hex()} (expected {kind:02x})")
            self._prepare(1)
            reply = bytes(self.dev.read(EP_IN, size, timeout=self.timeout_ms))
        except self._usb_core.USBError as exc:
            raise RuntimeError(
                f"USB service transfer failed: {exc}\n"
                "Tip: Connect via a USB 2.0 cable/port (USB 3.0 SuperSpeed resets 04DA:2370), "
                "and verify camera has not auto-powered off (4-7 min idle limit)."
            ) from exc
        _validate_reply(reply, kind, size)
        return reply


def open_transport(args: argparse.Namespace) -> BaseServiceTransport:
    qemu_sock = args.qemu_svc or os.environ.get("S5_QEMU_SVC")
    if qemu_sock:
        return QemuSvcTransport(sock_path=qemu_sock, connect_timeout=args.timeout)
    return UsbServiceTransport(serial=args.serial, settle=args.settle)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _non_trivial_bytes(data: bytes) -> int:
    return sum(1 for b in data if b not in (0x00, 0xFF))


def probe_camera(svc: BaseServiceTransport) -> dict[str, Any]:
    ver0 = svc.read_halfword(ADDR_BODY_VER_0)
    ver1 = svc.read_halfword(ADDR_BODY_VER_1)
    min_ver = svc.read_halfword(ADDR_MIN_VER)
    eep_ver = svc.read_halfword(ADDR_EEP_FIX_VER)

    fields: dict[str, Any] = {}
    for key, addr, mask, target, desc in UNLOCK_OPS:
        raw = svc.read_halfword(addr)
        fields[key] = {
            "addr": f"0x{addr:08X}",
            "mask": f"0x{mask:04X}",
            "raw": f"0x{raw:04X}",
            "masked": f"0x{raw & mask:04X}",
            "target": f"0x{target & mask:04X}",
            "unlocked": (raw & mask) == (target & mask),
            "desc": desc,
        }

    is_v29 = (ver0 == EXPECTED_BODY_VER and ver1 == EXPECTED_BODY_VER)
    menu_insn = int(fields["menu_default_insn"]["raw"], 16)
    menu_insn_known = menu_insn in (ORIG_MENU_INSN, UNLOCKED_MENU_INSN)
    all_unlocked = all(v["unlocked"] for v in fields.values())

    return {
        "transport": svc.transport_name,
        "body_ver_0": f"0x{ver0:04X}",
        "body_ver_1": f"0x{ver1:04X}",
        "min_ver": f"0x{min_ver:04X}",
        "eep_fix_ver": f"0x{eep_ver:04X}",
        "is_mc801_v29": is_v29,
        "menu_insn_known": menu_insn_known,
        "all_unlocked": all_unlocked,
        "fields": fields,
    }


EXPECTED_BACKUP_SIZES: dict[str, int] = {
    "eep_live_512k": EEPROM_LIVE_SIZE,
    "eep_ow_a": 128 * 1024,
    "eep_ow_b": 128 * 1024,
    "eep_adj": 128 * 1024,
    "eep_fix": 128 * 1024,
    "eep_act": 4 * 1024,
}

EEPROM_LIVE_SLICES: dict[str, tuple[int, int]] = {
    "eep_ow_a": (0x00000, 0x20000),
    "eep_ow_b": (0x20000, 0x40000),
    "eep_adj":  (0x40000, 0x60000),
    "eep_fix":  (0x60000, 0x80000),
}


def verify_backup_manifest(backup_dir: Path) -> tuple[bool, list[str], dict[str, Any] | None]:
    errors: list[str] = []
    backup_root = backup_dir.resolve()
    mpath = backup_root / MANIFEST_NAME
    if not mpath.is_file():
        return False, [f"Missing {mpath} — run `backup-eeprom --out-dir {backup_dir}` first!"], None

    try:
        manifest = json.loads(mpath.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return False, [f"Invalid manifest JSON {mpath}: {exc}"], None

    if manifest.get("schema_version") != 1:
        errors.append(f"Unsupported manifest schema_version: {manifest.get('schema_version')!r}")

    files = manifest.get("files")
    if not isinstance(files, dict):
        return False, ["Manifest missing 'files' dictionary"], manifest

    required_keys = ("eep_live_512k", "eep_adj", "eep_fix")
    for req_key in required_keys:
        if req_key not in files:
            errors.append(f"Manifest missing required backup entry '{req_key}'")

    resolved_paths: dict[str, Path] = {}
    for key, info in files.items():
        if not isinstance(info, dict):
            errors.append(f"Malformed entry '{key}' in manifest")
            continue
        fname = info.get("filename")
        exp_size = info.get("size_bytes")
        exp_sha = info.get("sha256")
        if not isinstance(fname, str) or not fname or not isinstance(exp_size, int) or not isinstance(exp_sha, str):
            errors.append(f"Incomplete metadata for '{key}'")
            continue
        if Path(fname).name != fname or fname in (".", ".."):
            errors.append(f"Invalid backup filename for '{key}': {fname!r} (must be a plain basename)")
            continue
        fpath = (backup_root / fname).resolve()
        if not fpath.is_relative_to(backup_root) or fpath == backup_root:
            errors.append(f"Path traversal rejected for '{key}': {fname!r}")
            continue
        if not fpath.is_file():
            errors.append(f"Missing backup file: {fpath}")
            continue
        req_exact = EXPECTED_BACKUP_SIZES.get(key)
        if req_exact is not None and exp_size != req_exact:
            errors.append(f"Manifest size for '{key}' is {exp_size}, expected exact {req_exact} B")
            continue
        actual_size = fpath.stat().st_size
        if actual_size != exp_size:
            errors.append(f"Size mismatch for {fname}: expected {exp_size}, got {actual_size}")
            continue
        actual_sha = sha256_file(fpath)
        if actual_sha != exp_sha:
            errors.append(f"SHA-256 mismatch for {fname}: expected {exp_sha}, got {actual_sha}")
            continue
        resolved_paths[key] = fpath

    if not errors:
        live_bytes = resolved_paths["eep_live_512k"].read_bytes()
        for key, (lo, hi) in EEPROM_LIVE_SLICES.items():
            if key in resolved_paths:
                slice_bytes = resolved_paths[key].read_bytes()
                if slice_bytes != live_bytes[lo:hi]:
                    errors.append(
                        f"Slice mismatch: {resolved_paths[key].name} does not match "
                        f"eep_live_512k.bin[0x{lo:05X}:0x{hi:05X}]"
                    )
        for non_empty_key in ("eep_adj", "eep_fix"):
            data = resolved_paths[non_empty_key].read_bytes()
            if _non_trivial_bytes(data) == 0:
                errors.append(f"{resolved_paths[non_empty_key].name} is all 0x00/0xFF — backup looks invalid!")

    return (len(errors) == 0), errors, manifest


def cmd_list(args: argparse.Namespace) -> int:
    usb_core, _ = _import_pyusb()
    devs = list(usb_core.find(find_all=True, idVendor=VID, idProduct=PID) or [])
    items = []
    for d in devs:
        try:
            ser = d.serial_number
        except Exception:
            ser = None
        items.append({
            "vid": f"0x{d.idVendor:04X}",
            "pid": f"0x{d.idProduct:04X}",
            "bus": d.bus,
            "address": d.address,
            "serial": ser,
        })
    if args.json:
        print(json.dumps({"devices": items, "count": len(items)}, indent=2))
    else:
        if not items:
            print("No Panasonic 04DA:2370 camera detected.")
            print("Enter Service Mode: Left dial=Single + hold AF-ON + PLAY + Power ON.")
            return 1
        for it in items:
            print(f"{it['vid']}:{it['pid']} bus={it['bus']} addr={it['address']} serial={it['serial']!r}")
    return 0 if items else 1


def cmd_diag(args: argparse.Namespace) -> int:
    """Read-only step-by-step 04DA:2370 enumeration & 0x9B handshake diagnostic."""
    qemu_sock = args.qemu_svc or os.environ.get("S5_QEMU_SVC")
    steps: list[dict[str, Any]] = []
    if qemu_sock:
        with QemuSvcTransport(sock_path=qemu_sock, connect_timeout=args.timeout) as svc:
            ver0 = svc.read_halfword(ADDR_BODY_VER_0)
            steps.append({"step": "qemu_svc_0x9b", "ok": True, "detail": f"0x{ADDR_BODY_VER_0:08X}=0x{ver0:04X}"})
        out = {"ok": True, "transport": f"qemu-svc:{qemu_sock}", "steps": steps}
        if args.json:
            print(json.dumps(out, indent=2))
        else:
            print(f"[PASS] QEMU SVC diag ({qemu_sock}): 0x{ADDR_BODY_VER_0:08X}=0x{ver0:04X}")
        return 0

    usb_core, usb_util = _import_pyusb()
    devs = list(usb_core.find(find_all=True, idVendor=VID, idProduct=PID) or [])
    if args.serial:
        devs = [d for d in devs if getattr(d, "serial_number", None) == args.serial]
    if not devs:
        msg = (
            f"No 04DA:2370 camera matching serial {args.serial!r}"
            if args.serial
            else "No 04DA:2370 device found. Check Single dial + AF-ON + PLAY + Power ON and use a USB 2.0 cable/port."
        )
        if args.json:
            print(json.dumps({"ok": False, "error": msg, "steps": steps}, indent=2))
        else:
            print(f"[FAIL] {msg}")
        return 1
    if len(devs) != 1:
        msg = f"Expected 1 camera (04DA:2370), found {len(devs)}; pass --serial to select one"
        if args.json:
            print(json.dumps({"ok": False, "error": msg, "steps": steps}, indent=2))
        else:
            print(f"[FAIL] {msg}")
        return 1
    dev = devs[0]
    speed = getattr(dev, "speed", None)
    bcd_usb = getattr(dev, "bcdUSB", 0) or 0
    is_ss = (isinstance(speed, int) and speed >= 4) or bcd_usb >= 0x0300
    steps.append({
        "step": "enumerate",
        "ok": True,
        "detail": f"bus={dev.bus} addr={dev.address} bcdUSB=0x{bcd_usb:04X} speed={speed} superspeed={is_ss}",
    })
    req = build_0x9b(ADDR_BODY_VER_0)
    ok = False
    try:
        try:
            cfg = dev.get_active_configuration()
        except usb_core.USBError:
            dev.set_configuration(1)
            cfg = dev.get_active_configuration()
        intf = cfg[(0, 0)]
        try:
            if dev.is_kernel_driver_active(intf.bInterfaceNumber):
                dev.detach_kernel_driver(intf.bInterfaceNumber)
        except (NotImplementedError, usb_core.USBError):
            pass
        usb_util.claim_interface(dev, intf.bInterfaceNumber)
        try:
            dev.ctrl_transfer(0x40, 0, 0, 0, b"", timeout=1500)
            steps.append({"step": "ctrl_prepare_0", "ok": True})
            w = dev.write(EP_OUT, req, timeout=1500)
            steps.append({"step": "bulk_out_0x9b", "ok": w == 16, "detail": f"wrote {w}/16 B"})
            time.sleep(max(args.settle, 0.002))
            dev.ctrl_transfer(0x40, 0, 0, 1, b"", timeout=1500)
            steps.append({"step": "ctrl_prepare_1a", "ok": True})
            r1 = bytes(dev.read(EP_IN, 1, timeout=1500))
            steps.append({"step": "bulk_in_kind", "ok": r1 == b"\x08", "detail": r1.hex()})
            dev.ctrl_transfer(0x40, 0, 0, 1, b"", timeout=1500)
            steps.append({"step": "ctrl_prepare_1b", "ok": True})
            r16 = bytes(dev.read(EP_IN, 16, timeout=1500))
            _validate_reply(r16, 0x08, 16)
            val = struct.unpack_from("<H", r16, 4)[0]
            steps.append({"step": "bulk_in_reply16", "ok": r16[3] == 0x36, "detail": f"0x{ADDR_BODY_VER_0:08X}=0x{val:04X}"})
            ok = r16[3] == 0x36
        finally:
            try:
                usb_util.release_interface(dev, intf.bInterfaceNumber)
            except usb_core.USBError:
                pass
            usb_util.dispose_resources(dev)
    except Exception as exc:
        steps.append({"step": "error", "ok": False, "detail": str(exc)})

    out = {"ok": ok, "superspeed_warning": is_ss, "steps": steps}
    if args.json:
        print(json.dumps(out, indent=2))
    else:
        for st in steps:
            tag = "PASS" if st["ok"] else "FAIL"
            det = f" ({st['detail']})" if st.get("detail") else ""
            print(f"  [{tag}] {st['step']}{det}")
        if is_ss:
            print("  [WARN] USB 3.0 SuperSpeed active — use a USB 2.0 cable/port for reliable 04DA:2370 transfers!")
    return 0 if ok else 1


def cmd_probe(args: argparse.Namespace) -> int:
    with open_transport(args) as svc:
        info = probe_camera(svc)
    if args.json:
        print(json.dumps(info, indent=2))
    else:
        print(f"Transport       : {info['transport']}")
        print(f"Body version    : {info['body_ver_0']} / {info['body_ver_1']} "
              f"(eep_fix={info['eep_fix_ver']}, min_ver={info['min_ver']}) "
              f"[{'OK: MC801 V2.90' if info['is_mc801_v29'] else 'MISMATCH'}]")
        print(f"Unlock state    : {'ALL UNLOCKED' if info['all_unlocked'] else 'LOCKED / PARTIAL'}")
        print("Registers:")
        for key, f in info["fields"].items():
            mark = "UNLOCKED" if f["unlocked"] else "stock/set"
            print(f"  {key:18s} @ {f['addr']} mask={f['mask']} raw={f['raw']} "
                  f"(masked={f['masked']}, target={f['target']}) [{mark}]")
    return 0


def cmd_backup_eeprom(args: argparse.Namespace) -> int:
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    with open_transport(args) as svc:
        info = probe_camera(svc)
        if not args.json:
            print(f"[1/3] Connected via {svc.transport_name} (body_ver={info['body_ver_0']})")
            print(f"[2/3] Dumping 512 KiB live EEPROM (0x{EEPROM_LIVE_BASE:08X}..0x{EEPROM_LIVE_BASE + EEPROM_LIVE_SIZE - 1:08X}) + 4 KiB eep_act...")

        def _prog(done: int, total: int) -> None:
            if not args.json and (done % (128 * 1024) == 0 or done == total):
                print(f"      read {done // 1024:3d} / {total // 1024} KiB", flush=True)

        live_512k = svc.read_bytes(EEPROM_LIVE_BASE, EEPROM_LIVE_SIZE, progress_cb=_prog)
        eep_act = svc.read_bytes(0x86320000, 4096)

    # Sanity checks on critical regions
    adj_slice = live_512k[0x40000:0x60000]  # 0x862E0000..0x862FFFFF
    fix_slice = live_512k[0x60000:0x80000]  # 0x86300000..0x8631FFFF
    adj_nz = _non_trivial_bytes(adj_slice)
    fix_nz = _non_trivial_bytes(fix_slice)
    if adj_nz == 0:
        raise SystemExit("ERROR: eep_adj (0x862E0000, 128 KiB) read back all 0x00/0xFF — refusing to mark backup valid!")
    if fix_nz == 0:
        raise SystemExit("ERROR: eep_fix (0x86300000, 128 KiB) read back all 0x00/0xFF — refusing to mark backup valid!")

    files_meta: dict[str, Any] = {}

    full_path = out_dir / "eep_live_512k.bin"
    full_path.write_bytes(live_512k)
    files_meta["eep_live_512k"] = {
        "filename": full_path.name,
        "base_addr": f"0x{EEPROM_LIVE_BASE:08X}",
        "size_bytes": len(live_512k),
        "non_trivial_bytes": _non_trivial_bytes(live_512k),
        "sha256": sha256_bytes(live_512k),
        "desc": "Contiguous 512 KiB live EEPROM RAM mirror (eep_ow_a + eep_ow_b + eep_adj + eep_fix)",
    }

    slices = {
        "eep_ow_a": live_512k[0x00000:0x20000],
        "eep_ow_b": live_512k[0x20000:0x40000],
        "eep_adj":  adj_slice,
        "eep_fix":  fix_slice,
        "eep_act":  eep_act,
    }
    for name, addr, size, fname, desc in EEPROM_REGIONS:
        blob = slices[name]
        if len(blob) != size:
            raise RuntimeError(f"Internal slice size mismatch for {name}: {len(blob)} != {size}")
        p = out_dir / fname
        p.write_bytes(blob)
        files_meta[name] = {
            "filename": fname,
            "base_addr": f"0x{addr:08X}",
            "size_bytes": size,
            "non_trivial_bytes": _non_trivial_bytes(blob),
            "sha256": sha256_bytes(blob),
            "desc": desc,
        }

    manifest = {
        "schema_version": 1,
        "created_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "transport": info["transport"],
        "body_ver_0": info["body_ver_0"],
        "body_ver_1": info["body_ver_1"],
        "eep_fix_ver": info["eep_fix_ver"],
        "is_mc801_v29": info["is_mc801_v29"],
        "files": files_meta,
    }
    mpath = out_dir / MANIFEST_NAME
    mpath.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    # Immediately self-verify written backup on disk
    ok, errs, _ = verify_backup_manifest(out_dir)
    if not ok:
        raise SystemExit("Backup self-verification FAILED:\n  - " + "\n  - ".join(errs))

    if args.json:
        print(json.dumps({"ok": True, "out_dir": str(out_dir), "manifest": manifest}, indent=2))
    else:
        print(f"[3/3] PASS: Verified 512 KiB EEPROM + 4 KiB eep_act saved to {out_dir}")
        print(f"      eep_live_512k.bin SHA-256 = {files_meta['eep_live_512k']['sha256']}")
        print(f"      eep_adj_128k.bin  SHA-256 = {files_meta['eep_adj']['sha256']} (non-00/FF: {adj_nz} B)")
        print(f"      Manifest                  = {mpath}")
        print("      KEEP THIS BACKUP OFF THE SD CARD IN A SAFE PLACE!")
    return 0


def cmd_unlock_flash(args: argparse.Namespace) -> int:
    if args.confirm != CONFIRM_TOKEN:
        raise SystemExit(
            f"REFUSED: unlock-flash modifies volatile camera RAM.\n"
            f"Pass `--confirm {CONFIRM_TOKEN}` to explicitly authorize."
        )

    backup_dir = Path(args.backup_dir).resolve()
    ok, errs, _ = verify_backup_manifest(backup_dir)
    if not ok:
        raise SystemExit(
            "REFUSED: Valid 512 KiB live EEPROM backup is MANDATORY before first-time unlock!\n"
            "  - " + "\n  - ".join(errs)
        )

    snap_path = Path(args.snapshot).resolve() if args.snapshot else (backup_dir / SNAPSHOT_NAME)

    with open_transport(args) as svc:
        pre = probe_camera(svc)
        if not pre["is_mc801_v29"]:
            raise SystemExit(
                f"REFUSED: Camera body version is {pre['body_ver_0']}/{pre['body_ver_1']}, "
                f"expected MC801 V2.90 (0x{EXPECTED_BODY_VER:04X})."
            )
        if not pre["menu_insn_known"]:
            raise SystemExit(
                f"REFUSED: Unexpected instruction at 0x{ADDR_MENU_INSN:08X}: "
                f"{pre['fields']['menu_default_insn']['raw']} "
                f"(expected 0x{ORIG_MENU_INSN:04X} or 0x{UNLOCKED_MENU_INSN:04X})."
            )

        # 1) Read ALL 13 original halfwords purely read-only FIRST, and atomically persist
        #    unlock_snapshot.json BEFORE issuing the very first 0x9C write!
        snapshot_entries: list[dict[str, Any]] = []
        for key, addr, mask, target, desc in UNLOCK_OPS:
            old_val = svc.read_halfword(addr)
            new_val = (old_val & (~mask & 0xFFFF)) | (target & mask)
            snapshot_entries.append({
                "key": key,
                "addr": f"0x{addr:08X}",
                "mask": f"0x{mask:04X}",
                "orig_u16": f"0x{old_val:04X}",
                "new_u16": f"0x{new_val:04X}",
                "desc": desc,
            })

        snapshot_saved = False
        if not snap_path.exists() or args.overwrite_snapshot:
            snap_doc = {
                "schema_version": 1,
                "created_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
                "transport": pre["transport"],
                "body_ver_0": pre["body_ver_0"],
                "backup_manifest": str(backup_dir / MANIFEST_NAME),
                "entries": snapshot_entries,
            }
            snap_path.parent.mkdir(parents=True, exist_ok=True)
            tmp_snap = snap_path.with_name(f".{snap_path.name}.tmp.{os.getpid()}")
            with tmp_snap.open("w", encoding="utf-8") as f:
                f.write(json.dumps(snap_doc, indent=2) + "\n")
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp_snap, snap_path)
            snapshot_saved = True

        # 2) Apply the 13 RMW writes now that the pre-mutation recovery snapshot is safely on disk
        applied: list[dict[str, Any]] = []
        for key, addr, mask, target, _desc in UNLOCK_OPS:
            old_val, new_val = svc.rmw_halfword(addr, mask, target)
            applied.append({
                "key": key,
                "addr": f"0x{addr:08X}",
                "before": f"0x{old_val:04X}",
                "after": f"0x{new_val:04X}",
                "changed": old_val != new_val,
            })

        post = probe_camera(svc)
        if not post["all_unlocked"]:
            raise SystemExit("ERROR: Post-unlock read-back verification failed! Some flags did not stick.")

    result = {
        "ok": True,
        "transport": pre["transport"],
        "body_ver": pre["body_ver_0"],
        "snapshot_path": str(snap_path),
        "snapshot_saved": snapshot_saved,
        "applied": applied,
        "all_unlocked": post["all_unlocked"],
    }
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print("========================================================================")
        print(" PASS: Volatile RAM First-Time Flash Unlock Applied & Verified!")
        print("========================================================================")
        for row in applied:
            tag = "CHANGED" if row["changed"] else "already"
            print(f"  {row['key']:18s} @ {row['addr']} : {row['before']} -> {row['after']} [{tag}]")
        print(f"\nOriginal RAM snapshot: {snap_path} ({'saved' if snapshot_saved else 'kept existing'})")
        print("\nNEXT STEPS ON CAMERA (READ CAREFULLY):")
        print("  1. UNPLUG the USB cable WITHOUT powering off the camera!")
        print("     (Leaving USB plugged in lets background polling re-grey the menu item.)")
        print("  2. Insert the SD card staged by `deploy_sd.py stage-first-flash` into Slot 1")
        print("     (contains verified 8.3 `S5___V30.BIN` [Ver 3.0 shell -> Ver 2.0 body] + `S5_DK.BIN` + `MODS/`).")
        print("  3. Ensure genuine Panasonic battery >= 80% charged.")
        print("  4. Open Camera MENU -> Setup (Wrench) -> Others -> Version Disp. -> Firmware Update.")
        print("  5. Confirm update and DO NOT power off or remove SD/battery until camera reboots.")
        print("     (Reminder: service mode auto-powers off after ~4-7 minutes idle.)")
    return 0


def cmd_restore_ram(args: argparse.Namespace) -> int:
    if args.snapshot:
        snap_path = Path(args.snapshot).resolve()
    elif args.backup_dir:
        snap_path = Path(args.backup_dir).resolve() / SNAPSHOT_NAME
    else:
        raise SystemExit("Provide --snapshot <unlock_snapshot.json> or --backup-dir <dir>.")

    if not snap_path.is_file():
        raise SystemExit(f"Snapshot file not found: {snap_path}")

    snap = json.loads(snap_path.read_text(encoding="utf-8"))
    entries = snap.get("entries")
    if not isinstance(entries, list) or not entries:
        raise SystemExit(f"Invalid snapshot entries in {snap_path}")

    # Strict allowlist: every entry must exactly match one of the 13 hardcoded V2.90 UNLOCK_OPS
    allowed_ops = {key: (addr, mask) for key, addr, mask, _, _ in UNLOCK_OPS}
    validated: list[tuple[str, int, int, int]] = []
    for ent in entries:
        if not isinstance(ent, dict):
            raise SystemExit(f"REFUSED: Malformed snapshot entry in {snap_path}")
        key = str(ent.get("key", ""))
        if key not in allowed_ops:
            raise SystemExit(f"REFUSED: Snapshot key '{key}' is NOT in the hardcoded UNLOCK_OPS allowlist!")
        if "addr" not in ent or "orig_u16" not in ent:
            raise SystemExit(f"REFUSED: Snapshot entry '{key}' missing required 'addr' or 'orig_u16' field!")
        try:
            addr = int(ent["addr"], 16)
            raw_mask = int(ent.get("mask", "0xFFFF"), 16)
            raw_orig = int(ent["orig_u16"], 16)
        except (TypeError, ValueError) as exc:
            raise SystemExit(f"REFUSED: Invalid hex field in snapshot entry '{key}': {exc}") from exc
        if not (0 <= raw_mask <= 0xFFFF and 0 <= raw_orig <= 0xFFFF):
            raise SystemExit(f"REFUSED: Snapshot entry '{key}' mask/orig_u16 out of 16-bit range!")
        exp_addr, exp_mask = allowed_ops[key]
        if addr != exp_addr or raw_mask != exp_mask:
            raise SystemExit(
                f"REFUSED: Snapshot entry '{key}' addr/mask mismatch! "
                f"got=(0x{addr:08X}, 0x{raw_mask:04X}), expected=(0x{exp_addr:08X}, 0x{exp_mask:04X})"
            )
        if key == "menu_default_insn" and raw_orig not in (ORIG_MENU_INSN, UNLOCKED_MENU_INSN):
            raise SystemExit(
                f"REFUSED: Executable instruction snapshot 'menu_default_insn' has unexpected opcode "
                f"0x{raw_orig:04X} (expected 0x{ORIG_MENU_INSN:04X} or 0x{UNLOCKED_MENU_INSN:04X})!"
            )
        validated.append((key, addr, raw_mask, raw_orig))

    restored: list[dict[str, Any]] = []
    # Probe camera model/version BEFORE issuing any 0x9C RAM writes, then restore in reverse order!
    with open_transport(args) as svc:
        probe = probe_camera(svc)
        if not probe.get("is_mc801_v29") or not probe.get("menu_insn_known"):
            raise SystemExit(
                f"REFUSED: Connected camera is NOT MC801 V2.90 "
                f"(body_ver={probe.get('body_ver_0')}/{probe.get('body_ver_1')}, "
                f"menu_insn_known={probe.get('menu_insn_known')}). "
                "Aborting restore-ram to prevent corrupting non-V2.90 RAM!"
            )
        for key, addr, mask, orig_u16 in reversed(validated):
            before, after = svc.rmw_halfword(addr, mask, orig_u16 & mask)
            restored.append({
                "key": key,
                "addr": f"0x{addr:08X}",
                "mask": f"0x{mask:04X}",
                "before": f"0x{before:04X}",
                "after": f"0x{after:04X}",
                "ok": (after & mask) == (orig_u16 & mask),
            })

    if args.json:
        print(json.dumps({"ok": True, "snapshot": str(snap_path), "restored": restored}, indent=2))
    else:
        print(f"PASS: Restored {len(restored)} volatile RAM halfwords from {snap_path}:")
        for row in restored:
            print(f"  {row['key']:18s} @ {row['addr']} : {row['before']} -> {row['after']}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Cross-platform DC-S5 (MC801 V2.90) USB Service Mode EEPROM backup & pure-RAM first-time unlock"
    )
    ap.add_argument("--qemu-svc", default=None, help="QEMU pvc03v out-of-band service UNIX socket (or set S5_QEMU_SVC)")
    ap.add_argument("--serial", default=None, help="Select specific USB 04DA:2370 device by serial number")
    ap.add_argument("--settle", type=float, default=0.002, help="USB settle delay in seconds (default: 0.002)")
    ap.add_argument("--timeout", type=float, default=10.0, help="QEMU socket connect timeout in seconds")
    ap.add_argument("--json", action="store_true", help="Emit machine-readable JSON output")

    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("list", help="Detect connected USB 04DA:2370 cameras")
    sub.add_parser("diag", help="Read-only 6-step USB 04DA:2370 handshake & SuperSpeed diagnostic")
    sub.add_parser("probe", help="Read-only probe of body version and unlock gate flags")

    p_bak = sub.add_parser("backup-eeprom", help="Dump 512 KiB live EEPROM + 4 KiB eep_act and write SHA-256 manifest")
    p_bak.add_argument("--out-dir", required=True, help="Directory to store EEPROM backup files & manifest")

    p_unl = sub.add_parser("unlock-flash", help="Pure-RAM first-time flash unlock (requires verified EEPROM backup)")
    p_unl.add_argument("--backup-dir", required=True, help="Directory containing verified eeprom_backup_manifest.json")
    p_unl.add_argument("--confirm", required=True, help=f"Explicit confirmation token ({CONFIRM_TOKEN})")
    p_unl.add_argument("--snapshot", default=None, help="Optional path to save pre-unlock RAM snapshot JSON")
    p_unl.add_argument("--overwrite-snapshot", action="store_true", help="Allow overwriting an existing snapshot JSON")

    p_rst = sub.add_parser("restore-ram", help="Restore modified volatile RAM halfwords from unlock_snapshot.json")
    p_rst.add_argument("--snapshot", default=None, help="Path to unlock_snapshot.json")
    p_rst.add_argument("--backup-dir", default=None, help="Backup directory containing unlock_snapshot.json")

    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    if args.cmd == "list":
        return cmd_list(args)
    if args.cmd == "diag":
        return cmd_diag(args)
    if args.cmd == "probe":
        return cmd_probe(args)
    if args.cmd == "backup-eeprom":
        return cmd_backup_eeprom(args)
    if args.cmd == "unlock-flash":
        return cmd_unlock_flash(args)
    if args.cmd == "restore-ram":
        return cmd_restore_ram(args)
    ap.error(f"Unknown command: {args.cmd}")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
