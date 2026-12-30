#!/usr/bin/env python3
r"""LumiMod DC-S5 Direct Wire v2.0 Rapid Remote Debug CLI (Zero-Crypto, Millisecond RTT!).

Talks directly to Core's built-in Debug SSH (Network -> Debug SSH, port 2222) over raw TCP using the ultra-lean 8-byte binary frame protocol
(`S5_WIRE_MAGIC = 0x3553`, 4,088 B max chunks, pipelined AUTH + EXEC in 1 packet, persistent
multi-command sessions, zero OpenSSH / crypto overhead):

Examples:
  # 1. Build (--mod-only), upload lut17.s5p, verify on-camera CRC32, toast LCD, and reboot:
  python tools/s5_ssh_dev.py --host 192.168.54.1 deploy lut17.s5p --build --reboot

  # 2. Interactive persistent debug shell (0 ms per command, single TCP connection!):
  python tools/s5_ssh_dev.py --host 192.168.54.1 shell

  # 3. Interactive "Cheat-Engine" RAM diff workflow over 1 persistent connection:
  python tools/s5_ssh_dev.py --host 192.168.54.1 diff 0x08CC0000 0x4000

  # 4. Run any single command (cam_info, trace_add, mem_find, bt_scan, udp_echo, etc.):
  python tools/s5_ssh_dev.py --host 192.168.54.1 exec "cam_info"

  # 5. Pull live ring log or dump 128 KB eep_adj to PC:
  python tools/s5_ssh_dev.py --host 192.168.54.1 logs
  python tools/s5_ssh_dev.py --host 192.168.54.1 dump 0x062E0000 0x20000 eep_adj.bin

  # 6. Zero-reboot CPU3 Linux shell (c3), RTOS plugin hot-reload/push (mod), and RAM C hotrun:
  python tools/s5_ssh_dev.py --host 192.168.54.1 c3 "cat /proc/version; cat /proc/interrupts"
  python tools/s5_ssh_dev.py --host 192.168.54.1 mod list
  python tools/s5_ssh_dev.py --host 192.168.54.1 mod push lut17 --build
  python tools/s5_ssh_dev.py --host 192.168.54.1 hotrun -c 'hr_str(ctx, "tick="); hr_u32(ctx, api->tick_ms()); hr_str(ctx, "\n"); return 0;'
"""

from __future__ import annotations

import argparse
import bisect
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

DEVKIT_ROOT = Path(__file__).resolve().parent.parent

S5_WIRE_MAGIC       = 0x3553
S5_WIRE_MAX_PAYLOAD = 4088
S5_FRM_AUTH         = 0x01
S5_FRM_EXEC         = 0x02
S5_FRM_DATA         = 0x03
S5_FRM_STDERR       = 0x04
S5_FRM_EOF          = 0x05
S5_FRM_EXIT         = 0x06
S5_FRM_ERR          = 0x07

S5_PLG_HDR_MAGIC       = 0x33503553  # "S5P3"
S5_PLG_ABI_MAJOR       = 3
S5_PLG_HDR_FLAG_HOTRUN = 1 << 0

HOTRUN_LD_TEMPLATE = """\
MEMORY
{
  HOTRUN_CODE (rwx) : ORIGIN = 0x00000000, LENGTH = 0x00010000
}
ENTRY(s5_hotrun_main)
SECTIONS
{
  .text : ALIGN(4) {
    KEEP(*(.text.s5_hotrun_main))
    *(.text .text.*)
  } > HOTRUN_CODE
  .rodata : ALIGN(4) {
    *(.rodata .rodata.*)
  } > HOTRUN_CODE
  .data : ALIGN(4) {
    *(.data .data.*)
  } > HOTRUN_CODE
  __s5_payload_end = ALIGN(4);
  .bss (NOLOAD) : ALIGN(4) {
    __s5_bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(4);
    __s5_bss_end = .;
  } > HOTRUN_CODE
  /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.note*) }
}
ASSERT(__s5_bss_end <= ORIGIN(HOTRUN_CODE) + LENGTH(HOTRUN_CODE), "HOTRUN_CODE overflow!");
"""

HOTRUN_INLINE_TEMPLATE = """\
#include "s5_plugin_abi.h"
#include "generated/s5_fw_api.h"

void *memset(void *dst, int c, unsigned int n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, unsigned int n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static S5CoreApi s_api;

static inline void hr_str(S5HotRunCtx *c, const char *s) { c->out_str(c, s); }
static inline void hr_u32(S5HotRunCtx *c, uint32_t v)    { c->out_u32(c, v); }
static inline void hr_hex(S5HotRunCtx *c, uint32_t v)    { c->out_hex(c, v); }

__attribute__((section(".text.s5_hotrun_main")))
int32_t s5_hotrun_main(S5HotRunCtx *ctx) {
    if (s5_hotrun_bind_api(ctx, &s_api) != 0)
        return -1;
    const S5CoreApi *api = &s_api;
    (void)api;
    (void)ctx;
%s
}
"""


def pack_frame(ftype: int, payload: bytes = b"") -> bytes:
    return struct.pack("<HBBI", S5_WIRE_MAGIC, ftype, 0, len(payload)) + payload


