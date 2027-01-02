#!/usr/bin/env python3
"""Luminol DevLink PC CLI — Zero-SD-Swap USB-C PTP (04DA:2382) Live Loader & Debugger.

Communicates directly with the DC-S5 running S5_DK.BIN over standard USB-C
`PC (Tether)` PTP (VID 0x04DA, PID 0x2382) using custom non-colliding vendor
opcodes 0x9D01..0x9D0C. Zero NAND reflash, zero SD card pulling!

Examples:
  python3 tools/s5_dev.py ping
  python3 tools/s5_dev.py ledger
  python3 tools/s5_dev.py push out/mods/cavetst.s5p
  python3 tools/s5_dev.py push plugins/cavetst.c --persist
  python3 tools/s5_dev.py unload cavetst.s5p
  python3 tools/s5_dev.py log --follow
  python3 tools/s5_dev.py mem 0x07A60000 0x487000 --audit-ff
  python3 tools/s5_dev.py key open
  python3 tools/s5_dev.py press menu down set
  python3 tools/s5_dev.py screen out.png
  python3 tools/s5_dev.py put focfx.wav "A:\\SFX\\01.WAV"
  python3 tools/s5_dev.py get "A:\\S5_DK.LOG" s5_dk.log
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import time
from pathlib import Path

PANASONIC_VID = 0x04DA
S5_PTP_PID_DEFAULT = 0x2382

# Standard PTP container types & opcodes
PTP_TYPE_CMD = 1
PTP_TYPE_DATA = 2
PTP_TYPE_RESP = 3

PTP_OP_OPEN_SESSION = 0x1002
PTP_RC_OK = 0x2001
PTP_RC_ACCESS_DENIED = 0x200F
PTP_RC_DEVICE_BUSY = 0x2019
PTP_RC_INVALID_PARAM = 0x201D
PTP_RC_SESSION_ALREADY_OPEN = 0x201E

# Luminol DevLink custom vendor opcodes (0x9D01..0x9D0C)
OP_PING = 0x9D01
OP_LEDGER = 0x9D02
OP_LOG_READ = 0x9D03
OP_MEM_READ = 0x9D04
OP_PUSH_PLUGIN = 0x9D05
OP_UNLOAD_PLUGIN = 0x9D06
OP_KEY_INJECT = 0x9D07
OP_SCREEN_GRAB = 0x9D08
OP_FILE_WRITE = 0x9D09
OP_SET_PATH = 0x9D0A
OP_FILE_READ = 0x9D0B
OP_PHYS_KEY = 0x9D0C

PHYS_KEY_CTRL_BANK = 0xFF
PHYS_KEY_MAX_HOLD_MS = 300000

# Stock physical keys for `press`: name -> (bank, mask); bits verified 1:1 with sdk/src/s5_key.c
PHYS_KEY_MAP = {
    "left": (0, 0x00000001), "right": (0, 0x00000002), "up": (0, 0x00000004), "down": (0, 0x00000008),
    "set": (0, 0x00000010), "menu": (0, 0x00000010), "center": (0, 0x00000010),
    "play": (0, 0x00000020), "disp": (0, 0x00000040), "back": (0, 0x00000080), "delete": (0, 0x00000080),
    "half": (0, 0x00000100), "shutter": (0, 0x00000300), "afon": (0, 0x00000400),
    "rec": (0, 0x00000800), "movie": (0, 0x00000800), "q": (0, 0x00002000), "lvf": (0, 0x00004000),
    "fn1": (0, 0x00080000), "fn2": (0, 0x00100000), "fn3": (0, 0x00200000), "af_mode": (0, 0x00200000),
    "fn4": (0, 0x00400000), "iso": (0, 0x00800000), "wb": (0, 0x01000000),
    "ev": (0, 0x02000000), "expose": (0, 0x02000000),
    "cdial_l": (0, 0x04000000), "cdial_r": (0, 0x08000000),
    "zoom_w": (0, 0x10000000), "zoom_t": (0, 0x20000000), "fn5": (0, 0x80000000),
    "fdial_l": (1, 0x00000001), "fdial_r": (1, 0x00000002),
    "rdial_l": (1, 0x00000004), "rdial_r": (1, 0x00000008),
    "wifi": (1, 0x00000800), "lens_fn": (1, 0x00008000),
    "joy_l": (2, 0x00000001), "joy_r": (2, 0x00000002),
    "joy_u": (2, 0x00000004), "joy_d": (2, 0x00000008), "joy": (2, 0x00000010),
}

DEVLINK_MAGIC = 0x4B4E4C44  # "DLNK"
LEDGER_MAGIC = 0x474C5053   # "SPLG"
MAX_TX_CHUNK = 262144       # 256 KiB

# Real DC-S5 OSD framebuffer geometry (physical 1024 px stride, visible top-left 960x640, [A,B,G,R])
OSD_FB_WIDTH = 960
OSD_FB_HEIGHT = 640
OSD_FB_STRIDE = 1024
OSD_FB_BYTES = OSD_FB_STRIDE * OSD_FB_HEIGHT * 4  # 2,621,440 B

# Multi-chunk streaming FILE_WRITE flags (p1)
FWR_OPEN = 0x01
FWR_CONT = 0x02
FWR_CLOSE = 0x04
FWR_MKDIR = 0x08
FILE_WRITE_CHUNK = 240 * 1024  # 240 KiB per chunk (comfortably fits in 256 KiB staging buffer)

PLG_STATUS_NAMES = {
    0: "OK",
    1: "ERR_OPEN",
    2: "ERR_HDR",
    3: "ERR_CRC",
    4: "ERR_OOM",
    5: "ERR_RELOC",
    6: "ERR_INIT",
    7: "UNLOADED",
    8: "QUIESCING",
}

UI_KEY_MAP = {
    "left": 3,
    "right": 4,
    "up": 5,
    "down": 6,
    "center": 7,
    "ok": 7,
    "play": 8,
    "disp": 12,
    "back": 15,
    "qmenu": 15,
    "dial_l": 16,
    "dial_r": 17,
    "set": 58,
    "open": 0x100,
    "close": 0x101,
}

LOG_SRC_MAP = {
    "ring": 0,
    "dk": 1,
}


class PtpError(RuntimeError):
    def __init__(self, msg: str, rc: int = 0, params: tuple[int, ...] = ()):
        super().__init__(msg)
        self.rc = rc
        self.params = params


class S5PtpClient:
    """Minimal pure-Python USB Bulk PTP client for DC-S5 DevLink."""

    def __init__(self, pid: int | None = None, timeout_ms: int = 10000):
        try:
            import usb.core  # type: ignore
            import usb.util  # type: ignore
        except ImportError as exc:
            raise SystemExit(
                "pyusb is required (pip install pyusb). On Linux ensure libusb-1.0 is installed."
            ) from exc

        self._usb_core = usb.core
        self._usb_util = usb.util
        self.timeout_ms = timeout_ms
        self.trans_id = 1
        self.dev = None
        self.intf = None
        self.ep_out = None
        self.ep_in = None
        self._detached_kernel = False
        self._rx_extra = b""

        self._open(pid)

    def _find_ptp_endpoints(self, dev) -> tuple | None:
        usb_util = self._usb_util
        try:
            cfg = dev.get_active_configuration()
        except Exception:
            dev.set_configuration()
            cfg = dev.get_active_configuration()

        for intf in cfg:
            # Strictly require Still Image / PTP class (6); never bind Mass Storage (8)
            # or Panasonic Service Mode (04DA:2370 vendor class 0xFF) to send PTP frames!
            if intf.bInterfaceClass != 6:
                continue
            ep_out = usb_util.find_descriptor(
                intf,
                custom_match=lambda e: (
                    usb_util.endpoint_direction(e.bEndpointAddress) == usb_util.ENDPOINT_OUT
                    and usb_util.endpoint_type(e.bmAttributes) == usb_util.ENDPOINT_TYPE_BULK
                ),
            )
            ep_in = usb_util.find_descriptor(
                intf,
                custom_match=lambda e: (
                    usb_util.endpoint_direction(e.bEndpointAddress) == usb_util.ENDPOINT_IN
                    and usb_util.endpoint_type(e.bmAttributes) == usb_util.ENDPOINT_TYPE_BULK
                ),
            )
            if ep_out is not None and ep_in is not None:
                return intf, ep_out, ep_in
        return None

    def _open(self, pid: int | None) -> None:
        usb_core = self._usb_core
        usb_util = self._usb_util

        devs = []
        if pid is not None:
            if pid == 0x2370:
                raise SystemExit(
                    "Refusing to open Panasonic USB Service Mode (04DA:2370) with PTP DevLink.\n"
                    "Use tools/s5_usb_deploy.py for 04DA:2370, or switch camera USB Mode to 'PC (Tether)' (04DA:2382)."
                )
            d = usb_core.find(idVendor=PANASONIC_VID, idProduct=pid)
            if d is not None:
                devs.append(d)
        else:
            d = usb_core.find(idVendor=PANASONIC_VID, idProduct=S5_PTP_PID_DEFAULT)
            if d is not None:
                devs.append(d)
            else:
                for cand in usb_core.find(find_all=True, idVendor=PANASONIC_VID) or []:
                    if cand.idProduct == 0x2370:
                        continue
                    devs.append(cand)

        if not devs:
            raise SystemExit(
                "No Panasonic DC-S5 USB PTP device found (expected VID:PID 04DA:2382).\n"
                "Make sure camera USB Mode is set to 'PC (Tether)' and USB-C cable is connected.\n"
                "Tip: On Linux, stop gvfs-gphoto2 (`pkill gvfsd-gphoto2`) or add udev rule:\n"
                '  SUBSYSTEM=="usb", ATTR{idVendor}=="04da", ATTR{idProduct}=="2382", MODE="0666"'
            )

        chosen = None
        for cand in devs:
            found = self._find_ptp_endpoints(cand)
            if found is not None:
                self.dev = cand
                chosen = found
                break

        if chosen is None or self.dev is None:
            pids = ", ".join(f"{d.idVendor:04X}:{d.idProduct:04X}" for d in devs)
            raise SystemExit(
                f"Connected Panasonic device(s) ({pids}) do not expose a Still Image / PTP (class 6) Bulk IN/OUT interface.\n"
                "Switch camera USB Mode from Storage/Webcam/Service to 'PC (Tether)' (04DA:2382)."
            )

        self.intf, self.ep_out, self.ep_in = chosen
        intf_num = self.intf.bInterfaceNumber
        try:
            if self.dev.is_kernel_driver_active(intf_num):
                self.dev.detach_kernel_driver(intf_num)
                self._detached_kernel = True
        except (NotImplementedError, Exception):
            pass

        for attempt in range(5):
            try:
                usb_util.claim_interface(self.dev, intf_num)
                break
            except Exception as exc:  # macOS ptpcamerad (Image Capture) grabs PTP cameras and respawns
                if sys.platform == "darwin" and "Access denied" in str(exc) and attempt < 4:
                    subprocess.run(["pkill", "-9", "ptpcamerad"], capture_output=True)
                    time.sleep(0.2)
                    continue
                if sys.platform.startswith("linux") and (
                    "Access denied" in str(exc) or "Resource busy" in str(exc) or "Entity not found" in str(exc)
                ):
                    raise SystemExit(
                        f"Failed to claim USB PTP interface on 04DA:{self.dev.idProduct:04X}: {exc}\n"
                        "On Linux:\n"
                        "  1. Release gvfs-gphoto2: `gio mount -u gphoto2://...` or `pkill gvfsd-gphoto2`\n"
                        "  2. Grant non-root access via /etc/udev/rules.d/99-lumix-s5.rules:\n"
                        '     SUBSYSTEM=="usb", ATTR{idVendor}=="04da", ATTR{idProduct}=="2382", MODE="0666"\n'
                        "     then `sudo udevadm control --reload-rules && sudo udevadm trigger`"
                    ) from exc
                raise

    def close(self) -> None:
        if self.dev is not None and self.intf is not None:
            try:
                self._usb_util.release_interface(self.dev, self.intf.bInterfaceNumber)
            except Exception:
                pass
            if self._detached_kernel:
                try:
                    self.dev.attach_kernel_driver(self.intf.bInterfaceNumber)
                except Exception:
                    pass
            self._usb_util.dispose_resources(self.dev)
        self.dev = None

    def _next_tid(self) -> int:
        tid = self.trans_id
        self.trans_id = (self.trans_id + 1) & 0xFFFFFFFF
        if self.trans_id == 0:
            self.trans_id = 1
        return tid

    def _write_bulk(self, data: bytes) -> None:
        view = memoryview(data)
        off = 0
        while off < len(view):
            n = self.ep_out.write(view[off:], timeout=self.timeout_ms)
            if n <= 0:
                raise PtpError("USB Bulk OUT stalled / zero bytes written")
            off += n
        # Per PIMA 15740 §7.1.1 & verified on live DC-S5 (04da:2382), fixed-length PTP containers
        # (ContainerLength != 0xFFFFFFFF) terminate at exact byte count; sending a trailing ZLP
        # when len(data) % wMaxPacketSize == 0 causes Bulk-OUT timeout because the camera already
        # moved to the Response phase without arming another OUT TRB.

    def _read_container(self) -> tuple[int, int, int, bytes]:
        """Read one full PTP Bulk-IN container -> (ctype, code, tid, payload)."""
        mps = self.ep_in.wMaxPacketSize or 512
        first_req = max(mps, 16384)
        if self._rx_extra:
            first_chunk = self._rx_extra
            self._rx_extra = b""
            last_req = -1
            last_got = len(first_chunk)
        else:
            first_chunk = bytes(self.ep_in.read(first_req, timeout=self.timeout_ms))
            last_req = first_req
            last_got = len(first_chunk)
        if len(first_chunk) < 12:
            raise PtpError(f"Short PTP container header ({len(first_chunk)} B)")
        total_len, ctype, code, tid = struct.unpack_from("<IHHI", first_chunk, 0)
        if total_len < 12:
            raise PtpError(f"Invalid PTP container length {total_len}")
        buf = bytearray(first_chunk)
        while len(buf) < total_len:
            rem = total_len - len(buf)
            req = max(rem, mps)
            chunk = bytes(self.ep_in.read(req, timeout=self.timeout_ms))
            last_req = req
            last_got = len(chunk)
            if not chunk:
                break
            buf.extend(chunk)
        if len(buf) < total_len:
            raise PtpError(f"Short PTP container body ({len(buf)}/{total_len} B)")
        if len(buf) > total_len:
            self._rx_extra = bytes(buf[total_len:])
        elif (total_len % mps) == 0 and last_got == last_req:
            # Transfer ended on an exact USB packet boundary and filled our entire read request;
            # drain the USB Bulk-IN ZLP (or buffer the next container if the peer omitted ZLP).
            tail = bytes(self.ep_in.read(mps, timeout=self.timeout_ms))
            if tail:
                self._rx_extra = tail
        return ctype, code, tid, bytes(buf[12:total_len])

    def transact(
        self,
        opcode: int,
        params: tuple[int, ...] = (),
        data_out: bytes | None = None,
        expect_data_in: bool = False,
    ) -> tuple[int, tuple[int, ...], bytes]:
        """Execute a complete PTP transaction -> (resp_code, resp_params, data_in)."""
        tid = self._next_tid()
        cmd_len = 12 + len(params) * 4
        cmd_pkt = struct.pack(f"<IHHI{len(params)}I", cmd_len, PTP_TYPE_CMD, opcode, tid, *params)
        self._write_bulk(cmd_pkt)

        if data_out is not None:
            data_len = 12 + len(data_out)
            data_hdr = struct.pack("<IHHI", data_len, PTP_TYPE_DATA, opcode, tid)
            self._write_bulk(data_hdr + data_out)

        data_in = b""
        ctype, code, rtid, payload = self._read_container()
        if ctype == PTP_TYPE_DATA:
            if rtid != tid:
                raise PtpError(f"PTP DATA transaction ID mismatch: sent tid={tid}, got rtid={rtid}")
            data_in = payload
            ctype, code, rtid, payload = self._read_container()

        if ctype != PTP_TYPE_RESP:
            raise PtpError(f"Expected PTP Response container (3), got type={ctype} code=0x{code:04X}")
        if rtid != tid:
            raise PtpError(f"PTP RESP transaction ID mismatch: sent tid={tid}, got rtid={rtid}")

        npar = len(payload) // 4
        rparams = struct.unpack(f"<{npar}I", payload[: npar * 4]) if npar else ()
        if expect_data_in and code != PTP_RC_OK:
            raise PtpError(f"PTP op 0x{opcode:04X} failed: rc=0x{code:04X} params={rparams}", code, rparams)
        return code, rparams, data_in

    def open_session(self) -> None:
        rc, _, _ = self.transact(PTP_OP_OPEN_SESSION, (1,))
        if rc not in (PTP_RC_OK, PTP_RC_SESSION_ALREADY_OPEN):
            raise PtpError(f"OpenSession failed: rc=0x{rc:04X}", rc)


def parse_devlink_info(data: bytes) -> dict:
    if len(data) < 64:
        raise PtpError(f"Short PING payload ({len(data)} B)")
    vals = struct.unpack_from("<16I", data, 0)
    if vals[0] != DEVLINK_MAGIC:
        raise PtpError(f"Invalid DevLink magic 0x{vals[0]:08X} (is DevLink-enabled S5_DK.BIN running?)")
    return {
        "version": vals[1],
        "core_abi": vals[2],
        "plugin_abi": vals[3],
        "plugins_loaded": vals[4],
        "plugins_listed": vals[5],
        "hooks_active": vals[6],
        "arena_used_bytes": vals[7],
        "arena_free_bytes": vals[8],
        "stage_cap_bytes": vals[9],
        "ui_visible": vals[10],
        "ptp_hook_heals": vals[11],
        "ring_log_seq": vals[12],
        "fb0_addr": vals[13],
        "fb_width": vals[14],
        "fb_height": vals[15],
    }


def parse_ledger(data: bytes) -> dict:
    # S5PluginLedger: <I 8B I 64s + 16 * (32s 4I i 4B)
    hdr_fmt = "<IBBBBBBBBI64s"
    hdr_sz = struct.calcsize(hdr_fmt)
    if len(data) < hdr_sz:
        raise PtpError(f"Short LEDGER payload ({len(data)} B)")
    (
        magic,
        list_found,
        list_drive,
        listed_count,
        loaded_count,
        failed_count,
        trace_len,
        _r0,
        _r1,
        arena_used,
        trace_raw,
    ) = struct.unpack_from(hdr_fmt, data, 0)
    if magic != LEDGER_MAGIC:
        raise PtpError(f"Invalid S5PluginLedger magic 0x{magic:08X}")
    rec_fmt = "<32sIIIIiBBBB"
    rec_sz = struct.calcsize(rec_fmt)
    max_slots = max(0, (len(data) - hdr_sz) // rec_sz)
    records = []
    off = hdr_sz
    for idx in range(min(listed_count, max_slots)):
        if off + rec_sz > len(data):
            break
        name_raw, load_base, payload_sz, bss_sz, crc32, init_rc, status, *_ = struct.unpack_from(rec_fmt, data, off)
        off += rec_sz
        name = name_raw.split(b"\x00", 1)[0].decode("ascii", "replace")
        records.append({
            "slot": idx,
            "name": name,
            "load_base": load_base,
            "payload_size": payload_sz,
            "bss_size": bss_sz,
            "crc32": crc32,
            "init_rc": init_rc,
            "status": status,
            "status_name": PLG_STATUS_NAMES.get(status, f"UNKNOWN({status})"),
        })
    return {
        "list_found": list_found,
        "list_drive": "B" if list_drive == 1 else "A",
        "listed_count": listed_count,
        "loaded_count": loaded_count,
        "failed_count": failed_count,
        "arena_used_bytes": arena_used,
        "trace": trace_raw[:trace_len].decode("ascii", "replace"),
        "records": records,
    }


def cmd_ping(ptp: S5PtpClient, _args: argparse.Namespace) -> None:
    t0 = time.perf_counter()
    _, _, data = ptp.transact(OP_PING, expect_data_in=True)
    dt_ms = (time.perf_counter() - t0) * 1000.0
    info = parse_devlink_info(data)
    print(f"Luminol DevLink v{info['version']} ONLINE ({dt_ms:.1f} ms)")
    print(f"  ABI          : Core v{info['core_abi']}, Plugin v{info['plugin_abi']}")
    print(f"  Plugins      : {info['plugins_loaded']} loaded / {info['plugins_listed']} listed")
    print(f"  Active Hooks : {info['hooks_active']} (PTP hook heals: {info['ptp_hook_heals']})")
    print(
        f"  Plugin Arena : {info['arena_used_bytes']:,} B used / "
        f"{info['arena_free_bytes']:,} B free (staging cap: {info['stage_cap_bytes']:,} B)"
    )
    print(
        f"  UI / OSD FB  : open={info['ui_visible']}, "
        f"FB0=0x{info['fb0_addr']:08X} ({info['fb_width']}x{info['fb_height']}), "
        f"ring_log_seq={info['ring_log_seq']}"
    )


def cmd_ledger(ptp: S5PtpClient, _args: argparse.Namespace) -> None:
    _, _, data = ptp.transact(OP_LEDGER, expect_data_in=True)
    led = parse_ledger(data)
    print(
        f"Plugin Ledger (drive={led['list_drive']}:, list_found={led['list_found']}, "
        f"loaded={led['loaded_count']}/{led['listed_count']}, failed={led['failed_count']}, "
        f"arena_used={led['arena_used_bytes']:,} B)"
    )
    if led["trace"]:
        print(f"  Trace: {led['trace']}")
    print(f"  {'SLOT':>4}  {'NAME':<16} {'STATUS':<10} {'LOAD_BASE':<10} {'PAYLOAD':>8} {'BSS':>8} {'CRC32':<10} {'RC':>4}")
    for r in led["records"]:
        print(
            f"  {r['slot']:>4}  {r['name']:<16} {r['status_name']:<10} "
            f"0x{r['load_base']:08X} {r['payload_size']:>8} {r['bss_size']:>8} "
            f"0x{r['crc32']:08X} {r['init_rc']:>4}"
        )


def _auto_build_plugin(src_path: Path) -> Path:
    repo_root = Path(__file__).resolve().parent.parent
    build_script = repo_root / "tools" / "build_devkit.py"
    print(f"[build] Compiling {src_path.name} via build_devkit.py --mod-only ...")
    subprocess.run([sys.executable, str(build_script), "--mod-only"], check=True)
    out_s5p = repo_root / "out" / "mods" / f"{src_path.stem}.s5p"
    if not out_s5p.is_file():
        raise SystemExit(f"Expected built plugin not found: {out_s5p}")
    return out_s5p


def cmd_push(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    target = Path(args.file)
    if target.suffix.lower() == ".c" or args.build:
        target = _auto_build_plugin(target)
    if not target.is_file():
        raise SystemExit(f"Plugin file not found: {target}")

    s5p_bytes = target.read_bytes()
    if len(s5p_bytes) < 32 or s5p_bytes[:4] != b"S5P3":
        raise SystemExit(f"Not a valid S5P3 plugin binary: {target}")
    max_s5p = MAX_TX_CHUNK - 32
    if len(s5p_bytes) > max_s5p:
        raise SystemExit(
            f"Plugin binary too large for 256 KiB DevLink staging buffer: "
            f"{len(s5p_bytes):,} B > {max_s5p:,} B ({target})"
        )

    name = args.name or target.name
    name_raw = name.encode("ascii")
    if len(name_raw) == 0 or len(name_raw) >= 32:
        raise SystemExit(f"Plugin name must be 1..31 ASCII chars: {name!r}")

    payload = name_raw.ljust(32, b"\x00") + s5p_bytes
    flags = 1 if args.persist else 0

    t0 = time.perf_counter()
    rc, params, _ = ptp.transact(OP_PUSH_PLUGIN, (flags, len(payload)), data_out=payload)
    dt_ms = (time.perf_counter() - t0) * 1000.0

    st = params[0] if len(params) > 0 else 0xFF
    load_base = params[1] if len(params) > 1 else 0
    slot = params[2] if len(params) > 2 else 0xFFFFFFFF
    init_rc = struct.unpack("<i", struct.pack("<I", params[3]))[0] if len(params) > 3 else 0
    persisted = params[4] if len(params) > 4 else 0
    st_name = PLG_STATUS_NAMES.get(st, str(st))

    if rc != PTP_RC_OK or st != 0:
        raise SystemExit(
            f"[FAIL] PUSH {name} ({len(s5p_bytes)} B) -> rc=0x{rc:04X}, status={st_name}, "
            f"slot={slot}, init_rc={init_rc} ({dt_ms:.1f} ms)"
        )
    if args.persist and persisted == 0:
        raise SystemExit(
            f"[FAIL] Hot-loaded {name} into RAM (slot={slot}, base=0x{load_base:08X}), "
            f"but --persist failed to write A:\\MODS\\{name} to SD card "
            f"(check SD card insertion and FAT32 8.3 filename)."
        )
    print(
        f"[OK] Hot-loaded {name} ({len(s5p_bytes):,} B) -> slot={slot}, base=0x{load_base:08X}, "
        f"init_rc={init_rc}, persisted={persisted} ({dt_ms:.1f} ms)"
    )


def cmd_unload(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    name_raw = args.name.encode("ascii")
    if len(name_raw) == 0 or len(name_raw) >= 32:
        raise SystemExit(f"Invalid plugin name: {args.name!r}")
    rc, params, _ = ptp.transact(OP_UNLOAD_PLUGIN, (), data_out=name_raw.ljust(32, b"\x00"))
    if rc != PTP_RC_OK:
        raise SystemExit(f"[FAIL] UNLOAD {args.name} -> rc=0x{rc:04X} params={params}")
    print(f"[OK] Unloaded {args.name} (stock hooks & UI restored)")


def cmd_log(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    src_id = LOG_SRC_MAP[args.src]
    if not args.follow:
        try:
            _, _, data = ptp.transact(OP_LOG_READ, (src_id,), expect_data_in=True)
        except PtpError as exc:
            if exc.rc == PTP_RC_ACCESS_DENIED:
                raise SystemExit(
                    "[BLOCKED] Camera debug log is OFF. Enable '全局设置 -> 配置管理 -> 调试日志' first."
                ) from exc
            raise
        sys.stdout.write(data.decode("utf-8", "replace"))
        if data and not data.endswith(b"\n"):
            sys.stdout.write("\n")
        return

    if src_id != 0:
        raise SystemExit("--follow is only supported for --src ring")
    last_text = ""
    print("[devlink] Following live camera ring log (Ctrl-C to stop)...", file=sys.stderr)
    try:
        while True:
            try:
                _, _, data = ptp.transact(OP_LOG_READ, (0,), expect_data_in=True)
            except PtpError as exc:
                if exc.rc == PTP_RC_ACCESS_DENIED:
                    raise SystemExit(
                        "[BLOCKED] Camera debug log is OFF. Enable '全局设置 -> 配置管理 -> 调试日志' first."
                    ) from exc
                raise
            text = data.decode("utf-8", "replace")
            if text != last_text:
                if last_text and text.startswith(last_text):
                    sys.stdout.write(text[len(last_text):])
                else:
                    sys.stdout.write(text)
                sys.stdout.flush()
                last_text = text
            time.sleep(0.3)
    except KeyboardInterrupt:
        pass


def _validate_fat83_path(remote: str, *, for_write: bool = False) -> bytes:
    """Validate strict FAT32 8.3 SD path (e.g. A:\\MODS\\LUT17.S5P) before PTP transfer."""
    try:
        raw = remote.encode("ascii")
    except UnicodeEncodeError as exc:
        raise SystemExit(f"Remote SD path must be ASCII: {remote!r}") from exc
    if len(raw) == 0 or len(raw) >= 64:
        raise SystemExit(f"Remote SD path must be 1..63 ASCII chars: {remote!r}")
    if len(remote) < 4 or remote[0] not in ("A", "B") or remote[1:3] != ":\\":
        raise SystemExit(f"Remote SD path must start with uppercase A:\\ or B:\\ : {remote!r}")
    parts = remote[3:].split("\\")
    for idx, seg in enumerate(parts):
        if not seg or seg in (".", ".."):
            raise SystemExit(f"Illegal empty or relative segment in SD path: {remote!r}")
        is_last = idx == len(parts) - 1
        if "." in seg:
            if not is_last:
                raise SystemExit(f"FAT32 8.3 violation (directory segment cannot contain '.'): {remote!r}")
            if seg.count(".") > 1:
                raise SystemExit(f"FAT32 8.3 violation (multiple dots) in {remote!r}")
            stem, ext = seg.split(".", 1)
            if not (1 <= len(stem) <= 8) or not (1 <= len(ext) <= 3):
                raise SystemExit(f"FAT32 8.3 violation (stem<=8, ext<=3) in {remote!r}")
            if not all(c.isalnum() or c in "_-" for c in stem + ext):
                raise SystemExit(f"FAT32 8.3 violation (illegal character) in {remote!r}")
        else:
            if not (1 <= len(seg) <= 8):
                raise SystemExit(f"FAT32 8.3 violation (segment>8) in {remote!r}")
            if not all(c.isalnum() or c in "_-" for c in seg):
                raise SystemExit(f"FAT32 8.3 violation (illegal character) in {remote!r}")
    if for_write and remote.upper().endswith(".UPD"):
        raise SystemExit(f"Refusing to write firmware .UPD file via DevLink: {remote!r}")
    return raw


def cmd_mem(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    addr = int(args.addr, 0)
    total = int(args.length, 0)
    if total <= 0:
        raise SystemExit("Length must be > 0")
    if addr < 0 or addr + total > 0x100000000:
        raise SystemExit(f"Address range 0x{addr:X}+{total} overflows 32-bit address space")
    if not getattr(args, "allow_mmio", False) and (addr < 0x80000000 and (addr + total) > 0x70000000):
        raise SystemExit(
            f"Refusing to read hazardous MMIO range 0x{addr:08X}..0x{addr + total - 1:08X} "
            "(clear-on-read registers like GICC_IAR/NAND FIFO can hang camera; pass --allow-mmio to override)"
        )

    t0 = time.perf_counter()
    out = bytearray()
    cur = addr
    rem = total
    while rem > 0:
        chunk = min(rem, MAX_TX_CHUNK)
        _, _, data = ptp.transact(OP_MEM_READ, (cur, chunk), expect_data_in=True)
        out.extend(data)
        cur += len(data)
        rem -= len(data)
        if len(data) < chunk:
            break
    dt = time.perf_counter() - t0
    mbps = (len(out) / (1024 * 1024)) / max(dt, 1e-6)
    print(f"[OK] Read {len(out):,} B from 0x{addr:08X} in {dt*1000:.1f} ms ({mbps:.2f} MiB/s)")

    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(bytes(out))
        print(f"  Saved -> {args.out}")

    if args.audit_ff:
        non_ff = [i for i, b in enumerate(out) if b != 0xFF]
        print(f"  0xFF Audit: non_0xFF={len(non_ff)} / {len(out):,} B")
        if non_ff:
            first_i = non_ff[0]
            print(f"    First non-0xFF at 0x{addr + first_i:08X} (+0x{first_i:X}) = 0x{out[first_i]:02X}")
    elif not args.out:
        # Print concise hex dump (first 256 bytes)
        preview = out[:256]
        for off in range(0, len(preview), 16):
            row = preview[off : off + 16]
            hexs = " ".join(f"{b:02x}" for b in row)
            asc = "".join(chr(b) if 32 <= b < 127 else "." for b in row)
            print(f"  0x{addr + off:08X}: {hexs:<47}  {asc}")
        if len(out) > 256:
            print(f"  ... ({len(out) - 256:,} more bytes; pass --out <file> to save all)")


def cmd_key(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    key_str = args.key.lower()
    if key_str in UI_KEY_MAP:
        code = UI_KEY_MAP[key_str]
    else:
        code = int(key_str, 0)
    rc, _, _ = ptp.transact(OP_KEY_INJECT, (code,))
    if rc != PTP_RC_OK:
        raise SystemExit(f"[FAIL] KEY_INJECT 0x{code:X} -> rc=0x{rc:04X}")
    print(f"[OK] Injected UI key '{args.key}' (0x{code:X})")


def _parse_phys_key_token(tok: str, default_hold: int) -> tuple[int, int, int]:
    parts = tok.split(":")
    head = parts[0].lower()
    if head in PHYS_KEY_MAP:
        if len(parts) > 2:
            raise SystemExit(f"[FAIL] invalid key token '{tok}' (expected name[:hold_ms])")
        bank, mask = PHYS_KEY_MAP[head]
        hold = int(parts[1], 0) if len(parts) == 2 else default_hold
    elif len(parts) in (2, 3):
        try:
            bank = int(parts[0], 0)
            mask = int(parts[1], 0)
            hold = int(parts[2], 0) if len(parts) == 3 else default_hold
        except ValueError as exc:
            raise SystemExit(f"[FAIL] invalid bank:mask[:hold_ms] token '{tok}': {exc}") from exc
    else:
        raise SystemExit(f"[FAIL] unknown key '{tok}'. Known: {', '.join(sorted(PHYS_KEY_MAP))}")

    if bank < 0 or bank > 2:
        raise SystemExit(f"[FAIL] invalid bank {bank} in '{tok}' (expected 0..2)")
    if mask <= 0 or mask > 0xFFFFFFFF:
        raise SystemExit(f"[FAIL] invalid mask 0x{mask:X} in '{tok}' (expected 1..0xFFFFFFFF)")
    if hold < 0 or hold > PHYS_KEY_MAX_HOLD_MS:
        raise SystemExit(f"[FAIL] invalid hold {hold} ms in '{tok}' (expected 0..{PHYS_KEY_MAX_HOLD_MS})")
    return bank, mask, hold


def cmd_press(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    """Queue stock physical key presses: `press menu down set`, `press shutter:300`, `press 0:0x10:100`."""
    if args.flush:
        rc, par, _ = ptp.transact(OP_PHYS_KEY, (PHYS_KEY_CTRL_BANK, 0, 1))
        if rc != PTP_RC_OK:
            raise SystemExit(f"[FAIL] PHYS_KEY flush -> rc=0x{rc:04X} (old S5_DK.BIN without 0x9D0C?)")
        print(f"[OK] Flushed remote physical key queue (pending: {par[0] if par else '?'})")
        if not args.keys and not args.pending and not args.wait_idle:
            return

    if args.pending and not args.keys:
        rc, par, _ = ptp.transact(OP_PHYS_KEY, (PHYS_KEY_CTRL_BANK, 0, 0))
        if rc != PTP_RC_OK:
            raise SystemExit(f"[FAIL] PHYS_KEY query -> rc=0x{rc:04X}")
        print(f"[OK] Remote physical key queue pending: {par[0] if par else '?'}")
        return

    if not args.keys and not args.wait_idle:
        raise SystemExit("[FAIL] specify one or more keys, or --pending / --flush / --wait-idle")

    retry_timeout = max(0.2, float(args.retry_timeout))
    for tok in args.keys:
        bank, mask, hold = _parse_phys_key_token(tok, args.hold)
        deadline = time.monotonic() + retry_timeout
        while True:
            rc, par, _ = ptp.transact(OP_PHYS_KEY, (bank, mask, hold))
            if rc == PTP_RC_OK:
                break
            if rc == PTP_RC_DEVICE_BUSY:
                if time.monotonic() >= deadline:
                    raise SystemExit(f"[FAIL] PHYS_KEY {tok}: queue remained full for {retry_timeout:.1f}s")
                time.sleep(0.05)
                continue
            if rc == PTP_RC_INVALID_PARAM:
                raise SystemExit(f"[FAIL] PHYS_KEY {tok}: invalid parameter (bank={bank}, mask=0x{mask:08X})")
            raise SystemExit(f"[FAIL] PHYS_KEY {tok} -> rc=0x{rc:04X} (old S5_DK.BIN without PHYS_KEY?)")
        print(f"[OK] {tok:<14} bank={bank} mask=0x{mask:08X} hold={hold} ms (pending: {par[0] if par else '?'})")
        if not args.no_wait:
            time.sleep((hold + 80) / 1000.0 + max(0, args.gap) / 1000.0)

    if args.wait_idle:
        deadline = time.monotonic() + retry_timeout
        while True:
            rc, par, _ = ptp.transact(OP_PHYS_KEY, (PHYS_KEY_CTRL_BANK, 0, 0))
            if rc != PTP_RC_OK:
                raise SystemExit(f"[FAIL] PHYS_KEY wait-idle -> rc=0x{rc:04X}")
            pend = par[0] if par else 0
            if pend == 0:
                print("[OK] Remote physical key queue drained (pending=0)")
                break
            if time.monotonic() >= deadline:
                raise SystemExit(f"[FAIL] PHYS_KEY wait-idle timed out (pending={pend})")
            time.sleep(0.05)


def cmd_screen(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    try:
        from PIL import Image  # type: ignore
    except ImportError as exc:
        raise SystemExit("Pillow is required for screen PNG export (pip install pillow)") from exc

    fb_bytes = OSD_FB_BYTES
    t0 = time.perf_counter()
    raw = bytearray()
    off = 0
    while off < fb_bytes:
        chunk = min(fb_bytes - off, MAX_TX_CHUNK)
        _, _, data = ptp.transact(OP_SCREEN_GRAB, (off, chunk, args.fb), expect_data_in=True)
        raw.extend(data)
        off += len(data)
        if len(data) < chunk:
            break
    dt_ms = (time.perf_counter() - t0) * 1000.0
    if len(raw) < fb_bytes:
        raise SystemExit(
            f"Short framebuffer read: {len(raw)} / {fb_bytes} B "
            f"(ensure camera runs DevLink with 1024-stride S5_OSD_FB_BYTES)"
        )

    # Hardware layout: 1024 px physical stride, visible 960x640 top-left, little-endian [A,B,G,R]
    img = Image.frombytes(
        "RGBA", (OSD_FB_STRIDE, OSD_FB_HEIGHT), bytes(raw), "raw", "ABGR"
    ).crop((0, 0, OSD_FB_WIDTH, OSD_FB_HEIGHT))
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    img.save(out_path)
    print(f"[OK] Saved {OSD_FB_WIDTH}x{OSD_FB_HEIGHT} OSD screenshot (FB{args.fb}) -> {out_path} ({dt_ms:.1f} ms)")


def cmd_put(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    src = Path(args.local)
    if not src.is_file():
        raise SystemExit(f"Local file not found: {src}")
    fsize = src.stat().st_size
    if fsize >= 0x80000000:
        raise SystemExit(f"File too large for 32-bit DevLink upload ({fsize:,} B >= 2 GiB): {src}")
    remote_raw = _validate_fat83_path(args.remote, for_write=True)
    data = src.read_bytes()
    path_hdr = remote_raw.ljust(64, b"\x00")

    if len(data) > MAX_TX_CHUNK - 64:
        _, _, ping_data = ptp.transact(OP_PING, expect_data_in=True)
        info = parse_devlink_info(ping_data)
        if info["version"] < 2:
            raise SystemExit(
                f"[FAIL] Camera runs DevLink v{info['version']} (< v2 streaming); cannot safely upload "
                f"{len(data):,} B > {MAX_TX_CHUNK - 64:,} B without truncating {args.remote}. "
                "Update A:\\S5_DK.BIN via SD card or SSH first."
            )

    t0 = time.perf_counter()
    chunks_sent = 0
    if len(data) <= MAX_TX_CHUNK - 64:
        payload = path_hdr + data
        flags = FWR_OPEN | FWR_CLOSE | FWR_MKDIR
        rc, params, _ = ptp.transact(OP_FILE_WRITE, (len(payload), flags), data_out=payload)
        if rc != PTP_RC_OK:
            raise SystemExit(f"[FAIL] PUT {src} -> {args.remote}: rc=0x{rc:04X} params={params}")
        chunks_sent = 1
    else:
        off = 0
        opened = False
        try:
            while off < len(data):
                if not opened:
                    take = min(FILE_WRITE_CHUNK - 64, len(data) - off)
                    is_last = (off + take) >= len(data)
                    flags = FWR_OPEN | FWR_MKDIR | (FWR_CLOSE if is_last else 0)
                    payload = path_hdr + data[off : off + take]
                    opened = True
                else:
                    take = min(FILE_WRITE_CHUNK, len(data) - off)
                    is_last = (off + take) >= len(data)
                    flags = FWR_CONT | (FWR_CLOSE if is_last else 0)
                    payload = data[off : off + take]
                rc, params, _ = ptp.transact(OP_FILE_WRITE, (len(payload), flags), data_out=payload)
                if rc != PTP_RC_OK:
                    raise SystemExit(
                        f"[FAIL] PUT {src} -> {args.remote} @ offset {off:,}: rc=0x{rc:04X} params={params}"
                    )
                off += take
                chunks_sent += 1
                if is_last:
                    opened = False
        except BaseException:
            if opened:
                try:
                    ptp.transact(OP_FILE_WRITE, (0, FWR_CLOSE), data_out=b"")
                except Exception:
                    pass
            raise

    dt = time.perf_counter() - t0
    if chunks_sent > 1:
        mbps = (len(data) / (1024 * 1024)) / max(dt, 1e-6)
        print(
            f"[OK] Uploaded {src} ({len(data):,} B, {chunks_sent} chunks) -> "
            f"{args.remote} ({dt*1000:.1f} ms, {mbps:.2f} MiB/s)"
        )
    else:
        print(f"[OK] Uploaded {src} ({len(data):,} B) -> {args.remote} ({dt*1000:.1f} ms)")


def cmd_get(ptp: S5PtpClient, args: argparse.Namespace) -> None:
    remote_raw = _validate_fat83_path(args.remote)
    rc, _, _ = ptp.transact(OP_SET_PATH, (), data_out=remote_raw.ljust(64, b"\x00"))
    if rc != PTP_RC_OK:
        raise SystemExit(f"[FAIL] SET_PATH {args.remote}: rc=0x{rc:04X}")

    t0 = time.perf_counter()
    out = bytearray()
    off = 0
    chunks = 0
    while True:
        rc, params, data = ptp.transact(OP_FILE_READ, (off, MAX_TX_CHUNK), expect_data_in=True)
        out.extend(data)
        off += len(data)
        chunks += 1
        eof = params[1] if len(params) >= 2 else (1 if len(data) < MAX_TX_CHUNK else 0)
        if not data or eof == 1:
            break
    dt = time.perf_counter() - t0
    dst = Path(args.local)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(bytes(out))
    if chunks > 1:
        mbps = (len(out) / (1024 * 1024)) / max(dt, 1e-6)
        print(
            f"[OK] Downloaded {args.remote} ({len(out):,} B, {chunks} chunks) -> "
            f"{dst} ({dt*1000:.1f} ms, {mbps:.2f} MiB/s)"
        )
    else:
        print(f"[OK] Downloaded {args.remote} ({len(out):,} B) -> {dst} ({dt*1000:.1f} ms)")


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Luminol DevLink USB-C PTP Live Loader & Debugger (04DA:2382)")
    ap.add_argument("--pid", type=lambda s: int(s, 0), default=None, help="Override USB PID (default: 0x2382)")
    ap.add_argument("--timeout", type=int, default=10000, help="USB transfer timeout in ms (default: 10000)")
    ap.add_argument("--no-session", action="store_true", help="Skip PTP OpenSession before command")

    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("ping", help="Query DevLink status, arena headroom, and active hooks")
    sub.add_parser("ledger", help="Display full loaded/unloaded plugin ledger")

    p_push = sub.add_parser("push", help="Hot-load or hot-reload a .s5p plugin (or .c source) over USB")
    p_push.add_argument("file", help="Path to .s5p binary or plugins/<name>.c source")
    p_push.add_argument("--name", help="Override plugin name in ledger (default: filename)")
    p_push.add_argument("--persist", action="store_true", help="Also persist .s5p to A:\\MODS\\<name> on SD")
    p_push.add_argument("--build", action="store_true", help="Rebuild plugin via build_devkit.py before push")

    p_un = sub.add_parser("unload", help="Cleanly hot-unload a plugin & restore stock hooks/UI")
    p_un.add_argument("name", help="Plugin filename (e.g. cavetst.s5p)")

    p_log = sub.add_parser("log", help="Read persistent 4KB ring log or SD log files")
    p_log.add_argument("--src", choices=sorted(LOG_SRC_MAP.keys()), default="ring")
    p_log.add_argument("-f", "--follow", action="store_true", help="Continuously tail ring log")

    p_mem = sub.add_parser("mem", help="Read-only safe DRAM dump (e.g. live 4.53 MiB PB3 cave audit)")
    p_mem.add_argument("addr", help="Start VA (hex or dec, e.g. 0x07A60000)")
    p_mem.add_argument("length", help="Byte length (hex or dec, e.g. 0x4EB000)")
    p_mem.add_argument("--out", help="Write raw bytes to file")
    p_mem.add_argument("--audit-ff", action="store_true", help="Count non-0xFF bytes across dumped range")
    p_mem.add_argument("--allow-mmio", action="store_true", help="Allow reading hazardous 0x70000000..0x7FFFFFFF MMIO registers")

    p_key = sub.add_parser("key", help="Inject synthetic UI key (up/down/left/right/center/back/open/close)")
    p_key.add_argument("key", help="Key name or integer S5_UI_KEY_* code")

    p_prs = sub.add_parser("press", help="Press stock camera physical keys remotely (0x9D0C PHYS_KEY)")
    p_prs.add_argument("keys", nargs="*", help="name[:hold_ms] or bank:mask[:hold_ms]; e.g. menu down set shutter:300")
    p_prs.add_argument("--hold", type=int, default=60, help="Default hold time in ms (default 60)")
    p_prs.add_argument("--gap", type=int, default=150, help="Extra pause between keys in ms (default 150)")
    p_prs.add_argument("--no-wait", action="store_true", help="Queue keys immediately without host sleep between keys")
    p_prs.add_argument("--wait-idle", action="store_true", help="Poll camera until remote physical key queue drains to 0")
    p_prs.add_argument("--pending", action="store_true", help="Query number of pending queued physical keys")
    p_prs.add_argument("--flush", action="store_true", help="Safely abort/flush remote physical key queue (releases held key)")
    p_prs.add_argument("--retry-timeout", type=float, default=10.0, help="Max wait seconds for DeviceBusy / --wait-idle")

    p_scr = sub.add_parser("screen", help="Capture live 960x640 RGBA8888 OSD framebuffer to PNG")
    p_scr.add_argument("out", help="Output PNG path")
    p_scr.add_argument("--fb", type=int, choices=(0, 1), default=0, help="Framebuffer index (0 or 1)")

    p_put = sub.add_parser("put", help="Upload a file to camera SD (strict FAT32 8.3 path)")
    p_put.add_argument("local", help="Local source file")
    p_put.add_argument("remote", help="Camera SD path, e.g. A:\\SFX\\01.WAV")

    p_get = sub.add_parser("get", help="Download a file from camera SD")
    p_get.add_argument("remote", help="Camera SD path, e.g. A:\\S5_DK.LOG")
    p_get.add_argument("local", help="Local destination path")
    return ap


def main() -> None:
    ap = build_parser()
    args = ap.parse_args()

    # Run any local build BEFORE claiming the camera USB interface so compile
    # errors or long builds never stall/hold the live camera USB session.
    if args.cmd == "push":
        target = Path(args.file)
        if target.suffix.lower() == ".c" or args.build:
            args.file = str(_auto_build_plugin(target))
            args.build = False

    ptp = S5PtpClient(pid=args.pid, timeout_ms=args.timeout)
    try:
        if not args.no_session:
            ptp.open_session()
        handlers = {
            "ping": cmd_ping,
            "ledger": cmd_ledger,
            "push": cmd_push,
            "unload": cmd_unload,
            "log": cmd_log,
            "mem": cmd_mem,
            "key": cmd_key,
            "press": cmd_press,
            "screen": cmd_screen,
            "put": cmd_put,
            "get": cmd_get,
        }
        handlers[args.cmd](ptp, args)
    finally:
        ptp.close()


if __name__ == "__main__":
    main()
