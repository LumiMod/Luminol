#!/usr/bin/env python3
r"""LumiMod DC-S5 Direct Wire v2.0 Rapid Remote Debug CLI (Zero-Crypto, Millisecond RTT!).

Talks directly to `netssh.s5p` over raw TCP using the ultra-lean 8-byte binary frame protocol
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
"""

from __future__ import annotations

import argparse
import os
import socket
import struct
import subprocess
import sys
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


def pack_frame(ftype: int, payload: bytes = b"") -> bytes:
    return struct.pack("<HBBI", S5_WIRE_MAGIC, ftype, 0, len(payload)) + payload


class S5WireClient:
    """Zero-dependency direct TCP client for LumiMod DC-S5 Wire v2.0."""

    def __init__(self, host: str, port: int = 2222, password: str = "lumixs5", timeout: float = 30.0) -> None:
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

        try:
            self.sock.sendall(out_pkt)
        except (BrokenPipeError, ConnectionResetError):
            pass

        if need_auth_reply:
            ftype, pay = self.recv_frame()
            if ftype != S5_FRM_AUTH:
                self.close()
                raise PermissionError(pay.decode("utf-8", errors="replace").strip() or "auth failed")
            self._authed = True

        stdout = bytearray()
        stderr = bytearray()
        while True:
            ftype, pay = self.recv_frame()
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


def main() -> int:
    ap = argparse.ArgumentParser(description="LumiMod DC-S5 Direct Wire v2.0 Rapid Remote Debug CLI")
    ap.add_argument("--host", required=True, help="Camera Wi-Fi IP (e.g. 192.168.54.1)")
    ap.add_argument("--port", type=int, default=2222, help="Direct wire port (default: 2222)")
    ap.add_argument("--password", default=os.environ.get("S5_SSH_PASS", "lumixs5"), help="Auth token (default: lumixs5 or env S5_SSH_PASS)")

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
    p_de.add_argument("target", help="Plugin name (e.g. lut17.s5p, v_patch, netssh.s5p) or S5_DK.BIN")
    p_de.add_argument("--drive", default="A", choices=["A", "B"])
    p_de.add_argument("--build", action="store_true", help="Run build_devkit.py --mod-only before uploading")
    p_de.add_argument("--reboot", action="store_true", help="Trigger safe cold reboot after CRC32 verification")
    p_de.add_argument("--beep", action="store_true", help="Beep camera after upload")
    p_de.set_defaults(fn=cmd_deploy)

    p_df = sub.add_parser("diff", help="Interactive Cheat-Engine RAM snapshot/diff loop (1 persistent socket)")
    p_df.add_argument("addr", help="Base hex address (e.g. 0x08CC0000)")
    p_df.add_argument("length", help="Length in bytes (1..16384, e.g. 0x4000)")
    p_df.set_defaults(fn=cmd_diff)

    args = ap.parse_args()
    return args.fn(args)


if __name__ == "__main__":
    raise SystemExit(main())