class S5WireClient:
    """Zero-dependency direct TCP client for LumiMod DC-S5 Wire v2.0."""

    def __init__(self, host: str, port: int = 2222, password: str = "", timeout: float = 30.0) -> None:
        self.host = host
        self.port = port
        self.password = password
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self._buf = bytearray()
        self._authed = False

    def __enter__(self) -> "S5WireClient":
        self.connect()
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def connect(self) -> None:
        if self.sock is not None:
            return
        s = socket.create_connection((self.host, self.port), timeout=self.timeout)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.settimeout(self.timeout)
        self.sock = s
        self._buf.clear()
        self._authed = False

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None
        self._authed = False

    def _recv_exact(self, n: int) -> bytes:
        if self.sock is None:
            raise ConnectionError("socket not connected")
        while len(self._buf) < n:
            chunk = self.sock.recv(max(4096, n - len(self._buf)))
            if not chunk:
                raise ConnectionError("remote closed connection")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def recv_frame(self) -> tuple[int, bytes]:
        hdr = self._recv_exact(8)
        magic, ftype, _flags, plen = struct.unpack("<HBBI", hdr)
        if magic != S5_WIRE_MAGIC or plen > S5_WIRE_MAX_PAYLOAD:
            raise ValueError(f"invalid wire frame header: magic=0x{magic:04X} len={plen}")
        pay = self._recv_exact(plen) if plen else b""
        return ftype, pay

    def auth(self) -> None:
        if self._authed:
            return
        if self.sock is None:
            raise ConnectionError("socket not connected")
        self.sock.sendall(pack_frame(S5_FRM_AUTH, self.password.encode("utf-8")))
        ftype, pay = self.recv_frame()
        if ftype != S5_FRM_AUTH:
            raise PermissionError(pay.decode("utf-8", errors="replace").strip() or "auth failed")
        self._authed = True

    def exec_cmd(self, command: str, stdin_bytes: bytes | None = None) -> tuple[int, bytes, bytes]:
        """Run one command; pipelines AUTH + EXEC (+ small stdin) on fresh connections for 1-RTT speed."""
        if self.sock is None:
            self.connect()
        if self.sock is None:
            raise ConnectionError("socket not connected")

        if not self._authed:
            # Authenticate before streaming large uploads so auth/lockout errors surface cleanly
            if stdin_bytes is not None and len(stdin_bytes) > S5_WIRE_MAX_PAYLOAD:
                self.sock.sendall(pack_frame(S5_FRM_AUTH, self.password.encode("utf-8")))
                ftype, pay = self.recv_frame()
                if ftype != S5_FRM_AUTH:
                    self.close()
                    raise PermissionError(pay.decode("utf-8", errors="replace").strip() or "auth failed")
                self._authed = True

        out_pkt = bytearray()
        need_auth_reply = False
        if not self._authed:
            out_pkt.extend(pack_frame(S5_FRM_AUTH, self.password.encode("utf-8")))
            need_auth_reply = True
        out_pkt.extend(pack_frame(S5_FRM_EXEC, command.encode("utf-8")))

        if stdin_bytes is not None:
            off = 0
            while off < len(stdin_bytes):
                chunk = stdin_bytes[off : off + S5_WIRE_MAX_PAYLOAD]
                out_pkt.extend(pack_frame(S5_FRM_DATA, chunk))
                off += len(chunk)
            out_pkt.extend(pack_frame(S5_FRM_EOF))

        write_err: OSError | None = None
        try:
            self.sock.sendall(out_pkt)
        except (BrokenPipeError, ConnectionResetError) as exc:
            write_err = exc

        if need_auth_reply:
            try:
                ftype, pay = self.recv_frame()
            except (EOFError, OSError):
                if write_err is not None:
                    raise write_err
                raise
            if ftype != S5_FRM_AUTH:
                self.close()
                raise PermissionError(pay.decode("utf-8", errors="replace").strip() or "auth failed")
            self._authed = True

        stdout = bytearray()
        stderr = bytearray()
        while True:
            try:
                ftype, pay = self.recv_frame()
            except (EOFError, OSError):
                if write_err is not None:
                    raise write_err
                raise
            if ftype == S5_FRM_DATA:
                stdout.extend(pay)
            elif ftype == S5_FRM_STDERR:
                stderr.extend(pay)
            elif ftype == S5_FRM_EXIT:
                rc = struct.unpack("<I", pay[:4])[0] if len(pay) >= 4 else 0
                return int(rc), bytes(stdout), bytes(stderr)
            elif ftype == S5_FRM_ERR:
                stderr.extend(pay)
                self.close()
                return 1, bytes(stdout), bytes(stderr)
            else:
                self.close()
                raise ValueError(f"unexpected wire frame type 0x{ftype:02X} (len={len(pay)})")


def run_wire(
    host: str,
    port: int,
    password: str,
    remote_cmd: str,
    stdin_bytes: bytes | None = None,
    timeout: float = 30.0,
) -> tuple[int, bytes, bytes]:
    with S5WireClient(host, port, password, timeout=timeout) as cli:
        return cli.exec_cmd(remote_cmd, stdin_bytes=stdin_bytes)


def cmd_exec(args: argparse.Namespace) -> int:
    rc, out, err = run_wire(args.host, args.port, args.password, args.command)
    if out:
        sys.stdout.buffer.write(out)
    if err:
        sys.stderr.buffer.write(err)
    return rc


def cmd_shell(args: argparse.Namespace) -> int:
    """Persistent zero-reconnect interactive debug shell over 1 TCP socket."""
    with S5WireClient(args.host, args.port, args.password, timeout=60.0) as cli:
        cli.auth()
        print(f"Connected to {args.host}:{args.port} (LumiMod Direct Wire v2.0, type 'help' or 'exit')")
        while True:
            try:
                line = input("s5> ").strip()
            except (EOFError, KeyboardInterrupt):
                print()
                return 0
            if not line:
                continue
            if line in ("exit", "quit"):
                return 0
            t0 = time.perf_counter()
            rc, out, err = cli.exec_cmd(line)
            dt_ms = (time.perf_counter() - t0) * 1000.0
            if out:
                sys.stdout.buffer.write(out)
            if err:
                sys.stderr.buffer.write(err)
            if rc != 0:
                print(f"[rc={rc}, {dt_ms:.1f}ms]", file=sys.stderr)


def cmd_logs(args: argparse.Namespace) -> int:
    remote = f"log_file {args.file}" if args.file else (f"log {args.tail}" if args.tail else "log")
    rc, out, err = run_wire(args.host, args.port, args.password, remote)
    if out:
        sys.stdout.buffer.write(out)
    if err:
        sys.stderr.buffer.write(err)
    return rc


def cmd_push(args: argparse.Namespace) -> int:
    local = Path(args.local)
    if not local.is_file():
        print(f"[ERR] Local file not found: {local}", file=sys.stderr)
        return 1
    data = local.read_bytes()
    exp_crc = zlib.crc32(data) & 0xFFFFFFFF
    t0 = time.perf_counter()
    print(f"[push] {local.name} ({len(data)} B, CRC32=0x{exp_crc:08X}) -> {args.remote}")
    with S5WireClient(args.host, args.port, args.password, timeout=120.0) as cli:
        rc, out, err = cli.exec_cmd(f"send_file {args.remote}", stdin_bytes=data)
        if rc != 0:
            sys.stderr.buffer.write(err or out)
            return rc
        dt = time.perf_counter() - t0
        rate = (len(data) / 1024.0) / max(dt, 1e-6)
        print(f"{out.decode('utf-8', errors='replace').strip()} ({rate:.1f} KB/s)")
        if not args.no_verify:
            rc2, out2, err2 = cli.exec_cmd(f"crc32 {args.remote}")
            exp_tag = f"0x{exp_crc:08X}".encode()
            if rc2 != 0 or exp_tag not in out2:
                print(f"[FAIL] CRC32 verification mismatch! expected=0x{exp_crc:08X}", file=sys.stderr)
                sys.stderr.buffer.write(out2 + err2)
                return 2
            print(f"[PASS] On-camera CRC32 verified: 0x{exp_crc:08X}")
    return 0


def cmd_pull(args: argparse.Namespace) -> int:
    t0 = time.perf_counter()
    rc, out, err = run_wire(args.host, args.port, args.password, f"get_file {args.remote}", timeout=120.0)
    if rc != 0:
        sys.stderr.buffer.write(err or out)
        return rc
    dst = Path(args.local)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(out)
    dt = time.perf_counter() - t0
    rate = (len(out) / 1024.0) / max(dt, 1e-6)
    print(f"[PASS] Saved {len(out)} B -> {dst} (CRC32=0x{zlib.crc32(out) & 0xFFFFFFFF:08X}, {rate:.1f} KB/s)")
    return 0


def cmd_dump(args: argparse.Namespace) -> int:
    t0 = time.perf_counter()
    rc, out, err = run_wire(args.host, args.port, args.password, f"mem_dump {args.addr} {args.length}", timeout=120.0)
    if rc != 0:
        sys.stderr.buffer.write(err or out)
        return rc
    dst = Path(args.output)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(out)
    dt = time.perf_counter() - t0
    rate = (len(out) / 1024.0) / max(dt, 1e-6)
    print(f"[PASS] Dumped {len(out)} B from {args.addr} -> {dst} (CRC32=0x{zlib.crc32(out) & 0xFFFFFFFF:08X}, {rate:.1f} KB/s)")
    return 0


def cmd_deploy(args: argparse.Namespace) -> int:
    if args.build:
        print("[build] Running build_devkit.py --mod-only ...")
        brc = subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "build_devkit.py"), "--mod-only"]).returncode
        if brc != 0:
            return brc

    target = args.target
    cand = Path(target)
    if cand.is_file():
        local = cand
    elif target.upper() == "S5_DK.BIN":
        local = DEVKIT_ROOT / "out" / "S5_DK.BIN"
    else:
        name = target if target.lower().endswith(".s5p") else f"{target}.s5p"
        local = DEVKIT_ROOT / "out" / "mods" / name

    if not local.is_file():
        print(f"[ERR] Artifact not found: {local}", file=sys.stderr)
        return 1

    if local.name.upper() == "S5_DK.BIN":
        remote = f"{args.drive}:\\S5_DK.BIN"
    else:
        remote = f"{args.drive}:\\MODS\\{local.name}"

    data = local.read_bytes()
    exp_crc = zlib.crc32(data) & 0xFFFFFFFF
    with S5WireClient(args.host, args.port, args.password, timeout=120.0) as cli:
        t0 = time.perf_counter()
        print(f"[deploy] {local.name} ({len(data)} B, CRC32=0x{exp_crc:08X}) -> {remote}")
        rc, out, err = cli.exec_cmd(f"send_file {remote}", stdin_bytes=data)
        if rc != 0:
            sys.stderr.buffer.write(err or out)
            return rc
        dt = time.perf_counter() - t0
        print(f"{out.decode('utf-8', errors='replace').strip()} ({(len(data)/1024.0)/max(dt,1e-6):.1f} KB/s)")

        rc2, out2, err2 = cli.exec_cmd(f"crc32 {remote}")
        if rc2 != 0 or f"0x{exp_crc:08X}".encode() not in out2:
            print(f"[FAIL] CRC32 verification mismatch! expected=0x{exp_crc:08X}", file=sys.stderr)
            sys.stderr.buffer.write(out2 + err2)
            return 2
        print(f"[PASS] On-camera CRC32 verified: 0x{exp_crc:08X}")

        cli.exec_cmd(f"toast Deployed_{local.name}")
        if args.beep:
            cli.exec_cmd("beep 1")
        if args.reboot:
            print("[reboot] Triggering safe cold reboot ...")
            rc_r, out_r, err_r = cli.exec_cmd("reboot")
            print((out_r or err_r).decode("utf-8", errors="replace").strip())
            return rc_r
    return 0


def cmd_diff(args: argparse.Namespace) -> int:
    with S5WireClient(args.host, args.port, args.password, timeout=60.0) as cli:
        rc, out, err = cli.exec_cmd(f"mem_snap {args.addr} {args.length}")
        if rc != 0:
            sys.stderr.buffer.write(err or out)
            return rc
        print(out.decode("utf-8", errors="replace").strip())
        step = 1
        while True:
            try:
                ans = input(f"[diff #{step}] Change a camera setting, then press Enter (or 'q' to quit): ").strip().lower()
            except (EOFError, KeyboardInterrupt):
                print()
                return 0
            if ans == "q":
                return 0
            rc, out, err = cli.exec_cmd("mem_diff --update")
            if out:
                sys.stdout.buffer.write(out)
            if err:
                sys.stderr.buffer.write(err)
            step += 1


def _load_build_devkit():
    tools_dir = str(Path(__file__).resolve().parent)
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    import build_devkit  # type: ignore
    return build_devkit


def compile_hotrun_s5p(src_path: Path | None, inline_code: str | None,
                       arm_bin: Path | None = None) -> tuple[bytes, dict]:
    """Compile a C file or inline C snippet into a Gate-3-audited S5P3 (FLAG_HOTRUN) binary."""
    bd = _load_build_devkit()
    arm_dir = arm_bin if arm_bin is not None else bd.DEFAULT_ARM_BIN

    with tempfile.TemporaryDirectory(prefix="s5_hotrun_") as td:
        tdir = Path(td)
        ld_path = tdir / "hotrun.ld"
        ld_path.write_text(HOTRUN_LD_TEMPLATE, encoding="utf-8")

        extra_cflags = ["-mword-relocations"]
        if inline_code is not None:
            c_path = tdir / "snippet.c"
            c_path.write_text(HOTRUN_INLINE_TEMPLATE % inline_code, encoding="utf-8")
            extra_cflags.extend(["-Wno-unused-function", "-Wno-unused-variable"])
        else:
            assert src_path is not None
            c_path = src_path

        payload, bss_sz, syms, max_stk, elf_path = bd.compile_and_link(
            arm_dir, [c_path], None, ld_path, tdir, "hotrun",
            extra_cflags=extra_cflags,
            extra_ld=["-Wl,--emit-relocs"],
            allow_fpu=True,
        )
        if "s5_hotrun_main" not in syms:
            raise RuntimeError("Missing entry symbol 's5_hotrun_main(S5HotRunCtx *ctx)'")
        bss_off = syms["__s5_bss_start"]
        if len(payload) > bss_off:
            raise RuntimeError(f"hotrun payload ({len(payload)} B) exceeds __s5_bss_start ({bss_off} B)")
        if len(payload) < bss_off:
            payload = payload + b"\x00" * (bss_off - len(payload))
        if (len(payload) & 3) != 0:
            raise RuntimeError(f"hotrun payload misaligned ({len(payload)} B)")

        relocs = bd.extract_plugin_relocs(elf_path, len(payload), "hotrun")
        reloc_bytes = struct.pack(f"<{len(relocs)}I", *relocs) if relocs else b""
        entry_off = syms["s5_hotrun_main"] | 1
        crc = zlib.crc32(payload + reloc_bytes) & 0xFFFFFFFF
        hdr = struct.pack(
            "<8I",
            S5_PLG_HDR_MAGIC, S5_PLG_ABI_MAJOR, entry_off,
            len(payload), bss_sz, len(relocs), crc, S5_PLG_HDR_FLAG_HOTRUN,
        )
        blob = hdr + payload + reloc_bytes
        meta = {
            "payload_bytes": len(payload),
            "bss_bytes": bss_sz,
            "reloc_count": len(relocs),
            "total_bytes": len(blob),
            "max_stack_bytes": max_stk,
            "crc32": crc,
        }
        return blob, meta


def cmd_c3(args: argparse.Namespace) -> int:
    """Execute a /bin/bash -c command on CPU3 Linux via s5netd ICC (zero reboot)."""
    cmd_str = " ".join(args.command).strip()
    if not cmd_str:
        print("[ERR] Empty CPU3 command", file=sys.stderr)
        return 1
    rc, out, err = run_wire(args.host, args.port, args.password, f"c3_sh {cmd_str}", timeout=args.timeout)
    if out:
        sys.stdout.buffer.write(out)
    if err:
        sys.stderr.buffer.write(err)
    return rc


def cmd_mod(args: argparse.Namespace) -> int:
    """Zero-reboot RTOS plugin management (list / unload / reload / push)."""
    act = args.action
    if act == "list":
        rc, out, err = run_wire(args.host, args.port, args.password, "mod_list")
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc

    if not args.target:
        print(f"[ERR] 'mod {act}' requires a plugin target name", file=sys.stderr)
        return 1

    if act in ("unload", "reload"):
        verb = "mod_unload" if act == "unload" else "mod_reload"
        rc, out, err = run_wire(args.host, args.port, args.password, f"{verb} {args.target}")
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc

    # act == "push": stream .s5p directly into RTOS RAM & hot-load (0 SD writes, 0 reboot)
    target = args.target
    cand = Path(target)
    stem = cand.stem if cand.suffix.lower() in (".s5p", ".c") else target
    mod_name = f"{stem}.s5p"

    if args.build:
        psrc = DEVKIT_ROOT / "plugins" / f"{stem}.c"
        if not psrc.is_file():
            print(f"[ERR] Plugin source not found for --build: {psrc}", file=sys.stderr)
            return 1
        bd = _load_build_devkit()
        plugin_ld = DEVKIT_ROOT / "sdk" / "include" / "generated" / "s5_plugin.ld"
        if not plugin_ld.is_file():
            print("[build] Missing generated headers; running sdkgen.py ...")
            subprocess.run([sys.executable, str(DEVKIT_ROOT / "tools" / "sdkgen.py")], check=True)
        build_dir = DEVKIT_ROOT / "build"
        mods_out = DEVKIT_ROOT / "out" / "mods"
        build_dir.mkdir(parents=True, exist_ok=True)
        mods_out.mkdir(parents=True, exist_ok=True)
        t0 = time.perf_counter()
        info = bd.build_s5p_plugin(args.arm_bin or bd.DEFAULT_ARM_BIN, psrc, plugin_ld, build_dir, mods_out)
        local = Path(info["path"])
        print(f"[build] {local.name} compiled in {(time.perf_counter() - t0)*1000:.0f} ms")
    elif cand.is_file() and cand.suffix.lower() == ".s5p":
        local = cand
        mod_name = cand.name
    else:
        local = DEVKIT_ROOT / "out" / "mods" / mod_name

    if not local.is_file():
        print(f"[ERR] Plugin artifact not found: {local}", file=sys.stderr)
        return 1

    data = local.read_bytes()
    t0 = time.perf_counter()
    rc, out, err = run_wire(args.host, args.port, args.password, f"mod_push {mod_name}", stdin_bytes=data, timeout=60.0)
    dt_ms = (time.perf_counter() - t0) * 1000.0
    if out:
        sys.stdout.buffer.write(out)
    if err:
        sys.stderr.buffer.write(err)
    if rc == 0:
        print(f"[hot-load] {mod_name} ({len(data)} B) live in RAM in {dt_ms:.0f} ms (0 SD writes, 0 reboot)")
    return rc


def cmd_hotrun(args: argparse.Namespace) -> int:
    """Compile a C file or inline C snippet and execute it once in RTOS RWX RAM (0 SD writes, 0 reboot)."""
    if (args.code is None) == (args.file is None):
        print("[ERR] Provide either a .c file path OR -c '<inline C code>'", file=sys.stderr)
        return 1

    src_path: Path | None = None
    inline_code = args.code
    if inline_code == "-":
        inline_code = sys.stdin.read()
    if args.file is not None:
        src_path = Path(args.file)
        if not src_path.is_file():
            print(f"[ERR] Source file not found: {src_path}", file=sys.stderr)
            return 1

    t0 = time.perf_counter()
    try:
        blob, meta = compile_hotrun_s5p(src_path, inline_code, arm_bin=args.arm_bin)
    except Exception as exc:
        print(f"[ERR] hotrun compile failed: {exc}", file=sys.stderr)
        return 1
    build_ms = (time.perf_counter() - t0) * 1000.0

    if args.save:
        Path(args.save).write_bytes(blob)
    if args.compile_only:
        print(
            f"[hotrun] built {meta['total_bytes']} B (pay={meta['payload_bytes']} B, bss={meta['bss_bytes']} B, "
            f"relocs={meta['reloc_count']}, stack={meta['max_stack_bytes']} B, crc=0x{meta['crc32']:08X}) in {build_ms:.0f} ms"
        )
        return 0

    remote_cmd = f"hotrun {args.arg}" if args.arg else "hotrun"
    t1 = time.perf_counter()
    rc, out, err = run_wire(args.host, args.port, args.password, remote_cmd, stdin_bytes=blob, timeout=args.timeout)
    run_ms = (time.perf_counter() - t1) * 1000.0
    if not args.quiet:
        print(
            f"[hotrun] {meta['total_bytes']} B (stack={meta['max_stack_bytes']} B) "
            f"built={build_ms:.0f}ms run={run_ms:.0f}ms rc={rc}",
            file=sys.stderr,
        )
    if out:
        sys.stdout.buffer.write(out)
    if err:
        sys.stderr.buffer.write(err)
    return rc


_TRACE_MAIN_RE = re.compile(
    r"^(\[\d+ms\] #\d+ )(0x[0-9A-Fa-f]{8})(\(.*? -> 0x[0-9A-Fa-f]{8} lr=)(0x[0-9A-Fa-f]{8})(.*)$"
)
_TRACE_BT_RE = re.compile(r"^(\s*bt:\s*)(.+)$")
_TRACE_DUMP_RE = re.compile(r"^\s*d([01])\[0x[0-9A-Fa-f]{8}\]:\s*([0-9A-Fa-f ]+)\s*$")


def _load_symbol_table() -> dict:
    """Load symbol table from registry/s5_v29.json and optional build/s5_devkit_core.elf."""
    exact: dict[int, str] = {}
    redlines: list[tuple[int, int, str]] = []
    func_map: dict[int, str] = {}

    reg_path = DEVKIT_ROOT / "registry" / "s5_v29.json"
    if reg_path.is_file():
        try:
            reg = json.loads(reg_path.read_text(encoding="utf-8"))
            for fn in reg.get("symbols", []):
                if fn.get("kind") != "func":
                    continue
                addr_s = fn.get("addr")
                name = fn.get("name")
                if addr_s and name:
                    a = int(addr_s, 16) & ~1
                    exact.setdefault(a, name)
                    func_map.setdefault(a, name)
            for hk in reg.get("hooks", []):
                addr_s = hk.get("addr")
                hid = hk.get("id")
                if addr_s and hid:
                    a = int(addr_s, 16) & ~1
                    exact.setdefault(a, f"hook:{hid}")
                    func_map.setdefault(a, f"hook:{hid}")
                tgt_s = hk.get("expected_target")
                if tgt_s and hid:
                    ta = int(tgt_s, 16) & ~1
                    exact.setdefault(ta, f"target:{hid}")
                    func_map.setdefault(ta, f"target:{hid}")
            for rl in reg.get("protected_regions", []):
                lo_s, hi_s, name = rl.get("lo"), rl.get("hi"), rl.get("name")
                if lo_s and hi_s and name:
                    redlines.append((int(lo_s, 16), int(hi_s, 16), f"redline:{name}"))
        except Exception:
            pass

    core_elf = DEVKIT_ROOT / "build" / "s5_devkit_core.elf"
    if core_elf.is_file():
        nm_bin = shutil.which("arm-none-eabi-nm")
        if not nm_bin:
            try:
                bd = _load_build_devkit()
                cand = Path(bd.DEFAULT_ARM_BIN) / "arm-none-eabi-nm"
                if cand.is_file():
                    nm_bin = str(cand)
            except Exception:
                nm_bin = None
        if nm_bin:
            try:
                out = subprocess.check_output([nm_bin, "-n", str(core_elf)], text=True, stderr=subprocess.DEVNULL)
                for line in out.splitlines():
                    parts = line.split()
                    if len(parts) >= 3 and parts[1] in ("T", "t"):
                        a = int(parts[0], 16) & ~1
                        name = f"core:{parts[2]}"
                        exact.setdefault(a, name)
                        func_map.setdefault(a, name)
            except Exception:
                pass

    funcs = sorted(func_map.items(), key=lambda kv: kv[0])
    return {
        "exact": exact,
        "funcs": funcs,
        "func_addrs": [kv[0] for kv in funcs],
        "redlines": redlines,
    }


def _sym_for_pc(pc: int, sym_tbl: dict, try_callsite: bool = False) -> str:
    """Resolve a Thumb PC to an exact symbol, nearby +offset, or redline name."""
    cands = [pc & ~1]
    if try_callsite and (pc & ~1) >= 4:
        cands.append((pc & ~1) - 4)
    if (pc & ~1) >= 0x80000000:
        low = (pc - 0x80000000) & ~1
        cands.append(low)
        if try_callsite and low >= 4:
            cands.append(low - 4)

    exact = sym_tbl["exact"]
    for a in cands:
        if a in exact:
            return exact[a]

    func_addrs = sym_tbl["func_addrs"]
    funcs = sym_tbl["funcs"]
    for a in cands:
        idx = bisect.bisect_right(func_addrs, a) - 1
        if idx >= 0:
            fa, fn = funcs[idx]
            delta = a - fa
            if 0 < delta <= 0x2000:
                return f"{fn}+0x{delta:X}"
    for a in cands:
        for lo, hi, rname in sym_tbl["redlines"]:
            if lo <= a < hi:
                return rname
    return ""


def _format_dump_diff(d0: bytes, d1: bytes) -> str:
    if not d0 or len(d0) != len(d1):
        return ""
    diffs: list[str] = []
    for i, (a, b) in enumerate(zip(d0, d1)):
        if a != b:
            xr = a ^ b
            bits = ",".join(str(bit) for bit in range(8) if xr & (1 << bit))
            diffs.append(f"+0x{i:02X}: {a:02X}->{b:02X} (xor={xr:02X} bit{bits})")
    if not diffs:
        return "  diff: (identical)"
    return "  diff: " + ", ".join(diffs)


def _format_trace_output(raw_text: str, sym_tbl: dict) -> str:
    out_lines: list[str] = []
    last_d0: bytes | None = None
    for line in raw_text.splitlines():
        m_main = _TRACE_MAIN_RE.match(line)
        if m_main:
            last_d0 = None
            p1, addr_s, p2, lr_s, p3 = m_main.groups()
            s_addr = _sym_for_pc(int(addr_s, 16), sym_tbl, try_callsite=False)
            s_lr = _sym_for_pc(int(lr_s, 16), sym_tbl, try_callsite=True)
            addr_disp = f"{addr_s}[{s_addr}]" if s_addr else addr_s
            lr_disp = f"{lr_s}[{s_lr}]" if s_lr else lr_s
            out_lines.append(f"{p1}{addr_disp}{p2}{lr_disp}{p3}")
            continue

        m_bt = _TRACE_BT_RE.match(line)
        if m_bt:
            prefix, chain = m_bt.groups()
            items: list[str] = []
            for tok in chain.split(" -> "):
                tok = tok.strip()
                if tok.startswith("0x") and len(tok) == 10:
                    try:
                        sym = _sym_for_pc(int(tok, 16), sym_tbl, try_callsite=True)
                    except ValueError:
                        sym = ""
                    items.append(f"{tok}({sym})" if sym else tok)
                else:
                    items.append(tok)
            out_lines.append(prefix + " -> ".join(items))
            continue

        m_dump = _TRACE_DUMP_RE.match(line)
        if m_dump:
            slot, hex_s = m_dump.groups()
            out_lines.append(line)
            try:
                data = bytes(int(h, 16) for h in hex_s.split())
            except ValueError:
                data = b""
            if slot == "0":
                last_d0 = data
            elif slot == "1" and last_d0 is not None:
                diff_line = _format_dump_diff(last_d0, data)
                if diff_line:
                    out_lines.append(diff_line)
                last_d0 = None
            continue

        out_lines.append(line)
    return "\n".join(out_lines) + ("\n" if raw_text.endswith("\n") else "")


_HWWP_MAIN_RE = re.compile(r"^(#cpu\d+\s+t=\d+ms\s+hits=\d+\s+pc=)(0x[0-9A-Fa-f]{8})(\s+lr=)(0x[0-9A-Fa-f]{8})(.*)$")
_HWWP_BT_RE = re.compile(r"^(\s*bt\[\d+\]:\s*)(.+)$")


def _format_hwwp_output(raw_text: str, sym_tbl: dict) -> str:
    out_lines: list[str] = []
    for line in raw_text.splitlines():
        m_main = _HWWP_MAIN_RE.match(line)
        if m_main:
            p1, pc_s, p2, lr_s, p3 = m_main.groups()
            s_pc = _sym_for_pc(int(pc_s, 16), sym_tbl, try_callsite=False)
            s_lr = _sym_for_pc(int(lr_s, 16), sym_tbl, try_callsite=True)
            pc_disp = f"{pc_s}[{s_pc}]" if s_pc else pc_s
            lr_disp = f"{lr_s}[{s_lr}]" if s_lr else lr_s
            out_lines.append(f"{p1}{pc_disp}{p2}{lr_disp}{p3}")
            continue
        m_bt = _HWWP_BT_RE.match(line)
        if m_bt:
            prefix, rest = m_bt.groups()
            items: list[str] = []
            for tok in rest.split():
                if tok.startswith("0x") and len(tok) == 10:
                    try:
                        sym = _sym_for_pc(int(tok, 16), sym_tbl, try_callsite=True)
                    except ValueError:
                        sym = ""
                    items.append(f"{tok}({sym})" if sym else tok)
                else:
                    items.append(tok)
            out_lines.append(prefix + " ".join(items))
            continue
        out_lines.append(line)
    return "\n".join(out_lines) + ("\n" if raw_text.endswith("\n") else "")


def cmd_trace(args: argparse.Namespace) -> int:
    """Symbolicated call-stack & pointer-dump remote debugger wrapper over Wire v2.0."""
    act = args.trace_action
    if act == "add":
        parts = ["trace_add", args.addr]
        if args.mode:
            parts.append(args.mode)
        if args.bt is not None:
            parts.append(f"bt={args.bt}")
        if args.dump:
            parts.append(f"dump={args.dump}")
        rc, out, err = run_wire(args.host, args.port, args.password, " ".join(parts))
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc
    if act == "list":
        rc, out, err = run_wire(args.host, args.port, args.password, "trace_list")
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc
    if act == "del":
        rc, out, err = run_wire(args.host, args.port, args.password, f"trace_del {args.target}")
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc
    if act == "read":
        parts = ["trace_read"]
        if args.count is not None:
            parts.append(str(args.count))
        if args.clear:
            parts.append("--clear")
        rc, out, err = run_wire(args.host, args.port, args.password, " ".join(parts))
        if err:
            sys.stderr.buffer.write(err)
        if out:
            text = out.decode("utf-8", errors="replace")
            if not args.raw:
                text = _format_trace_output(text, _load_symbol_table())
            sys.stdout.write(text)
        return rc
    if act == "watch":
        sym_tbl = _load_symbol_table()
        t_end = (time.monotonic() + args.duration) if args.duration > 0 else 0.0
        with S5WireClient(args.host, args.port, args.password, timeout=30.0) as cli:
            cli.auth()
            print(f"[trace watch] connected to {args.host}:{args.port} (interval={args.interval}s)", flush=True)
            try:
                while True:
                    rc, out, err = cli.exec_cmd("trace_read --clear")
                    if err:
                        sys.stderr.buffer.write(err)
                        sys.stderr.flush()
                    if rc == 0 and out:
                        text = out.decode("utf-8", errors="replace")
                        stripped = text.strip()
                        if stripped and stripped not in ("(no trace events captured yet)", "(trace ring unavailable)"):
                            if not args.raw:
                                text = _format_trace_output(text, sym_tbl)
                            sys.stdout.write(text)
                            sys.stdout.flush()
                    if t_end and time.monotonic() >= t_end:
                        return 0
                    time.sleep(max(0.05, args.interval))
            except KeyboardInterrupt:
                print("\n[trace watch] stopped", flush=True)
                return 0
    if act == "wp":
        parts = ["hwwp_add", args.addr, str(args.size), args.mode]
        rc, out, err = run_wire(args.host, args.port, args.password, " ".join(parts))
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc
    if act == "wp-status":
        rc, out, err = run_wire(args.host, args.port, args.password, "hwwp_status")
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc
    if act == "wp-del":
        rc, out, err = run_wire(args.host, args.port, args.password, "hwwp_del")
        if out:
            sys.stdout.buffer.write(out)
        if err:
            sys.stderr.buffer.write(err)
        return rc
    if act == "wp-read":
        parts = ["hwwp_read"]
        if args.rearm:
            parts.append("--rearm")
        elif args.clear:
            parts.append("--clear")
        rc, out, err = run_wire(args.host, args.port, args.password, " ".join(parts))
        if err:
            sys.stderr.buffer.write(err)
        if out:
            text = out.decode("utf-8", errors="replace")
            if not args.no_sym:
                text = _format_hwwp_output(text, _load_symbol_table())
            sys.stdout.write(text)
        return rc
    if act == "wp-watch":
        sym_tbl = _load_symbol_table()
        t_end = (time.monotonic() + args.duration) if args.duration > 0 else 0.0
        cmd = "hwwp_read --rearm" if args.rearm else "hwwp_read --clear"
        with S5WireClient(args.host, args.port, args.password, timeout=30.0) as cli:
            cli.auth()
            print(f"[trace wp-watch] connected to {args.host}:{args.port} (interval={args.interval}s, rearm={args.rearm})", flush=True)
            try:
                while True:
                    rc, out, err = cli.exec_cmd(cmd)
                    if err:
                        sys.stderr.buffer.write(err)
                        sys.stderr.flush()
                    if rc == 0 and out:
                        text = out.decode("utf-8", errors="replace")
                        if text.strip() and text.strip() != "(no hwwp hits captured yet)":
                            if not args.no_sym:
                                text = _format_hwwp_output(text, sym_tbl)
                            sys.stdout.write(text)
                            sys.stdout.flush()
                    if t_end and time.monotonic() >= t_end:
                        return 0
                    time.sleep(max(0.05, args.interval))
            except KeyboardInterrupt:
                print("\n[trace wp-watch] stopped", flush=True)
                return 0
    return 1


def main() -> int:
    ap = argparse.ArgumentParser(description="LumiMod DC-S5 Direct Wire v2.0 Rapid Remote Debug CLI")
    ap.add_argument("--host", default=os.environ.get("S5_SSH_HOST", ""), help="Camera Wi-Fi IP (e.g. 192.168.54.1, or env S5_SSH_HOST)")
    ap.add_argument("--port", type=int, default=2222, help="Direct wire port (default: 2222)")
    ap.add_argument("--password", default=os.environ.get("S5_SSH_PASS", ""), help="6-char Hardware Pairing Key (Network -> Security) or A:\\SSH.CFG pass (or env S5_SSH_PASS)")

    sub = ap.add_subparsers(dest="sub", required=True)

    p_ex = sub.add_parser("exec", help="Execute any remote command (1-RTT pipelined)")
    p_ex.add_argument("command")
    p_ex.set_defaults(fn=cmd_exec)

    p_sh = sub.add_parser("shell", help="Persistent interactive debug shell over 1 TCP connection")
    p_sh.set_defaults(fn=cmd_shell)

    p_lg = sub.add_parser("logs", help="Dump persistent ring log or unified S5_DK.LOG (requires Global Debug Log ON)")
    p_lg.add_argument("--file", choices=["dk"], help="Read unified A:\\/B:\\ S5_DK.LOG instead of ring log")
    p_lg.add_argument("--tail", type=int, help="Last N bytes of ring log")
    p_lg.set_defaults(fn=cmd_logs)

    p_ps = sub.add_parser("push", help="Upload local file to SD (8.3) + on-camera CRC32 verify")
    p_ps.add_argument("local")
    p_ps.add_argument("remote", help="Strict 8.3 path (e.g. A:\\MODS\\lut17.s5p)")
    p_ps.add_argument("--no-verify", action="store_true")
    p_ps.set_defaults(fn=cmd_push)

    p_pl = sub.add_parser("pull", help="Download SD file (8.3) to local path")
    p_pl.add_argument("remote")
    p_pl.add_argument("local")
    p_pl.set_defaults(fn=cmd_pull)

    p_dp = sub.add_parser("dump", help="Stream raw camera memory (up to 1 MiB) to local binary file")
    p_dp.add_argument("addr")
    p_dp.add_argument("length")
    p_dp.add_argument("output")
    p_dp.set_defaults(fn=cmd_dump)

    p_de = sub.add_parser("deploy", help="One-command build -> push -> CRC32 verify -> toast -> optional reboot")
    p_de.add_argument("target", help="Plugin name (e.g. lut17.s5p, v_patch, cinhud.s5p) or S5_DK.BIN")
    p_de.add_argument("--drive", default="A", choices=["A", "B"])
    p_de.add_argument("--build", action="store_true", help="Run build_devkit.py --mod-only before uploading")
    p_de.add_argument("--reboot", action="store_true", help="Trigger safe cold reboot after CRC32 verification")
    p_de.add_argument("--beep", action="store_true", help="Beep camera after upload")
    p_de.set_defaults(fn=cmd_deploy)

    p_df = sub.add_parser("diff", help="Interactive Cheat-Engine RAM snapshot/diff loop (1 persistent socket)")
    p_df.add_argument("addr", help="Base hex address (e.g. 0x08CC0000)")
    p_df.add_argument("length", help="Length in bytes (1..16384, e.g. 0x4000)")
    p_df.set_defaults(fn=cmd_diff)

    p_c3 = sub.add_parser("c3", help="Run /bin/bash -c on CPU3 Linux over authenticated Wire v2.0 (0 reboot)")
    p_c3.add_argument("command", nargs="+", help="CPU3 Linux shell command (e.g. 'cat /proc/version; cat /proc/uptime')")
    p_c3.add_argument("--timeout", type=float, default=30.0)
    p_c3.set_defaults(fn=cmd_c3)

    p_md = sub.add_parser("mod", help="Zero-reboot RTOS plugin hot-reload / hot-push / unload / list")
    p_md.add_argument("action", choices=["list", "unload", "reload", "push"])
    p_md.add_argument("target", nargs="?", help="Plugin name/stem/path (for unload/reload/push)")
    p_md.add_argument("--build", action="store_true", help="Compile target plugin .s5p before mod push")
    p_md.add_argument("--arm-bin", type=Path, default=None, help="Optional arm-none-eabi bin directory")
    p_md.set_defaults(fn=cmd_mod)

    p_hr = sub.add_parser("hotrun", help="Compile & run one-shot C snippet in RTOS RWX RAM (0 SD writes, 0 reboot)")
    p_hr.add_argument("file", nargs="?", help="Standalone C file exporting s5_hotrun_main(S5HotRunCtx *ctx)")
    p_hr.add_argument("-c", "--code", default=None, help="Inline C body (has ctx, api, hr_str/hr_u32/hr_hex)")
    p_hr.add_argument("--arg", default="", help="Optional ASCII argument passed as ctx->arg")
    p_hr.add_argument("--arm-bin", type=Path, default=None, help="Optional arm-none-eabi bin directory")
    p_hr.add_argument("--save", default=None, help="Optional path to save compiled FLAG_HOTRUN S5P3 binary")
    p_hr.add_argument("--compile-only", action="store_true", help="Only compile & audit locally (do not connect)")
    p_hr.add_argument("-q", "--quiet", action="store_true", help="Suppress stderr timing summary")
    p_hr.add_argument("--timeout", type=float, default=30.0)
    p_hr.set_defaults(fn=cmd_hotrun)

    p_tr = sub.add_parser("trace", help="Symbolicated call-stack & pointer-dump remote debugger")
    tr_sub = p_tr.add_subparsers(dest="trace_action", required=True)
    p_tra = tr_sub.add_parser("add", help="Arm trace hook with Thumb-2 backtrace & optional memory dumps")
    p_tra.add_argument("addr", help="Hook address (e.g. 0x06640468)")
    p_tra.add_argument("mode", nargs="?", choices=["bl", "inline"], default=None)
    p_tra.add_argument("--bt", type=int, default=None, help="Max backtrace frames (0..8)")
    p_tra.add_argument("--dump", default=None, help="Memory dump spec (e.g. r0:24,r1:24)")
    p_tr.set_defaults(fn=cmd_trace)

    tr_sub.add_parser("list", help="List active trace hooks")

    p_trr = tr_sub.add_parser("read", help="Read & symbolicate captured trace events")
    p_trr.add_argument("count", nargs="?", type=int, default=None)
    p_trr.add_argument("--clear", action="store_true")
    p_trr.add_argument("--raw", action="store_true", help="Disable symbolication & dump diff")

    p_trd = tr_sub.add_parser("del", help="Remove trace hook by id or 'all'")
    p_trd.add_argument("target")

    p_trw = tr_sub.add_parser("watch", help="Live-stream captured trace events over 1 persistent connection")
    p_trw.add_argument("--interval", type=float, default=0.25)
    p_trw.add_argument("--duration", type=float, default=0.0, help="Stop after N seconds (0 = forever)")
    p_trw.add_argument("--raw", action="store_true", help="Disable symbolication & dump diff")

    p_wpa = tr_sub.add_parser("wp", help="Arm 3-core SMP CP14 hardware data watchpoint")
    p_wpa.add_argument("addr", help="Target DRAM address (e.g. 0x08D10300)")
    p_wpa.add_argument("--size", type=int, choices=[1, 2, 4], default=4)
    p_wpa.add_argument("--mode", choices=["w", "r", "rw"], default="w")

    tr_sub.add_parser("wp-status", help="Show CP14 hardware watchpoint status across CPU0..2")

    p_wpr = tr_sub.add_parser("wp-read", help="Read & symbolicate captured hardware watchpoint hits")
    p_wpr.add_argument("--clear", action="store_true")
    p_wpr.add_argument("--rearm", action="store_true", help="Clear and re-arm watchpoint after hit")
    p_wpr.add_argument("--no-sym", action="store_true", help="Disable symbolication")

    p_wpw = tr_sub.add_parser("wp-watch", help="Poll hardware watchpoint hits over 1 persistent connection")
    p_wpw.add_argument("--interval", type=float, default=0.25)
    p_wpw.add_argument("--duration", type=float, default=0.0, help="Stop after N seconds (0 = forever)")
    p_wpw.add_argument("--rearm", action="store_true", help="Re-arm after each hit")
    p_wpw.add_argument("--no-sym", action="store_true", help="Disable symbolication")

    tr_sub.add_parser("wp-del", help="Disarm hardware watchpoint & restore VBAR on all cores")

    args = ap.parse_args()
    if not args.host and not getattr(args, "compile_only", False):
        ap.error("the following arguments are required: --host (or set S5_SSH_HOST)")
    return args.fn(args)


if __name__ == "__main__":
    raise SystemExit(main())
