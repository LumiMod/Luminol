#!/usr/bin/env python3
"""Gate 5: Real QEMU 11.1.0 Cortex-A7 14-Scenario Verification Suite (Production Plugins Only).

Decrypts 03_program.bin, 05_postboot1.bin, 07_postboot3.bin, and 20_osdover.bin STRAIGHT BACK OUT of
out/S5___V29_DEVKIT_BASE.bin and verifies every invariant on real Cortex-A7 execution using ONLY
the 3 production plugins (lut17.s5p, v_patch.s5p, neontst.s5p):

  Test 1 : No SD Card -> 100% stock passthrough (0 hooks installed)
  Test 2 : Corrupt A:\\S5_DK.BIN -> CRC32 reject (err=3) + Dual-slot B:\\ fallback
  Test 3 : SD Hot-Insert Recovery -> empty boot -> insert SD -> physical button loads cleanly
  Test 4 : Boot-Loop Breaker (0x07202000, safely outside 20_osdover @ 0x0F000000!) -> auto safe_mode=1
  Test 5 : Strict Explicit-Only LIST.TXT Policy (5A no LIST.TXT -> 0 plugins; 5B unlisted neontst NEVER loads)
  Test 6 : Forward Production Load ([lut17, v_patch]) + All 10 Plugin Hooks Live + Atomic core_shutdown() restore
  Test 7 : Reversed Order Proof (LIST.TXT = [v_patch, lut17]) -> exact reversed ledger order
  Test 8 : Fault Isolation inside LIST.TXT (corrupt lut17 skipped with CRC err=3, v_patch loads cleanly)
  Test 9 : LIVE In-Camera Safe-To-Flash Gate v2 (0x068C7274 -> 0x070F8000): Valid PASS / 1-bit Ch4 ABORT
  Test 10: Default Shipped LIST.TXT (lut17 + v_patch) + 05_postboot1 Dynamic Rename ("Luminol") + Self-Heal
           + Real 1024x768 EGL Surface / 960x640 LCD Scanout + OpenVG Context Invariance + Modal Dialog + S5_UI.LOG
  Test 11: Unified A/B KV User Data Service (lut17 + v_patch) + Power-Loss Fallback + Strategy A Prune + Corrupt Retention
  Test 12: Sleep/Wake EGL Context Teardown + Same-Addr Ctx Reuse + Wrong-API Skip + Strict Handle Safety
  Test 13: Real DC-S5 V2.9 Hardware Fidelity (MMU Alias + 1024x768 Panasonic mat_p + neontst 15/15 NEON + lv_lut_apply)
  Test 14: Warm-Reboot (dram_sleep Self-Refresh, Battery Inserted) Automatic Core & Plugin Reload
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

TOOLS_DIR = Path(__file__).resolve().parent
DEVKIT_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from qemu_common import (  # noqa: E402, F401
    add_common_qemu_args,
    find_default_qemu,
    pick_port,
    pick_port_pair,
    resolve_qemu_bin,
)

DEFAULT_QEMU = find_default_qemu()
IDENTITY = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]


def connect_tcp(port: int, proc: subprocess.Popen, timeout: float = 15.0) -> socket.socket:
    dl = time.monotonic() + timeout
    while True:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(max(0.05, dl - time.monotonic()))
        try:
            s.connect(("127.0.0.1", port))
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            return s
        except OSError:
            s.close()
            if proc.poll() is not None:
                raise RuntimeError(f"QEMU exited early (rc={proc.returncode})")
            if time.monotonic() >= dl:
                raise TimeoutError(f"Timeout connecting 127.0.0.1:{port}")
            time.sleep(0.03)


class QMP:
    def __init__(self, sock: socket.socket):
        self.sock, self.buf, self.seq = sock, bytearray(), 0
        assert "QMP" in self._msg(time.monotonic() + 15.0)
        self.cmd("qmp_capabilities")

    def _msg(self, dl: float) -> dict:
        while b"\n" not in self.buf:
            self.sock.settimeout(max(0.05, dl - time.monotonic()))
            c = self.sock.recv(65536)
            if not c:
                raise RuntimeError("QEMU closed QMP")
            self.buf.extend(c)
        line, _, rem = self.buf.partition(b"\n")
        self.buf = bytearray(rem)
        return json.loads(line)

    def cmd(self, name: str, args: dict | None = None, timeout: float = 15.0):
        self.seq += 1
        req = {"execute": name, "id": self.seq}
        if args is not None:
            req["arguments"] = args
        dl = time.monotonic() + timeout
        self.sock.settimeout(max(0.05, dl - time.monotonic()))
        self.sock.sendall(json.dumps(req).encode() + b"\n")
        while True:
            m = self._msg(dl)
            if m.get("id") != self.seq:
                continue
            if "error" in m:
                raise RuntimeError(f"QMP error: {m['error']}")
            return m.get("return")

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class GDB:
    def __init__(self, sock: socket.socket):
        self.sock, self.buf = sock, bytearray()
        self.req("qSupported:xmlRegisters=arm")
        self.req("Hg0")
        self.req("Hc0")
        self.req("?")

    def _byte(self, dl: float) -> int:
        if not self.buf:
            self.sock.settimeout(max(0.05, dl - time.monotonic()))
            c = self.sock.recv(65536)
            if not c:
                raise RuntimeError("QEMU closed GDB")
            self.buf.extend(c)
        v = self.buf[0]
        del self.buf[0]
        return v

    def _pkt(self, dl: float) -> bytes:
        while True:
            b = self._byte(dl)
            if b == ord("-"):
                raise RuntimeError("RSP NACK")
            if b == ord("$"):
                break
        w = bytearray()
        while True:
            b = self._byte(dl)
            if b == ord("#"):
                break
            w.append(b)
        cs = bytes((self._byte(dl), self._byte(dl)))
        if sum(w) % 256 != int(cs, 16):
            self.sock.sendall(b"-")
            raise RuntimeError("RSP bad checksum")
        self.sock.sendall(b"+")
        out, i = bytearray(), 0
        while i < len(w):
            c = w[i]
            if c == ord("}"):
                i += 1
                out.append(w[i] ^ 0x20)
            elif c == ord("*"):
                i += 1
                out.extend(bytes((out[-1],)) * (w[i] - 29))
            else:
                out.append(c)
            i += 1
        return bytes(out)

    def req(self, cmd: str, timeout: float = 20.0) -> str:
        p = cmd.encode("ascii")
        dl = time.monotonic() + timeout
        self.sock.settimeout(max(0.05, dl - time.monotonic()))
        self.sock.sendall(b"$" + p + b"#" + f"{sum(p) % 256:02x}".encode())
        while True:
            pkt = self._pkt(dl)
            if pkt.startswith(b"O") and pkt != b"OK":
                continue
            if re.fullmatch(rb"E[0-9a-fA-F]{2}.*", pkt):
                raise RuntimeError(f"GDB error '{cmd}': {pkt.decode()}")
            return pkt.decode("ascii")

    def rreg(self, n: int) -> int:
        return int.from_bytes(bytes.fromhex(self.req(f"p{n:x}")), "little")

    def wreg(self, n: int, v: int) -> None:
        assert self.req(f"P{n:x}={(v & 0xFFFFFFFF).to_bytes(4, 'little').hex()}") == "OK"

    def rmem(self, addr: int, size: int) -> bytes:
        out, off = bytearray(), 0
        while off < size:
            n = min(size - off, 1024)
            out.extend(bytes.fromhex(self.req(f"m{addr + off:x},{n:x}")))
            off += n
        return bytes(out)

    def wmem(self, addr: int, data: bytes) -> None:
        off = 0
        while off < len(data):
            ch = data[off:off + 512]
            assert self.req(f"M{addr + off:x},{len(ch):x}:{ch.hex()}") == "OK"
            off += len(ch)

    def bp(self, addr: int) -> None:
        assert self.req(f"Z0,{addr & ~1:x},2") == "OK"

    def unbp(self, addr: int) -> None:
        assert self.req(f"z0,{addr & ~1:x},2") == "OK"

    def cont(self, timeout: float = 20.0) -> str:
        try:
            return self.req("c", timeout=timeout)
        except TimeoutError:
            self.sock.settimeout(3.0)
            self.sock.sendall(b"\x03")
            st = self._pkt(time.monotonic() + 3.0).decode("ascii", errors="replace")
            raise RuntimeError(
                f"QEMU timeout ({st}) PC=0x{self.rreg(15):08X} LR=0x{self.rreg(14):08X} SP=0x{self.rreg(13):08X} CPSR=0x{self.rreg(25):08X}"
            )

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class QemuBox:
    def __init__(self, qemu_bin: Path, ram: str, loads: list[tuple[Path, int]], log_dir: Path):
        self.qemu_bin, self.ram, self.loads, self.log_dir = qemu_bin, ram, loads, log_dir
        self.proc = self.qmp = self.gdb = self.errf = None
        self.stderr_path = self.log_dir / "qemu-stderr.log"

    def _stderr_tail(self, max_lines: int = 20) -> str:
        try:
            if self.errf and not self.errf.closed:
                self.errf.flush()
            if self.stderr_path.is_file():
                lines = self.stderr_path.read_text(encoding="utf-8", errors="replace").splitlines()
                tail = [ln for ln in lines[-max_lines:] if ln.strip()]
                if tail:
                    return "\n".join(tail)
        except OSError:
            pass
        return ""

    def __enter__(self):
        self.log_dir.mkdir(parents=True, exist_ok=True)
        qp, gp = pick_port_pair()
        cmd = [
            str(self.qemu_bin), "-M", "none", "-cpu", "cortex-a7", "-m", self.ram,
            "-S", "-accel", "tcg,thread=single", "-display", "none", "-monitor", "none",
            "-serial", "none", "-no-user-config", "-nodefaults",
            "-qmp", f"tcp:127.0.0.1:{qp},server=on,wait=off",
            "-gdb", f"tcp:127.0.0.1:{gp}",
        ]
        for p, a in self.loads:
            cmd += ["-device", f"loader,file={p},addr=0x{a:x},force-raw=on"]
        self.errf = self.stderr_path.open("wb")
        try:
            self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=self.errf)
            self.qmp = QMP(connect_tcp(qp, self.proc))
            self.gdb = GDB(connect_tcp(gp, self.proc))
            return self
        except Exception as exc:
            tail = self._stderr_tail()
            self.__exit__(None, None, None)
            if tail:
                raise type(exc)(f"{exc}\n--- qemu-stderr.log (tail) ---\n{tail}") from exc
            raise

    def __exit__(self, *_):
        if self.qmp:
            try:
                self.qmp.cmd("quit", timeout=2.0)
            except Exception:
                pass
            self.qmp.close()
            self.qmp = None
        if self.gdb:
            self.gdb.close()
            self.gdb = None
        if self.proc:
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                try:
                    self.proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    pass
            self.proc = None
        if self.errf:
            try:
                self.errf.close()
            except OSError:
                pass
            self.errf = None


def u32_to_f32(u: int) -> float:
    return struct.unpack("<f", struct.pack("<I", u & 0xFFFFFFFF))[0]


def f32_to_u32(f: float) -> int:
    return struct.unpack("<I", struct.pack("<f", float(f)))[0]


def tessellate_path(segs: list[int], coords: list[float], scale: float, bias: float, surf_h: int):
    contours: list[tuple[list[tuple[float, float]], bool]] = []
    pts: list[tuple[float, float]] = []
    ci = 0
    cx, cy = 0.0, 0.0
    for s in segs:
        cmd = s & 0x1E
        if cmd == 0x00:
            if pts:
                contours.append((pts, True))
                cx, cy = pts[0]
                pts = []
        elif cmd == 0x02:  # MOVE_TO
            if pts:
                contours.append((pts, False))
            cx = coords[ci] * scale + bias
            cy = surf_h - (coords[ci + 1] * scale + bias)
            ci += 2
            pts = [(cx, cy)]
        elif cmd == 0x04:  # LINE_TO
            cx = coords[ci] * scale + bias
            cy = surf_h - (coords[ci + 1] * scale + bias)
            ci += 2
            pts.append((cx, cy))
        elif cmd == 0x0A:  # QUAD_TO
            qx = coords[ci] * scale + bias
            qy = surf_h - (coords[ci + 1] * scale + bias)
            ex = coords[ci + 2] * scale + bias
            ey = surf_h - (coords[ci + 3] * scale + bias)
            ci += 4
            sx, sy = cx, cy
            for step in range(1, 7):
                t = step / 6.0
                it = 1.0 - t
                px = it * it * sx + 2.0 * it * t * qx + t * t * ex
                py = it * it * sy + 2.0 * it * t * qy + t * t * ey
                pts.append((px, py))
            cx, cy = ex, ey
    if pts:
        contours.append((pts, False))
    return contours


class OpenVGCanvas:
    """Accurate Khronos OpenVG 1.0.1 / DMP software rasterizer + 12-state context checker."""

    def __init__(self, w: int = 960, h: int = 640):
        self.w, self.h = w, h
        self.fb = np.zeros((h, w, 4), dtype=np.float32)
        self.fb[:, :, 3] = 1.0
        self.state: dict[int, int | float] = {
            0x1100: 0x1400,  # VG_MATRIX_MODE
            0x1101: 0x1900,  # VG_FILL_RULE (EVEN_ODD initially)
            0x1102: 0x0002,  # VG_IMAGE_QUALITY
            0x1103: 0x1201,  # VG_RENDERING_QUALITY
            0x1104: 0x2000,  # VG_BLEND_MODE
            0x1105: 0x1F01,  # VG_IMAGE_MODE
            0x1110: 3.5,     # VG_STROKE_LINE_WIDTH (non-default sentinel!)
            0x1112: 0x1800,  # VG_STROKE_JOIN_STYLE (non-default sentinel!)
            0x1130: 1,       # VG_MASKING (enabled sentinel!)
            0x1131: 1,       # VG_SCISSORING (enabled sentinel!)
            0x1170: 1,       # VG_COLOR_TRANSFORM (OpenVG 1.1 enabled sentinel!)
        }
        self.clear_color: list[float] = [0.25, 0.5, 0.75, 1.0]  # non-default sentinel!
        self.matrices: dict[int, list[float]] = {
            0x1400: [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 17.0, 23.0, 1.0],
            0x1401: [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 31.0, 41.0, 1.0],
            0x1402: [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 5.0,  7.0,  1.0],
            0x1403: [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 9.0,  11.0, 1.0],
        }
        self.bound_paints: dict[int, int] = {1: 0x77770001, 2: 0x77770002}
        self.paints: dict[int, dict] = {}
        self.images: dict[int, tuple[int, int, int]] = {}  # handle -> (dram_ptr, w, h) ZERO-COPY!
        self.fdl_paths: dict[int, tuple[int, str]] = {}    # handle -> (size_px, utf8) official FDL vector paths
        self.next_paint = 0x100
        self.next_img = 0x200
        self.next_fdl_path = 0x300
        self.path_draws = 0
        self.subimg_draws = 0
        self.fdl_draws = 0
        self._pil_fonts: dict[int, ImageFont.ImageFont] = {}
        self.egl_api = 0x30A1        # EGL_OPENVG_API
        self.egl_ctx = 0xCAFE0001    # Active EGLContext handle
        self.egl_draw_surf = 2       # Active EGL draw surface
        self.vg_err = 0              # Pending VG_NO_ERROR (0)
        self.egl_err = 0x3000        # EGL_SUCCESS
        self.vg_finishes = 0
        self.vg_flushes = 0
        self.strict_handles = False  # When True, reject any paint/image handle not in live dicts!

    def simulate_context_wipe(self, new_ctx: int | None = None):
        """Simulate camera sleep / eglTerminate wiping ALL OpenVG objects and resetting handle tables."""
        self.paints.clear()
        self.images.clear()
        self.fdl_paths.clear()
        self.bound_paints = {1: 0x77770001, 2: 0x77770002}
        self.next_paint = 0x100
        self.next_img = 0x200
        self.next_fdl_path = 0x300
        self.fb[:, :, :] = (0.0, 0.0, 0.0, 1.0)
        if new_ctx is not None:
            self.egl_ctx = new_ctx

    def reset_bg_fusion_mock(self):
        """Draw a simulated native Lumix left sidebar so Fusion mode renders over authentic backdrop."""
        self.fb[:, :, :] = (0.05, 0.05, 0.06, 1.0)
        self.fb[:, 0:148, :3] = (0.14, 0.15, 0.17)
        self.fb[340:432, 0:76, :3] = (0.85, 0.52, 0.08)

    def snapshot_vg_state(self) -> tuple:
        return (
            dict(self.state),
            list(self.clear_color),
            {k: list(v) for k, v in self.matrices.items()},
            dict(self.bound_paints),
        )

    def clear_rect(self, x: int, y_vg: int, w: int, h: int):
        assert self.state[0x1131] == 0, "VG_SCISSORING (0x1131) was NOT disabled before vgClear!"
        y_top = self.h - y_vg - h
        x0, y0 = max(0, x), max(0, y_top)
        x1, y1 = min(self.w, x + w), min(self.h, y_top + h)
        if x0 < x1 and y0 < y1:
            self.fb[y0:y1, x0:x1, :] = self.clear_color

    def _composite_straight(self, mask: np.ndarray, rgba: np.ndarray, x0: int, y0: int, x1: int, y1: int):
        sa = np.clip(mask * rgba[3], 0.0, 1.0)[:, :, None]
        dst = self.fb[y0:y1, x0:x1]
        dst[..., :3] = np.clip(rgba[:3][None, None, :] * sa + dst[..., :3] * (1.0 - sa), 0.0, 1.0)
        dst[..., 3:4] = np.clip(sa + dst[..., 3:4] * (1.0 - sa), 0.0, 1.0)

    def draw_path(self, segs: list[int], coords: list[float], scale: float, bias: float, modes: int):
        assert self.state[0x1130] == 0, "VG_MASKING (0x1130) was NOT disabled before drawing!"
        assert self.state[0x1131] == 0, "VG_SCISSORING (0x1131) was NOT disabled before drawing!"
        assert self.state[0x1170] == 0, "VG_COLOR_TRANSFORM (0x1170) was NOT disabled before drawing!"
        contours = tessellate_path(segs, coords, scale, bias, self.h)
        if not contours:
            return
        # Apply real OpenVG VG_MATRIX_PATH_USER_TO_SURFACE (0x1400) affine transform!
        # Catches missing vgLoadIdentity() when native Panasonic mat_p is non-identity (e.g. 2.67x/-2.67x)!
        m = self.matrices[0x1400]
        def transform(px: float, py_top: float) -> tuple[float, float]:
            py_vg = self.h - py_top
            tx = m[0] * px + m[3] * py_vg + m[6]
            ty_vg = m[1] * px + m[4] * py_vg + m[7]
            return tx, self.h - ty_vg

        paths = [([transform(*p) for p in points], closed) for points, closed in contours]
        xs = [p[0] for points, _ in paths for p in points]
        ys = [p[1] for points, _ in paths for p in points]
        lw = float(self.state[0x1110])
        pad = int(math.ceil(lw)) + 2
        x0 = max(0, int(math.floor(min(xs))) - pad)
        y0 = max(0, int(math.floor(min(ys))) - pad)
        x1 = min(self.w, int(math.ceil(max(xs))) + pad)
        y1 = min(self.h, int(math.ceil(max(ys))) + pad)
        if x0 >= x1 or y0 >= y1:
            return
        bw, bh = x1 - x0, y1 - y0
        ss = 2
        local_paths = [([((x - x0) * ss, (y - y0) * ss) for x, y in points], closed)
                       for points, closed in paths]
        if modes & 2:
            m_img = Image.new("L", (bw * ss, bh * ss), 0)
            if len(local_paths) == 1:
                ImageDraw.Draw(m_img).polygon(local_paths[0][0], fill=255)
            else:
                even_odd = self.state[0x1101] == 0x1900
                winding = np.zeros((bh * ss, bw * ss), dtype=np.int16)
                for points, _ in local_paths:
                    if len(points) < 3:
                        continue
                    area = sum(x1 * y2 - x2 * y1 for (x1, y1), (x2, y2) in
                               zip(points, points[1:] + points[:1]))
                    if area == 0:
                        continue
                    layer = Image.new("L", m_img.size)
                    ImageDraw.Draw(layer).polygon(points, fill=1)
                    winding += np.asarray(layer, dtype=np.int16) * (1 if even_odd or area > 0 else -1)
                covered = (winding & 1) != 0 if even_odd else winding != 0
                m_img = Image.fromarray(covered.astype(np.uint8) * 255)
            mask = np.asarray(m_img.resize((bw, bh), Image.Resampling.BOX), dtype=np.float32) / 255.0
            rgba = np.array(self.paints[self.bound_paints[2]][0x1A01], dtype=np.float32)
            self._composite_straight(mask, rgba, x0, y0, x1, y1)
        if modes & 1:
            m_img = Image.new("L", (bw * ss, bh * ss), 0)
            stroke = ImageDraw.Draw(m_img)
            for points, closed in local_paths:
                stroke.line(points + (points[:1] if closed else []), fill=255,
                            width=max(1, int(round(lw * ss))), joint="curve")
            mask = np.asarray(m_img.resize((bw, bh), Image.Resampling.BOX), dtype=np.float32) / 255.0
            rgba = np.array(self.paints[self.bound_paints[1]][0x1A01], dtype=np.float32)
            self._composite_straight(mask, rgba, x0, y0, x1, y1)
        self.path_draws += 1

    def draw_subimage(self, g: GDB, handle: int, sx: int, sy: int, sw: int, sh: int):
        assert self.state[0x1105] == 0x1F00, "Expected VG_DRAW_IMAGE_NORMAL (0x1F00)!"
        assert self.state[0x1130] == 0, "VG_MASKING (0x1130) was NOT disabled before drawing!"
        assert self.state[0x1131] == 0, "VG_SCISSORING (0x1131) was NOT disabled before drawing!"
        assert self.state[0x1170] == 0, "VG_COLOR_TRANSFORM (0x1170) was NOT disabled before drawing!"
        assert handle in self.images, f"STALE/DESTROYED VGImage handle 0x{handle:X} passed to vgDrawSubImageDMP!"
        data_ptr, img_w, img_h = self.images[handle]
        assert 0 <= sx and 0 <= sy and sx + sw <= img_w and sy + sh <= img_h
        # Zero-copy live DRAM read matching DMP hardware (bottom-up rows sy..sy+sh-1)
        rows = []
        for ry in range(sy, sy + sh):
            row_bytes = g.rmem(data_ptr + (ry * img_w + sx) * 4, sw * 4)
            rows.append(np.frombuffer(row_bytes, dtype=np.uint8).reshape((1, sw, 4)))
        # Flip bottom-up rows to top-down for framebuffer compositing
        sub_full = np.concatenate(rows, axis=0)[::-1, :, :].astype(np.float32) / 255.0
        m = self.matrices[0x1401]
        sc_x, sc_y = float(m[0]), float(m[4])
        dw = max(1, int(round(sw * sc_x)))
        dh = max(1, int(round(sh * sc_y)))
        if dw != sw or dh != sh:
            ys = np.clip((np.arange(dh) * sh) // dh, 0, sh - 1)
            xs = np.clip((np.arange(dw) * sw) // dw, 0, sw - 1)
            sub_full = sub_full[ys[:, None], xs[None, :]]
        dx = int(round(m[6]))
        dy = self.h - int(round(m[7])) - dh
        cx0, cy0 = max(0, dx), max(0, dy)
        cx1, cy1 = min(self.w, dx + dw), min(self.h, dy + dh)
        if cx0 >= cx1 or cy0 >= cy1:
            return
        sub = sub_full[cy0 - dy:cy1 - dy, cx0 - dx:cx1 - dx]
        a = sub[..., 3:4]
        dst = self.fb[cy0:cy1, cx0:cx1]
        dst[..., :3] = np.clip(sub[..., :3] + dst[..., :3] * (1.0 - a), 0.0, 1.0)
        dst[..., 3:4] = np.clip(a + dst[..., 3:4] * (1.0 - a), 0.0, 1.0)
        self.subimg_draws += 1

    def _get_pil_font(self, size_px: int, ascii_only: bool = False):
        key = (size_px, ascii_only)
        if key not in self._pil_fonts:
            loaded = None
            cands = (
                ("/usr/share/fonts/opentype/ipafont-gothic/ipagp.ttf", 0),
                ("/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", 0),
                ("/usr/share/fonts/truetype/freefont/FreeSans.ttf", 0),
                ("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 0),
                ("/System/Library/Fonts/Supplemental/Arial.ttf", 0),
                ("/System/Library/Fonts/Helvetica.ttc", 0),
            ) if ascii_only else (
                ("/tmp/NotoSansSC-VF.ttf", 0),
                ("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 2),
                ("/System/Library/Fonts/PingFang.ttc", 0),
                ("/System/Library/Fonts/Supplemental/Arial Unicode.ttf", 0),
                ("/usr/share/fonts/opentype/ipafont-gothic/ipagp.ttf", 0),
                ("/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", 0),
                ("/System/Library/Fonts/Supplemental/Arial.ttf", 0),
            )
            for cand, idx in cands:
                if os.path.exists(cand):
                    try:
                        loaded = ImageFont.truetype(cand, size=max(8, size_px), index=idx)
                        if hasattr(loaded, "set_variation_by_axes"):
                            try:
                                loaded.set_variation_by_axes([450])
                            except Exception:
                                pass
                        break
                    except Exception:
                        pass
            self._pil_fonts[key] = loaded if loaded is not None else ImageFont.load_default()
        return self._pil_fonts[key]

    def draw_fdl_path(self, handle: int, rgba_u32: int):
        assert self.state[0x1130] == 0, "VG_MASKING (0x1130) was NOT disabled before FDL text draw!"
        assert self.state[0x1131] == 0, "VG_SCISSORING (0x1131) was NOT disabled before FDL text draw!"
        assert self.state[0x1170] == 0, "VG_COLOR_TRANSFORM (0x1170) was NOT disabled before FDL text draw!"
        assert handle in self.fdl_paths, f"STALE/RELEASED FDL VGPath handle 0x{handle:X}!"
        w_px, h_px, text = self.fdl_paths[handle]
        m = self.matrices[0x1400]
        # Top-left screen coords from vgTranslate(x, surf_h - y_top) + vgScale(1, -1)
        x = int(round(m[6]))
        y_top = int(round(self.h - m[7]))
        r = ((rgba_u32 >> 24) & 0xFF) / 255.0
        g = ((rgba_u32 >> 16) & 0xFF) / 255.0
        b = ((rgba_u32 >>  8) & 0xFF) / 255.0
        a = ( rgba_u32        & 0xFF) / 255.0
        # Emulate real 0x072A09F0 side-effects: mutates blend/fill/join & binds/destroys temp fill paint
        self.state[0x1104] = 0x2001
        self.state[0x1101] = 0x1901
        self.state[0x1112] = 0x1801
        self.bound_paints[2] = 0xDEAD0001  # forces caller to rebind its persistent fill paint!
        is_ascii = all(ord(ch) < 128 for ch in text)
        # Panasonic's real FDL engine (05_postboot1) yields cap_height ≈ 0.675 * desc,
        # whereas FreeType sans fonts yield cap_height ≈ 0.78..0.80 * size. Scale mock
        # FreeType pt by 0.85x so fast QEMU renders match real hardware FDL proportions 1:1.
        mock_px = max(8, int(round(h_px * 0.85)))
        font = self._get_pil_font(mock_px, is_ascii)
        if w_px != h_px and h_px > 0:
            bbox = font.getbbox(text)
            tw = max(1, int(bbox[2] - min(0, bbox[0]) + 8))
            th = max(1, int(bbox[3] + 8))
            tmp = Image.new("L", (tw, th), 0)
            ImageDraw.Draw(tmp).text((max(0, -bbox[0]), 0), text, fill=255, font=font)
            sw = max(1, int(round(tw * (w_px / float(h_px)))))
            tmp = tmp.resize((sw, th), Image.Resampling.BILINEAR)
            img_a = Image.new("L", (self.w, self.h), 0)
            img_a.paste(tmp, (x, y_top))
        else:
            img_a = Image.new("L", (self.w, self.h), 0)
            ImageDraw.Draw(img_a).text((x, y_top), text, fill=255, font=font)
        mask = np.asarray(img_a, dtype=np.float32) / 255.0
        if np.any(mask > 0.0):
            rgba = np.array([r, g, b, a], dtype=np.float32)
            self._composite_straight(mask, rgba, 0, 0, self.w, self.h)
        self.fdl_draws += 1

    def save_png(self, path: Path, crop: tuple[int, int] | None = None):
        fb = self.fb[:crop[1], :crop[0], :] if crop is not None else self.fb
        u8 = np.clip(np.round(fb * 255.0), 0, 255).astype(np.uint8)
        Image.fromarray(u8).convert("RGB").save(path)


def enable_normal_mmu(g: GDB, l1_addr: int = 0x0A004000, stub_addr: int = 0x0A003E00, trap: int = 0x0A003F00) -> None:
    """Configure authentic Panasonic DC-S5 V2.9 Cortex-A7 MMU + VFPv4-D32/NEON boot state:
    - 0x00000000..0x7FFFFFFF : 1:1 Cached Normal WB-WA (Low-VA runtime domain: 03_program, 05_postboot1, 07_postboot3)
    - 0x80000000..0x8FFFFFFF : Non-Cacheable High-VA alias -> PA 0x00000000..0x0FFFFFFF (matches real S5 bit-31 mirror!)
    - 0x90000000..0xFFFFFFFF : 1:1 Cached Normal WB-WA (high DRAM DMA buffers)
    - CPACR = 0x00F00000 (CP10/11 full access, ASEDIS=0, D32DIS=0) & FPEXC = 0x40000000 (EN=1),
      matching real DC-S5 V2.9 hardware verified via NEON.LOG!
    """
    l1 = bytearray(4096 * 4)
    for i in range(4096):
        if 0x800 <= i < 0x900:
            # High-VA Non-Cacheable alias (TEX=001, C=0, B=0, AP=011, S=1 -> 0x00011C02)
            pa = (i - 0x800) << 20
            struct.pack_into("<I", l1, i * 4, pa | 0x00011C02)
        else:
            struct.pack_into("<I", l1, i * 4, (i << 20) | 0x00011C0E)
    g.wmem(l1_addr, bytes(l1))
    # ARM32 init stub: TTBR0=r0, DACR=0xFFFFFFFF, SCTLR M=1/A=0, CPACR=0x00F00000, FPEXC=0x40000000, BX LR
    arm_stub = struct.pack(
        "<17I",
        0xEE020F10,  # mcr p15, 0, r0, c2, c0, 0   (TTBR0)
        0xE3E01000,  # mvn r1, #0
        0xEE031F10,  # mcr p15, 0, r1, c3, c0, 0   (DACR = 0xFFFFFFFF)
        0xEE111F10,  # mrc p15, 0, r1, c1, c0, 0   (SCTLR)
        0xE3C11002,  # bic r1, r1, #2              (A = 0)
        0xE3811001,  # orr r1, r1, #1              (M = 1)
        0xEE011F10,  # mcr p15, 0, r1, c1, c0, 0   (SCTLR)
        0xF57FF06F,  # isb
        0xF57FF04F,  # dsb sy
        0xEE111F50,  # mrc p15, 0, r1, c1, c0, 2   (CPACR)
        0xE381160F,  # orr r1, r1, #0x00F00000     (CP10/CP11 full access)
        0xE3C11103,  # bic r1, r1, #0xC0000000     (ASEDIS=0, D32DIS=0)
        0xEE011F50,  # mcr p15, 0, r1, c1, c0, 2   (CPACR)
        0xF57FF06F,  # isb
        0xE3A01101,  # mov r1, #0x40000000         (FPEXC.EN = 1)
        0xEEE81A10,  # vmsr fpexc, r1
        0xE12FFF1E,  # bx lr
    )
    g.wmem(stub_addr, arm_stub)
    g.wreg(25, (g.rreg(25) & ~0x3F) | 0x13)
    g.wreg(0, l1_addr)
    g.wreg(14, trap | 1)
    g.wreg(15, stub_addr)
    g.cont()
    assert (g.rreg(15) & ~1) == (trap & ~1)
    # Seed real Panasonic postboot1 global FDL font engine context pointer @ 0x0B14BF4C
    g.wmem(0x0B14BF4C, struct.pack("<I", 0x0AC0ECAC))


def run_thumb(g: GDB, pc: int, sp: int, stop_addrs: set[int], handlers: dict[int, callable],
              r0=0, r1=0, r2=0, r3=0, lr=None, max_stops: int = 12000) -> tuple[int, int]:
    g.wreg(25, (g.rreg(25) & ~0x1F) | 0x13 | 0x20)
    g.wreg(0, r0); g.wreg(1, r1); g.wreg(2, r2); g.wreg(3, r3)
    g.wreg(13, sp)
    if lr is not None:
        g.wreg(14, lr | 1)
    g.wreg(15, pc & ~1)
    for _ in range(max_stops):
        st = g.cont()
        cur = g.rreg(15) & ~1
        if cur in stop_addrs:
            return cur, g.rreg(0)
        if cur in handlers:
            handlers[cur](g)
            ret_lr = g.rreg(14)
            cpsr = g.rreg(25)
            g.wreg(25, (cpsr | 0x20) if (ret_lr & 1) else (cpsr & ~0x20))
            g.wreg(15, ret_lr & ~1)
        else:
            raise RuntimeError(f"Unexpected stop '{st}' PC=0x{cur:08X} LR=0x{g.rreg(14):08X}")
    raise RuntimeError("Exceeded max HLE stops")


def make_hle(virtual_sd: dict[str, bytes], vg: OpenVGCanvas | None = None):
    open_fds: dict[int, list] = {}
    open_finds: set[int] = set()
    next_fd = [100]
    counts = {
        "orig_key": 0, "orig_phys": 0, "vg_clears": 0, "pb3_get_desc": 0,
        "pb3_get_desc_low": 0, "pb3_get_desc_high": 0,
        "commit_ui": 0, "orig_online_manual": 0, "orig_phys_disp": 0,
        "dly_tsk": 0, "dly_ms": 0, "fs_seek": 0, "fs_mkdir": 0, "fs_find": 0, "fs_find_close": 0,
        "lv_lut_apply": 0, "audio_play": 0,
        "power_off_dram_sleep": 0, "orig_ui_heartbeat": 0,
    }
    canvas = vg if vg is not None else OpenVGCanvas(960, 640)

    def rcstr(g: GDB, ptr: int) -> str:
        return g.rmem(ptr, 64).split(b"\x00", 1)[0].decode("ascii", errors="replace")

    def fs_parse(g: GDB):
        p = rcstr(g, g.rreg(0))
        drv = 1 if p.startswith("A:") else (2 if p.startswith("B:") else 0)
        g.wmem(g.rreg(1), struct.pack("<I", drv))
        g.wmem(g.rreg(2), struct.pack("<I", g.rreg(0)))
        g.wreg(0, 0 if drv else 1)

    def fs_open(g: GDB):
        path, mode = rcstr(g, g.rreg(2)), g.rreg(3)
        assert mode != 0x0401
        # Enforce Panasonic real FAT32 8.3 validator @ 0x06678908 (rejects > 8.3 with 0xA402!)
        rel = path[2:] if len(path) >= 2 and path[1] == ":" else path
        for seg in rel.lstrip("\\").split("\\"):
            parts = seg.split(".")
            if (not seg or len(parts) > 2 or len(parts[0]) == 0 or len(parts[0]) > 8
                    or (len(parts) == 2 and len(parts[1]) > 3)):
                g.wreg(0, 0xA402); return
        if mode == 0x0001:
            if path not in virtual_sd:
                g.wreg(0, 0xA406); return
        elif mode == 0x0800:
            if path in virtual_sd:
                g.wreg(0, 0xA405); return
            virtual_sd[path] = b""
        elif mode == 0x0200:
            virtual_sd[path] = b""
        fd = next_fd[0]; next_fd[0] += 1
        open_fds[fd] = [path, mode, 0, False]  # [path, mode, cursor, seeked_for_write]
        g.wmem(g.rreg(1), struct.pack("<I", fd))
        g.wreg(0, 0)

    def fs_seek(g: GDB):
        fd, raw_off, whence = g.rreg(0), g.rreg(1), g.rreg(2)
        assert fd in open_fds, f"FS_SEEK on invalid fd {fd}"
        counts["fs_seek"] += 1
        ent = open_fds[fd]
        soff = struct.unpack("<i", struct.pack("<I", raw_off))[0]
        fsize = len(virtual_sd.get(ent[0], b""))
        if whence == 1:  # Panasonic SEEK_SET
            if soff < 0 or soff > fsize:
                g.wreg(0, 0xA401); return
            ent[2] = soff
            if soff == 0:
                ent[3] = True  # FS_SEEK(fd, 0, 1) before FS_WRITE!
        elif whence == 2:  # Panasonic SEEK_CUR
            np = ent[2] + soff
            if np < 0 or np > fsize:
                g.wreg(0, 0xA401); return
            ent[2] = np
        elif whence == 4:  # Panasonic SEEK_END
            np = fsize + soff
            if soff > 0 or np < 0:
                g.wreg(0, 0xA401); return
            ent[2] = np
        else:
            g.wreg(0, 0xA401); return
        g.wreg(0, 0)

    def fs_read(g: GDB):
        fd, buf_p, length = g.rreg(0), g.rreg(1), g.rreg(3)
        assert (buf_p & 31) == 0
        stat_p = struct.unpack("<I", g.rmem(g.rreg(13) + 4, 4))[0]
        ent = open_fds[fd]
        chunk = virtual_sd.get(ent[0], b"")[ent[2]:ent[2] + length]
        ent[2] += len(chunk)
        if chunk:
            g.wmem(buf_p, chunk)
        g.wmem(stat_p, struct.pack("<II", 0, len(chunk)))
        g.wreg(0, 0)

    def fs_write(g: GDB):
        fd, buf_p, length = g.rreg(0), g.rreg(1), g.rreg(3)
        assert (buf_p & 31) == 0
        assert fd in open_fds, f"FS_WRITE on invalid fd {fd}"
        # Enforce real Panasonic FAT32 iron rule: FS_SEEK(fd, 0, 1) MUST precede FS_WRITE!
        assert open_fds[fd][3], f"Panasonic FS iron rule violated: FS_WRITE on {open_fds[fd][0]} without FS_SEEK(fd,0,1)!"
        stat_p = struct.unpack("<I", g.rmem(g.rreg(13) + 4, 4))[0]
        blob = g.rmem(buf_p, length)
        ent = open_fds[fd]
        prev = bytearray(virtual_sd.get(ent[0], b""))
        cur = ent[2]
        if cur > len(prev):
            prev.extend(b"\x00" * (cur - len(prev)))
        prev[cur:cur + len(blob)] = blob
        virtual_sd[ent[0]] = bytes(prev)
        ent[2] = cur + len(blob)
        g.wmem(stat_p, struct.pack("<II", 0, len(blob)))
        g.wreg(0, 0)

    def fs_close(g: GDB):
        open_fds.pop(g.rreg(0), None); g.wreg(0, 0)

    def fs_find_first(g: GDB):
        counts["fs_find"] += 1
        drv, spec_p, out_hnd_p, out_entries_p = g.rreg(0), g.rreg(1), g.rreg(2), g.rreg(3)
        sp = g.rreg(13)
        out_cnt_p, _resv, out_extra_p = struct.unpack("<III", g.rmem(sp, 12))
        pat_p, _flags, max_cnt, spec_resv, cb_ptr, cb_ctx = struct.unpack("<IHHIII", g.rmem(spec_p, 20))
        assert spec_resv == 0, f"s5_fw_fs_find_first spec.reserved != 0 ({spec_resv})"
        pat = rcstr(g, pat_p)
        if len(pat) >= 2 and pat[1] == ":":
            full_pat = pat
        else:
            full_pat = ("A:" if drv == 1 else "B:") + pat
        assert len(full_pat) <= 63 and full_pat.endswith("*"), f"Invalid find pattern: {full_pat!r}"
        prefix = full_pat[:-1]
        pfx_u = prefix.upper()

        dirs: dict[str, str] = {}
        files: list[tuple[str, str, int, int]] = []
        for k, blob in virtual_sd.items():
            if not k.upper().startswith(pfx_u):
                continue
            rest = k[len(prefix):]
            if not rest:
                continue
            if "\\" in rest:
                dname = rest.split("\\", 1)[0]
                du = dname.upper()
                if du not in dirs:
                    dirs[du] = dname
            else:
                files.append((rest, k, len(blob), 0x20))
        entries: list[tuple[str, str, int, int]] = [
            (dname, prefix + dname, 0, 0x10) for _, dname in sorted(dirs.items())
        ] + sorted(files, key=lambda x: x[0].upper())

        hnd = next_fd[0]; next_fd[0] += 1
        open_finds.add(hnd)
        g.wmem(out_hnd_p, struct.pack("<I", hnd))
        g.wmem(out_extra_p, struct.pack("<I", 0))

        emitted = 0
        if cb_ptr != 0 and entries:
            saved = {r: g.rreg(r) for r in (4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 25)}
            cb_trap = 0x065D3D8A
            raw_addr = (saved[13] - 192) & ~7
            info_addr = raw_addr + 128
            cb_sp = raw_addr - 16
            g.bp(cb_trap)
            try:
                for name, full_p, sz, attr in entries:
                    raw = bytearray(128)
                    nb = name.encode("ascii", errors="ignore")[:12]
                    fb = full_p.encode("ascii", errors="ignore")[:63]
                    raw[0:len(nb)] = nb
                    raw[0x0D:0x0D + len(fb)] = fb
                    struct.pack_into("<QI6H", raw, 0x50, sz, attr, 2026, 12, 1, 2, 0, 0)
                    g.wmem(raw_addr, bytes(raw))
                    g.wmem(info_addr, struct.pack("<II", 0, cb_ctx))
                    _, cb_rc = run_thumb(g, cb_ptr, cb_sp, {cb_trap}, handlers, r0=raw_addr, r1=info_addr, lr=cb_trap)
                    emitted += 1
                    if cb_rc == 0 or (max_cnt and emitted >= max_cnt):
                        break
            finally:
                g.unbp(cb_trap)
                for r, v in saved.items():
                    g.wreg(r, v)
        elif cb_ptr == 0 and out_entries_p != 0 and entries:
            limit = max_cnt if max_cnt else len(entries)
            for name, full_p, sz, attr in entries[:limit]:
                raw = bytearray(128)
                nb = name.encode("ascii", errors="ignore")[:12]
                fb = full_p.encode("ascii", errors="ignore")[:63]
                raw[0:len(nb)] = nb
                raw[0x0D:0x0D + len(fb)] = fb
                struct.pack_into("<QI6H", raw, 0x50, sz, attr, 2026, 12, 1, 2, 0, 0)
                g.wmem(out_entries_p + emitted * 128, bytes(raw))
                emitted += 1

        g.wmem(out_cnt_p, struct.pack("<I", emitted))
        g.wreg(0, 0 if emitted > 0 else 0xA508)

    def fs_find_close(g: GDB):
        counts["fs_find_close"] += 1
        open_finds.discard(g.rreg(0))
        g.wreg(0, 0)

    def egl_get_error(g: GDB):
        g.wreg(0, canvas.egl_err)
        canvas.egl_err = 0x3000

    def egl_q(g: GDB):
        g.wmem(g.rreg(3), struct.pack("<i", canvas.w if g.rreg(2) == 0x3057 else canvas.h))
        g.wreg(0, 1)

    def egl_query_api(g: GDB):
        g.wreg(0, canvas.egl_api)

    def egl_get_cur_ctx(g: GDB):
        g.wreg(0, canvas.egl_ctx)

    def egl_get_cur_surf(g: GDB):
        g.wreg(0, canvas.egl_draw_surf)

    def vg_get_error(g: GDB):
        g.wreg(0, canvas.vg_err)
        canvas.vg_err = 0

    def vg_flush(g: GDB):
        canvas.vg_flushes += 1

    def vg_finish(g: GDB):
        canvas.vg_finishes += 1

    def vg_destroy_paint(g: GDB):
        canvas.paints.pop(g.rreg(0), None)

    def vg_destroy_image(g: GDB):
        canvas.images.pop(g.rreg(0), None)

    def vg_load_id(g: GDB):
        canvas.matrices[int(canvas.state[0x1100])] = IDENTITY.copy()

    def vg_load_mat(g: GDB):
        canvas.matrices[int(canvas.state[0x1100])] = list(struct.unpack("<9f", g.rmem(g.rreg(0), 36)))

    def vg_get_mat(g: GDB):
        g.wmem(g.rreg(0), struct.pack("<9f", *canvas.matrices[int(canvas.state[0x1100])]))

    def vg_translate(g: GDB):
        m = canvas.matrices[int(canvas.state[0x1100])]
        m[6] += u32_to_f32(g.rreg(0))
        m[7] += u32_to_f32(g.rreg(1))

    def vg_scale(g: GDB):
        m = canvas.matrices[int(canvas.state[0x1100])]
        sx, sy = u32_to_f32(g.rreg(0)), u32_to_f32(g.rreg(1))
        m[0] *= sx; m[1] *= sx
        m[3] *= sy; m[4] *= sy

    def text_create_path(g: GDB):
        desc_p, utf8_p = g.rreg(0), g.rreg(1)
        desc = g.rmem(desc_p, 12)
        w_px = desc[0] if desc[0] else 24
        h_px = desc[1] if desc[1] else w_px
        raw = g.rmem(utf8_p, 128).split(b"\x00", 1)[0]
        text = raw.decode("utf-8", errors="replace")
        ph = canvas.next_fdl_path; canvas.next_fdl_path += 1
        canvas.fdl_paths[ph] = (w_px, h_px, text)
        g.wreg(0, ph)

    def text_release_path(g: GDB):
        ph = g.rreg(0)
        if canvas.strict_handles:
            assert ph in canvas.fdl_paths, f"STALE/DOUBLE-RELEASE FDL VGPath 0x{ph:X}!"
        canvas.fdl_paths.pop(ph, None)

    def text_draw_path(g: GDB):
        _desc_p, ph, rgba = g.rreg(0), g.rreg(1), g.rreg(2)
        canvas.draw_fdl_path(ph, rgba)
        g.wreg(0, 0)

    def vg_setf(g: GDB):
        canvas.state[g.rreg(0)] = u32_to_f32(g.rreg(1))

    def vg_getf(g: GDB):
        g.wreg(0, f32_to_u32(float(canvas.state.get(g.rreg(0), 0.0))))

    def vg_seti(g: GDB):
        canvas.state[g.rreg(0)] = struct.unpack("<i", struct.pack("<I", g.rreg(1)))[0]

    def vg_geti(g: GDB):
        v = int(canvas.state.get(g.rreg(0), 0))
        g.wreg(0, v & 0xFFFFFFFF)

    def vg_set_param_i(g: GDB):
        obj = g.rreg(0)
        if canvas.strict_handles:
            assert obj in canvas.paints, f"STALE/DESTROYED VGPaint handle 0x{obj:X} in vgSetParameteri!"
        canvas.paints.setdefault(obj, {})[g.rreg(1)] = g.rreg(2)

    def vg_set_param_fv(g: GDB):
        obj, param, cnt, ptr = g.rreg(0), g.rreg(1), g.rreg(2), g.rreg(3)
        if canvas.strict_handles:
            assert obj in canvas.paints, f"STALE/DESTROYED VGPaint handle 0x{obj:X} in vgSetParameterfv!"
        canvas.paints.setdefault(obj, {})[param] = list(struct.unpack(f"<{cnt}f", g.rmem(ptr, cnt * 4)))

    def vg_create_paint(g: GDB):
        h = canvas.next_paint; canvas.next_paint += 1
        canvas.paints[h] = {0x1A00: 0x1B00, 0x1A01: [0.0, 0.0, 0.0, 1.0]}
        g.wreg(0, h)

    def vg_set_paint(g: GDB):
        p, modes = g.rreg(0), g.rreg(1)
        if canvas.strict_handles and p not in (0, 0x77770001, 0x77770002):
            assert p in canvas.paints, f"STALE/DESTROYED VGPaint handle 0x{p:X} in vgSetPaint!"
        if modes & 1: canvas.bound_paints[1] = p
        if modes & 2: canvas.bound_paints[2] = p

    def vg_get_paint(g: GDB):
        g.wreg(0, canvas.bound_paints.get(g.rreg(0), 0))

    def vg_setfv(g: GDB):
        param, cnt, ptr = g.rreg(0), g.rreg(1), g.rreg(2)
        if param == 0x1121 and cnt == 4:
            canvas.clear_color = list(struct.unpack("<4f", g.rmem(ptr, 16)))

    def vg_getfv(g: GDB):
        param, cnt, ptr = g.rreg(0), g.rreg(1), g.rreg(2)
        if param == 0x1121 and cnt == 4:
            g.wmem(ptr, struct.pack("<4f", *canvas.clear_color))

    def vg_clear_fn(g: GDB):
        counts["vg_clears"] += 1
        x, y, w, h = (struct.unpack("<i", struct.pack("<I", g.rreg(i)))[0] for i in range(4))
        canvas.clear_rect(x, y, w, h)

    def vg_create_std_img(g: GDB):
        fmt, w, h, nbytes = g.rreg(0), g.rreg(1), g.rreg(2), g.rreg(3)
        data_ptr = struct.unpack("<I", g.rmem(g.rreg(13) + 0, 4))[0]
        # STRICT REAL-HARDWARE DMP CHECK @ 0x065E7BFE: data_ptr MUST be 128-byte aligned!
        if (data_ptr & 0x7F) != 0:
            raise AssertionError(
                f"DMP 0x065E7BFE REJECTED vgCreateImageStandardDataDMP: data_ptr=0x{data_ptr:08X} is NOT 128-byte aligned!"
            )
        assert fmt == 0xC2 and (w % 16) == 0 and (h % 8) == 0 and nbytes == w * h * 4
        ih = canvas.next_img; canvas.next_img += 1
        canvas.images[ih] = (data_ptr, w, h)
        g.wreg(0, ih)

    def vg_draw_subimg(g: GDB):
        ih, sx, sy, sw = g.rreg(0), g.rreg(1), g.rreg(2), g.rreg(3)
        sh = struct.unpack("<i", g.rmem(g.rreg(13) + 0, 4))[0]
        canvas.draw_subimage(g, ih, sx, sy, sw, sh)

    def vg_draw_path_dmp(g: GDB):
        dtype = g.rreg(1)
        scale = u32_to_f32(g.rreg(2))
        bias = u32_to_f32(g.rreg(3))
        num_segs, segs_p, coords_p, modes = struct.unpack("<iIII", g.rmem(g.rreg(13), 16))
        segs = list(g.rmem(segs_p, num_segs))
        ncoords = sum(2 if (s & 0x1E) in (0x02, 0x04) else (4 if (s & 0x1E) == 0x0A else 0) for s in segs)
        assert dtype == 1
        coords = list(struct.unpack(f"<{ncoords}h", g.rmem(coords_p, ncoords * 2))) if ncoords else []
        canvas.draw_path(segs, coords, scale, bias, modes)

    def inc(k, ret=0):
        def _f(g: GDB):
            counts[k] += 1
            if ret is not None:
                g.wreg(0, ret)
        return _f

    def pop_phys_stub(n_regs: int):
        def _f(g: GDB):
            counts["orig_phys_disp"] += 1
            sp = g.rreg(13)
            saved = struct.unpack(f"<{n_regs}I", g.rmem(sp, n_regs * 4))
            g.wreg(14, saved[-1])
            g.wreg(13, sp + n_regs * 4)
        return _f

    def pop_power_off_stub(g: GDB):
        counts["power_off_dram_sleep"] += 1
        sp = g.rreg(13)
        saved = struct.unpack("<8I", g.rmem(sp, 32))
        for i, reg in enumerate((4, 5, 6, 7, 8, 9, 10)):
            g.wreg(reg, saved[i])
        g.wreg(14, saved[7])
        g.wreg(13, sp + 32)

    def rtos_dly_tsk(g: GDB):
        counts["dly_tsk"] += 1
        counts["dly_ms"] += g.rreg(0)
        g.wreg(0, 0)

    def lv_lut_apply(g: GDB):
        slot, lcd_en, hdmi_en = g.rreg(0), g.rreg(1), g.rreg(2)
        counts["lv_lut_apply"] += 1
        # Enforce real hardware black-screen guard: enabling ISP 3D-LUT requires valid 0xBEEF/1 header!
        if lcd_en or hdmi_en:
            assert 1 <= slot <= 4, f"lv_lut_apply invalid slot {slot} with enable={lcd_en}/{hdmi_en}"
            ptr = struct.unpack("<I", g.rmem(0x08A9D47C + slot * 4, 4))[0]
            assert 0x06000000 <= ptr < 0xC0000000 and (ptr & 3) == 0, f"lv_lut_apply invalid slot_ptr 0x{ptr:08X}"
            hdr = struct.unpack("<HH", g.rmem(ptr, 4))
            assert hdr == (0xBEEF, 1), f"lv_lut_apply black-screen hazard: bad 0xBEEF hdr {hdr} @ 0x{ptr:08X}"

    def pb3_get_desc_low(g: GDB):
        counts["pb3_get_desc"] += 1
        counts["pb3_get_desc_low"] += 1
        g.wreg(0, 0)

    def pb3_get_desc_high(g: GDB):
        counts["pb3_get_desc"] += 1
        counts["pb3_get_desc_high"] += 1
        g.wreg(0, 0)

    handlers = {
        0x06426DA6: fs_parse,
        0x067DC0D4: fs_open,
        0x067ADAC8: fs_seek,
        0x06432F00: fs_read,
        0x067302D4: fs_write,
        0x067DA160: fs_close,
        0x065D3C72: fs_find_first,
        0x065D3D62: fs_find_close,
        0x065C6CFC: inc("fs_mkdir", 0),
        0x066C23E8: rtos_dly_tsk,
        0x066AE6BC: lv_lut_apply,
        0x06479B38: inc("audio_play", 0),
        0x064C0D74: egl_get_error,
        0x064C2180: egl_q,
        0x064C2386: egl_query_api,
        0x064C38F6: egl_get_cur_ctx,
        0x064C3952: egl_get_cur_surf,
        0x065D9280: vg_get_error,
        0x065D92A2: vg_flush,
        0x065D92CA: vg_finish,
        0x065D92F2: vg_load_id,
        0x065D9306: vg_load_mat,
        0x065D931E: vg_get_mat,
        0x065D934E: vg_translate,
        0x065D936A: vg_scale,
        0x065D93BA: vg_setf,
        0x065D93D6: vg_seti,
        0x065D93F2: vg_setfv,
        0x065D9432: vg_getf,
        0x065D9450: vg_geti,
        0x065D948C: vg_getfv,
        0x065D9572: vg_set_param_i,
        0x065D961C: vg_set_param_fv,
        0x065D9B0C: vg_clear_fn,
        0x065D9DA4: vg_create_paint,
        0x065D9DBE: vg_destroy_paint,
        0x065D9DE8: vg_set_paint,
        0x065D9E04: vg_get_paint,
        0x065D9EA0: vg_destroy_image,
        0x065DA76E: vg_draw_subimg,
        0x065DA884: vg_draw_path_dmp,
        0x065DA992: vg_create_std_img,
        0x072A09B6: text_create_path,
        0x072A09BE: text_release_path,
        0x072A09F0: text_draw_path,
        0x0683291C: inc("commit_ui", None),
        0x06832C1C: inc("orig_ui_heartbeat", None),
        0x068A35A6: inc("orig_online_manual", None),
        0x066C1B4C: lambda g: None,     # OSD cache addr passthrough (returns r0 unchanged)
        0x06643680: inc("orig_key", None),
        0x066BFD22: inc("orig_phys", 0),
        0x0663EB5E: pop_phys_stub(10),  # after push.w {r4-r11, ip, lr}
        0x0663E882: pop_phys_stub(8),   # after push.w {r4-r10, lr}
        0x0663FE38: pop_phys_stub(8),   # after push.w {r4-r10, lr}
        0x0663E3AA: pop_phys_stub(8),   # after push.w {r2-r8, lr}
        0x0644F9C2: pop_power_off_stub, # after push.w {r4-r10, lr} in s5_fw_power_off_dram_sleep (0x0644F9BE)
        0x07864ACC: pb3_get_desc_low,   # Real DC-S5 Low-VA Cached 07_postboot3 callee!
        0x87864ACC: pb3_get_desc_high,  # High-VA Uncached alias (legacy)
    }
    return handlers, counts, canvas


def read_ledger(g: GDB, ledger_addr: int) -> dict:
    raw = g.rmem(ledger_addr, 80 + 16 * 56)
    magic, list_found, list_drive, listed, loaded, failed, trace_len, _, _, arena_used, trace_raw = struct.unpack_from("<I8BI64s", raw, 0)
    trace = trace_raw[:trace_len].decode("ascii", errors="replace")
    recs = []
    for i in range(min(listed, 16)):
        r_name, load_base, pl_sz, bss_sz, crc, init_rc, status, _, _, _ = struct.unpack_from("<32s4Ii4B", raw, 80 + i * 56)
        recs.append({
            "name": r_name.split(b"\x00", 1)[0].decode("ascii", errors="replace"),
            "load_base": load_base,
            "payload_size": pl_sz,
            "bss_size": bss_sz,
            "init_rc": init_rc,
            "status": status,
        })
    return {
        "magic": magic, "list_found": list_found, "list_drive": list_drive,
        "listed_count": listed, "loaded_count": loaded, "failed_count": failed,
        "arena_used": arena_used, "trace": trace, "records": recs,
    }


def read_ui_state(g: GDB, ui_addr: int) -> dict:
    raw = g.rmem(ui_addr, 148)
    vals = struct.unpack_from("<I8B34I", raw, 0)
    return {
        "magic": vals[0], "visible": vals[1], "dialog_open": vals[2], "cfg_status": vals[3],
        "nav_depth": vals[4], "page_count": vals[5], "item_count": vals[6], "hud_count": vals[7],
        "dirty": vals[8], "now_ms": vals[9], "open_count": vals[10], "render_count": vals[11],
        "key_events": vals[12], "blocked_phys_events": vals[13], "total_commits": vals[14],
        "live_tick_checks": vals[15], "live_diff_redraws": vals[16], "live_skipped_nochange": vals[17],
        "cfg_loaded_records": vals[18], "cfg_saved_records": vals[19], "gpu_ready": vals[20],
        "paint_fill": vals[21], "paint_stroke": vals[22],
        "img_white": vals[23], "img_dark": vals[24], "img_muted": vals[25],
        "gpu_ctx": vals[26], "gpu_dpy": vals[27], "gpu_epoch": vals[28], "egl_epoch": vals[29],
        "egl_destroy_ctx_cnt": vals[30], "egl_terminate_cnt": vals[31], "gpu_reinit_cnt": vals[32],
        "render_skip_cnt": vals[33], "vg_err_cnt": vals[34], "last_vg_err": vals[35],
        "last_vg_stage": vals[36], "last_egl_err": vals[37], "cache_evict_inter": vals[38],
        "cache_evict_intra": vals[39], "pb1_heal_cnt": vals[40], "diag_flush_cnt": vals[41],
    }


def read_kv_state(g: GDB, kv_addr: int) -> dict:
    raw = g.rmem(kv_addr, 40)
    vals = struct.unpack_from("<I4B8I", raw, 0)
    return {
        "magic": vals[0], "initialized": vals[1], "drive_idx": vals[2],
        "active_slot": vals[3], "dirty": vals[4], "generation": vals[5],
        "mod_count": vals[6], "entry_count": vals[7], "pool_used_bytes": vals[8],
        "load_ok_slots": vals[9], "flush_count": vals[10],
        "pruned_mods": vals[11], "pruned_entries": vals[12],
    }


def test_in_camera_safe_gate(qemu_bin: Path, fw_bin: Path, prog_bin: Path, comp_table_bin: Path, log_dir: Path) -> dict:
    table_bytes = comp_table_bin.read_bytes()
    rel_off_3 = struct.unpack_from("<I", table_bytes, 3 * 0x5C + 0x0C)[0]
    dram_base = 0x10000000
    prog_dram_addr = dram_base + rel_off_3
    tbl_struct_addr = dram_base + 0xE8
    sp_base = 0x0A002800

    with fw_bin.open("rb") as f:
        f.seek(0x200)
        inner_hdr_and_tbl = f.read(0x1400)

    magic_seeds = [
        (5,  0x00, bytes.fromhex("4c4f414414d01c0b34543c0b0070140b14d01c0b50de5b07643e6407")),
        (7,  0x00, bytes.fromhex("4c4f414424423d0b605bfa0b00903c0b24423d0bc4c69e07e8789f07")),
        (9,  0x00, bytes.fromhex("4c4f41448471120c7454220c00b0110c8471120cd03dfb0754fffb07")),
        (20, 0x00, bytes.fromhex("46444c20466f6e7400")),
        (29, 0x24, bytes.fromhex("18286f01")),
        (30, 0x00, bytes.fromhex("68737173")),
        (31, 0x00, bytes.fromhex("68737173")),
        (43, 0x00, bytes.fromhex("43444e4e")),
        (44, 0x00, bytes.fromhex("43444e4e")),
    ]

    with QemuBox(qemu_bin, "512M", [(prog_bin, 0x06280000), (prog_bin, prog_dram_addr)], log_dir / "t9_gate") as qb:
        g = qb.gdb
        TRAP_PASS, TRAP_FAIL, TRAP_MMU = 0x068C7278, 0x068C7236, 0x0A003F00
        g.wmem(TRAP_MMU, b"\x00\xbf\x00\xbf")
        g.bp(TRAP_MMU)
        enable_normal_mmu(g, trap=TRAP_MMU)
        g.unbp(TRAP_MMU)
        g.bp(TRAP_PASS); g.bp(TRAP_FAIL)

        g.wmem(dram_base, inner_hdr_and_tbl)
        for c_idx, m_off, m_bytes in magic_seeds:
            c_rel = struct.unpack_from("<I", table_bytes, c_idx * 0x5C + 0x0C)[0]
            g.wmem(dram_base + c_rel + m_off, m_bytes)
        g.wmem(sp_base + 0xE8, struct.pack("<I", dram_base))
        g.wmem(sp_base + 0x104, struct.pack("<I", tbl_struct_addr))

        t0 = time.perf_counter()
        stop_a, _ = run_thumb(g, 0x068C7274, sp_base, {TRAP_PASS, TRAP_FAIL}, {}, max_stops=10)
        dt_a = time.perf_counter() - t0
        assert stop_a == TRAP_PASS

        ch4_off = 0x063CA780 - 0x06280000
        orig_b = g.rmem(prog_dram_addr + ch4_off, 1)[0]
        g.wmem(prog_dram_addr + ch4_off, bytes([orig_b ^ 0x01]))
        t1 = time.perf_counter()
        stop_b, _ = run_thumb(g, 0x068C7274, sp_base, {TRAP_PASS, TRAP_FAIL}, {}, max_stops=10)
        dt_b = time.perf_counter() - t1
        assert stop_b == TRAP_FAIL

    print(f"[PASS] QEMU Test 9 (In-Camera Safe-To-Flash Gate v2 LIVE): Valid DevKit -> PASS @ 0x068C7278 ({dt_a:.2f}s) | 1-bit Ch4 -> ABORT @ 0x068C7236 ({dt_b:.2f}s)")
    return {"valid_stop": hex(stop_a), "tamper_stop": hex(stop_b), "pass_sec": round(dt_a, 3), "reject_sec": round(dt_b, 3)}


def main() -> None:
    ap = add_common_qemu_args(argparse.ArgumentParser())
    args = ap.parse_args()
    args.qemu = resolve_qemu_bin(args.qemu)

    t_all = time.perf_counter()
    mod_bytes = args.mod_bin.read_bytes()
    lut17_bytes = (args.mods_dir / "lut17.s5p").read_bytes()
    vpatch_bytes = (args.mods_dir / "v_patch.s5p").read_bytes()
    neontst_bytes = (args.mods_dir / "neontst.s5p").read_bytes()

    mod_man = json.loads(args.mod_manifest.read_text(encoding="utf-8"))
    exp = mod_man["exported_symbols"]
    core_state_addr = int(exp["g_core_state"], 16)
    ledger_addr = int(exp["g_plugin_ledger"], 16)
    ui_state_addr = int(exp["g_ui_state"], 16)
    kv_state_addr = int(exp["g_kv_state"], 16)
    core_shutdown_addr = int(exp["core_shutdown"], 16)
    trace_clear_addr = int(exp["s5_plugin_trace_clear"], 16)
    ui_tick_addr = int(exp["s5_ui_on_poll_tick"], 16)

    with tempfile.TemporaryDirectory(prefix="s5-ui-qemu-") as td:
        td_path = Path(td)
        unpack_dir = td_path / "unpacked"
        subprocess.run([
            "node", str(DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"),
            "--unpack", "--in", str(args.firmware), "--out-dir", str(unpack_dir), "--indices", "3,5,7,20",
        ], check=True)
        prog_bin = unpack_dir / "03_program.bin"
        pb1_bin  = unpack_dir / "05_postboot1.bin"
        pb3_bin  = unpack_dir / "07_postboot3.bin"
        osd_bin  = unpack_dir / "20_osdover.bin"
        tbl_bin  = unpack_dir / "component_table_48.bin"

        # Verify 20_osdover.bin is 100% UNMODIFIED official V2.9 (strict 47/48 partitions 0-byte diff!)
        import hashlib
        osd_sha = hashlib.sha256(osd_bin.read_bytes()).hexdigest()
        assert osd_sha == "f0305598ea9cac9ba916e5a8a6d0c4f62aad590f181b1908937676743ac15ab8", (
            f"20_osdover.bin MUST be 0-byte diff from stock V2.9! got {osd_sha}"
        )

        prog_raw = prog_bin.read_bytes()
        pb1_raw  = pb1_bin.read_bytes()
        pb3_raw  = pb3_bin.read_bytes()
        stock_egl_term_bytes = prog_raw[0x064C111C - 0x06280000:0x064C111C - 0x06280000 + 4]
        stock_egl_dctx_bytes = prog_raw[0x064C33EE - 0x06280000:0x064C33EE - 0x06280000 + 4]
        stock_egl_bytes    = prog_raw[0x064C3CDA - 0x06280000:0x064C3CDA - 0x06280000 + 4]
        stock_power_off_bytes = prog_raw[0x0644F9BE - 0x06280000:0x0644F9BE - 0x06280000 + 4]
        stock_phys_gate_bl = prog_raw[0x06642F5C - 0x06280000:0x06642F5C - 0x06280000 + 4]
        stock_style_bytes  = prog_raw[0x066A07F4 - 0x06280000:0x066A07F4 - 0x06280000 + 4]
        stock_om_bytes     = prog_raw[0x0685942A - 0x06280000:0x0685942A - 0x06280000 + 4]
        stock_osdstr_bytes = pb1_raw[0x073636F2 - 0x07267000:0x073636F2 - 0x07267000 + 4]
        stock_osdchr_bytes = pb1_raw[0x073636AC - 0x07267000:0x073636AC - 0x07267000 + 4]
        touch_msg_call = 0x06475BCC
        stock_touch_bytes = prog_raw[touch_msg_call - 0x06280000:touch_msg_call - 0x06280000 + 4]
        stock_pb3_bytes    = pb3_raw[0x877537A2 - 0x87707000:0x877537A2 - 0x87707000 + 4]
        stock_lut17_sites  = {
            va: prog_raw[va - 0x06280000:va - 0x06280000 + 4]
            for va in (0x065406A4, 0x065406CA, 0x066AE702, 0x066AE7C4, 0x066AE7DC, 0x0677A6E6, 0x06890D38)
        }
        stock_vpatch_hook_sites = {
            va: prog_raw[va - 0x06280000:va - 0x06280000 + 4]
            for va in (0x06826102, 0x0646287E, 0x06693104, 0x065AF25C, 0x065A6742, 0x0656DDAA)
        }
        stock_vpatch_zerohook_sites = {
            0x067E6DA4: prog_raw[0x067E6DA4 - 0x06280000:0x067E6DA4 - 0x06280000 + 4],
        }
        stock_vpatch_sites = {**stock_vpatch_hook_sites, **stock_vpatch_zerohook_sites}

        # Authentic DC-S5 V2.9 physical load layout (verified from 03_program.bin @ 0x06F52BB4 / 0x06F52BD4):
        # 07_postboot3 loads at Low-VA 0x07707000 and is automatically mirrored at High-VA 0x87707000 by MMU!
        QEMU_LOADS = [(prog_bin, 0x06280000), (pb1_bin, 0x07267000), (pb3_bin, 0x07707000)]

        RET_TRAP = 0x0A003F00

        def init_box(qb: QemuBox, vsd: dict[str, bytes], vg: OpenVGCanvas | None = None):
            g = qb.gdb
            g.wmem(RET_TRAP, b"\x00\xbf\x00\xbf")
            # Stub EGL bodies AFTER their real 4B prologues so inline hooks + trampolines execute natively!
            # eglTerminate (0x064C111C) & eglDestroyContext (0x064C33EE): push.w {r4-r10, lr} -> movs r0,#1; pop.w {r4-r10, pc}
            g.wmem(0x064C1120, bytes.fromhex("0120bde8f087"))
            g.wmem(0x064C33F2, bytes.fromhex("0120bde8f087"))
            # eglSwapBuffers (0x064C3CDA): push.w {r4-r8, lr} -> movs r0, #1; pop.w {r4-r8, pc}
            g.wmem(0x064C3CDE, bytes.fromhex("0120bde8f081"))
            g.bp(RET_TRAP)
            enable_normal_mmu(g, trap=RET_TRAP)
            h, c, canvas = make_hle(vsd, vg)
            for a in list(h) + [0x064759CA, 0x06642F60, 0x0685942E]:
                g.bp(a)
            return g, h, c, canvas

        # Tests 1 & 3: Empty SD -> 100% stock passthrough -> Hot-Insert SD -> Phys Button Loads!
        sd_13: dict[str, bytes] = {}
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t13") as qb:
            g, h, c, _ = init_box(qb, sd_13)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            assert c["orig_key"] == 1 and c["orig_phys"] == 1
            assert g.rmem(0x070FC000 + 12, 3) == b"\x00\x00\x01"
            assert g.rmem(0x064C3CDA, 4) == stock_egl_bytes and g.rmem(0x0685942A, 4) == stock_om_bytes
            print("[PASS] QEMU Test 1 (No SD Card): Minimal Stage-1 passthrough 100% stock, 0 hooks installed")

            sd_13["A:\\S5_DK.BIN"] = mod_bytes
            run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            assert g.rmem(0x070FC000 + 12, 3) == b"\x01\x00\x00" and c["orig_phys"] == 2
            print("[PASS] QEMU Test 3 (SD Hot-Insert via Physical Key 0x06642F5C): Auto-loaded cleanly")

        # Test 2: Corrupt A:\ CRC32 Reject + Dual-Slot B:\ Fallback
        bad_mod = bytearray(mod_bytes); bad_mod[48] ^= 0x01
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t2a") as qb:
            g, h, _, _ = init_box(qb, {"A:\\S5_DK.BIN": bytes(bad_mod)})
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert g.rmem(0x070FC000 + 12, 3) == b"\x00\x00\x03"
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t2b") as qb:
            g, h, _, _ = init_box(qb, {"A:\\S5_DK.BIN": bytes(bad_mod), "B:\\S5_DK.BIN": mod_bytes})
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert g.rmem(0x070FC000 + 12, 4) == b"\x01\x00\x00\x01"
            print("[PASS] QEMU Test 2 (CRC32 + Dual-Slot): Corrupt A:\\ rejected (err=3) & valid B:\\ loaded")

        # Test 4: Boot-Loop Breaker safely relocated to 0x07202000 (avoids 20_osdover @ 0x0F000000!)
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t4") as qb:
            g, h, c, _ = init_box(qb, {"A:\\S5_DK.BIN": mod_bytes})
            g.wmem(0x07202000, struct.pack("<4I", 0x47423553, 2, 2, 0x12345678))
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert g.rmem(0x070FC000 + 12, 3) == b"\x00\x01\x05" and c["orig_key"] == 1
            print("[PASS] QEMU Test 4 (Boot-Loop Breaker @ 0x07202000): 2 failures -> auto safe_mode=1")

        # Test 5A: Strict Explicit-Only Policy — *.s5p exist WITHOUT LIST.TXT -> 0 plugins loaded!
        sd_5a = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
            "A:\\MODS\\neontst.s5p": neontst_bytes,
        }
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t5a") as qb:
            g, h, _, _ = init_box(qb, sd_5a)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = read_ledger(g, ledger_addr)
            assert led["magic"] == 0x474C5053
            assert led["list_found"] == 0 and led["listed_count"] == 0 and led["loaded_count"] == 0
            for va, exp_b in {**stock_lut17_sites, **stock_vpatch_sites}.items():
                assert g.rmem(va, 4) == exp_b, f"Unlisted plugin patched 0x{va:08X}!"
            print("[PASS] QEMU Test 5A (Strict Explicit-Only, No LIST.TXT): 3 .s5p on SD -> 0 plugins loaded!")

        # Tests 5B & 6: Forward LIST.TXT = [lut17.s5p, v_patch.s5p] (neontst.s5p unlisted) + Atomic core_shutdown()
        list_lv = (
            b"\xef\xbb\xbf# Explicit forward order\r\n"
            b"   lut17.s5p  \r\n\r\nv_patch.s5p\nLUT17.S5P\n../evil.s5p\n"
        )
        sd_6 = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": list_lv,
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
            "A:\\MODS\\neontst.s5p": neontst_bytes,
        }
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t6") as qb:
            g, h, c, _ = init_box(qb, sd_6)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert g.rmem(0x070FC000 + 12, 3) == b"\x01\x00\x00"
            assert sd_6.get("A:\\S5_DK.LOG", b"").startswith(b"S5_CORE_V3_UI_OK\n")

            cs = struct.unpack("<2I4i3I", g.rmem(core_state_addr, 36))
            assert cs[0] == 0x33524F43 and cs[1] == 1 and cs[2] == -5 and cs[3] == -2 and cs[4] == -2 and cs[5] == 2

            led = read_ledger(g, ledger_addr)
            assert led["list_found"] == 1 and led["listed_count"] == 2 and led["loaded_count"] == 2
            assert led["records"][0]["name"] == "lut17.s5p" and led["records"][0]["status"] == 0
            assert led["records"][1]["name"] == "v_patch.s5p" and led["records"][1]["status"] == 0
            assert all(r["name"] != "neontst.s5p" for r in led["records"])
            print("[PASS] QEMU Test 5B (Explicit LIST.TXT + Unlisted Isolation): loaded=[lut17.s5p, v_patch.s5p], neontst.s5p untouched!")

            # Verify all lut17 hooks & fused v_patch 6 hooks are live, while 0x067E6DA4 remains zero-hook
            # (0x067E6DD8 format table is written directly without hooking 0x067E6DA4)!
            for va, exp_b in stock_lut17_sites.items():
                assert g.rmem(va, 4) != exp_b, f"Expected live lut17 hook @ 0x{va:08X}!"
            for va, exp_b in stock_vpatch_hook_sites.items():
                assert g.rmem(va, 4) != exp_b, f"Expected live fused v_patch hook @ 0x{va:08X}!"
            for va, exp_b in stock_vpatch_zerohook_sites.items():
                assert g.rmem(va, 4) == exp_b, f"Expected 0x{va:08X} to remain zero-hook!"
            assert struct.unpack("<I", g.rmem(0x067E7074, 4))[0] == 0x03FC, "0x067E6DD8 format table not patched!"
            # Verify fused v_patch hook @ 0x06826102 returns 0 (unlimited) while keeping 0x068261B6 stock
            assert struct.unpack("<H", g.rmem(0x068261B6, 2))[0] == 0x4628
            _, rtl_rv = run_thumb(g, 0x06826102, 0x0A002FF0, {RET_TRAP}, h, r0=0, lr=RET_TRAP)
            assert rtl_rv == 0, f"v_patch rec_time_limit expected 0, got {rtl_rv}"

            _, rem_active = run_thumb(g, core_shutdown_addr, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert rem_active == 0
            assert g.rmem(0x064C111C, 4) == stock_egl_term_bytes
            assert g.rmem(0x064C33EE, 4) == stock_egl_dctx_bytes
            assert g.rmem(0x064C3CDA, 4) == stock_egl_bytes
            assert g.rmem(0x0644F9BE, 4) == stock_power_off_bytes
            assert g.rmem(0x0685942A, 4) == stock_om_bytes
            assert g.rmem(0x073636F2, 4) == stock_osdstr_bytes
            assert g.rmem(0x073636AC, 4) == stock_osdchr_bytes
            assert struct.unpack("<I", g.rmem(0x067E7074, 4))[0] == 0x03FA, "core_shutdown failed to restore 0x067E7074!"
            for va, exp_b in {**stock_lut17_sites, **stock_vpatch_sites}.items():
                assert g.rmem(va, 4) == exp_b, f"core_shutdown failed to restore 0x{va:08X}!"
            print("[PASS] QEMU Test 6 (Forward Load [lut17, v_patch] + lut17/v_patch 6 Hooks + 0x067E6DA4 Zero-Hook + Atomic Restore): 100% PASS!")

        # Test 7: Reversed LIST.TXT Order [v_patch.s5p, lut17.s5p]
        sd_7 = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"v_patch.s5p\nlut17.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t7") as qb:
            g, h, _, _ = init_box(qb, sd_7)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led7 = read_ledger(g, ledger_addr)
            assert led7["loaded_count"] == 2
            assert led7["records"][0]["name"] == "v_patch.s5p" and led7["records"][0]["status"] == 0
            assert led7["records"][1]["name"] == "lut17.s5p" and led7["records"][1]["status"] == 0
            print("[PASS] QEMU Test 7 (Reversed LIST.TXT Order [v_patch.s5p, lut17.s5p]): exact reversed load order verified!")

        # Test 8: Fault Isolation inside LIST.TXT
        bad_lut17 = bytearray(lut17_bytes); bad_lut17[40] ^= 0x01
        sd_8 = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\nv_patch.s5p\n",
            "A:\\MODS\\lut17.s5p": bytes(bad_lut17),
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t8") as qb:
            g, h, c, _ = init_box(qb, sd_8)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led = read_ledger(g, ledger_addr)
            assert led["loaded_count"] == 1 and led["failed_count"] == 1
            assert led["records"][0]["name"] == "lut17.s5p" and led["records"][0]["status"] == 3
            assert led["records"][1]["name"] == "v_patch.s5p" and led["records"][1]["status"] == 0
            print("[PASS] QEMU Test 8 (Fault Isolation in LIST.TXT): Corrupt lut17.s5p skipped (CRC err=3), v_patch.s5p loaded!")

        # Test 9: LIVE In-Camera Safe-To-Flash Gate v2 (0x068C7274 -> 0x070F8000)
        t9_res = test_in_camera_safe_gate(args.qemu, args.firmware, prog_bin, tbl_bin, td_path)

        # Test 10: Default Shipped LIST.TXT (lut17.s5p + v_patch.s5p) + 05_postboot1 Dynamic Rename & Self-Heal
        #          + Real DC-S5 1024x768 EGL Surface / Mode-0 960x640 Rear LCD Scanout + OpenVG Invariance + Modal Dialog!
        out_png_dir = DEVKIT_ROOT / "out"
        sd_default = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": (args.mods_dir / "LIST.TXT").read_bytes(),
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
            "A:\\MODS\\neontst.s5p": neontst_bytes,
        }
        vg_def = OpenVGCanvas(1024, 768)
        vg_def_pre = vg_def.snapshot_vg_state()
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t10def") as qb:
            g, h, c, canvas = init_box(qb, sd_default, vg_def)
            delivered_events = []
            released_packets = []
            touch_down, touch_up, touch_move = 1, 2, 3
            touch_packet = 0x0A003500
            ui_message = 0x0A003520

            def record_stock_input(gdb: GDB):
                delivered_events.append(struct.unpack("<H", gdb.rmem(gdb.rreg(0) + 8, 2))[0])
                gdb.wreg(0, 0)  # Stop before stock rendering.

            def release_ui_packet(gdb: GDB):
                released_packets.append(gdb.rreg(0))
                gdb.wreg(0, 0)

            # Run the stock uiTSK message dispatcher and, if passed, its touch handler.
            # Select the stock menu branch and stop at its touch packet validation.
            for handler, callback in (
                (0x06866704, record_stock_input),
                (0x067F0DD0, release_ui_packet),
                (0x066AE46E, lambda gdb: gdb.wreg(0, 1)),
            ):
                h[handler] = callback
                g.bp(handler)
            g.wmem(0x08CC49E0, b"\0\0")
            g.bp(0x06475E66)

            def dispatch_input(event: int, x: int = 0, y: int = 0):
                raw_x, raw_y = x * 640 // 960, y * 480 // 640
                g.wmem(touch_packet, struct.pack("<11H", raw_x, raw_y, 0, 0, event, *([0] * 6)))
                g.wmem(ui_message, struct.pack("<5I", 0, 0, 0x11F410, touch_packet, 0x16))
                released_before = len(released_packets)
                _, handled = run_thumb(g, 0x06475886, 0x0A002FF0, {RET_TRAP}, h, r0=ui_message, lr=RET_TRAP)
                assert handled == 1
                assert released_packets[released_before:] == [touch_packet], released_packets[released_before:]

            def drain_touch():
                run_thumb(g, 0x06475E62, 0x0A002FF0, {0x06475E66}, h)

            def touch(x: int, y: int, end_y: int | None = None):
                dispatch_input(touch_down, x, y)
                if end_y is not None:
                    dispatch_input(touch_move, x, end_y)
                dispatch_input(touch_up, x, y if end_y is None else end_y)
                drain_touch()

            # Populate exact Panasonic postboot1 Mode-0 Rear LCD display descriptor (0x07287E56 / 0x0728823E):
            g.wmem(0x0B14BFC0, struct.pack("<III", 0, 0xFFFFFFFF, 0))
            g.wmem(0x0B3742EC, struct.pack("<HH", 1024, 768))
            g.wmem(0x0B352D38, struct.pack("<IIHH", 0xCAFE0000, 2, 1024, 768))
            disp0 = bytearray(0x38)
            struct.pack_into("<ff", disp0, 0x00, 4.0 / 3.0, 4.0 / 3.0)
            struct.pack_into("<ii", disp0, 0x10, 0, 0)
            struct.pack_into("<II", disp0, 0x18, 960, 640)
            struct.pack_into("<II", disp0, 0x20, 720, 480)
            struct.pack_into("<I",  disp0, 0x2C, 0x0B352D38)
            struct.pack_into("<II", disp0, 0x30, 1024, 768)
            g.wmem(0x0B352DE8, bytes(disp0))

            disp1 = bytearray(disp0)
            struct.pack_into("<II", disp1, 0x18, 1024, 768)
            struct.pack_into("<I", disp1, 0x2C, 0x0B352D48)
            g.wmem(0x0B352D48, struct.pack("<IIHH", 0xCAFE0000, 3, 1024, 768))
            g.wmem(0x0B352E20, bytes(disp1))

            def render_display(evf: bool):
                g.wmem(0x0B14BFC0, struct.pack("<I", int(evf)))
                canvas.egl_draw_surf = 3 if evf else 2
                run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h,
                          r0=1, r1=canvas.egl_draw_surf, lr=RET_TRAP)
                assert canvas.snapshot_vg_state() == vg_def_pre

            def assert_inside_lcd_960x640(label: str):
                right_leak = float(np.max(canvas.fb[:, 961:, :3]))
                bottom_leak = float(np.max(canvas.fb[641:, :, :3]))
                assert right_leak == 0.0 and bottom_leak == 0.0, (
                    f"{label}: UI leaked outside 960x640 LCD scanout! right={right_leak} bottom={bottom_leak}"
                )
                chevron_band = float(np.max(canvas.fb[72:610, 850:915, :3]))
                assert chevron_band > 0.1, f"{label}: expected UI content visible near x=850..915 inside 960px LCD!"

            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)

            # 10.0: Verify default LIST.TXT loads [lut17.s5p, v_patch.s5p] (optional plugins commented out!)
            led_d = read_ledger(g, ledger_addr)
            assert led_d["loaded_count"] == 2 and led_d["listed_count"] == 2
            assert led_d["records"][0]["name"] == "lut17.s5p"
            assert led_d["records"][1]["name"] == "v_patch.s5p"

            # 10.1: Verify REAL 05_postboot1.bin Dynamic Menu Rename Hooks (0x073636F2 & 0x073636AC) + Self-Heal!
            def read_utf16(ptr: int) -> str:
                raw = g.rmem(ptr, 64)
                end = 0
                while end + 1 < len(raw) and raw[end:end + 2] != b"\x00\x00":
                    end += 2
                return raw[:end].decode("utf-16le")

            g.wmem(0x0A003400, "StockOther".encode("utf-16le") + b"\x00\x00")
            g.wmem(0x0D171800 + 0x0849 * 4, struct.pack("<I", 0x0A003400))
            for lang_id in (6, 7, 1):
                g.wmem(0x0B1C3D68, bytes([lang_id]))
                _, str_ptr = run_thumb(g, 0x073636F2, 0x0A002FF0, {RET_TRAP}, h, r0=0x084A, lr=RET_TRAP)
                assert read_utf16(str_ptr) == "Luminol"
                chars = []
                for ci in range(len("Luminol") + 1):
                    _, ch = run_thumb(g, 0x073636AC, 0x0A002FF0, {RET_TRAP}, h, r0=0x084A, r1=ci, lr=RET_TRAP)
                    chars.append(ch & 0xFFFF)
                assert chars[-1] == 0 and struct.pack(f"<{len(chars)-1}H", *chars[:-1]).decode("utf-16le") == "Luminol"
            g.wmem(0x0B1C3D68, bytes([1]))
            _, other_ptr = run_thumb(g, 0x073636F2, 0x0A002FF0, {RET_TRAP}, h, r0=0x0849, lr=RET_TRAP)
            assert other_ptr == 0x0A003400 and read_utf16(other_ptr) == "StockOther"

            # Async 05_postboot1 DMA overwrite self-heal (8 poll ticks @ 0x06642F5C)
            g.wmem(0x073636F2, stock_osdstr_bytes)
            g.wmem(0x073636AC, stock_osdchr_bytes)
            for _ in range(8):
                run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            assert g.rmem(0x073636F2, 4) != stock_osdstr_bytes and g.rmem(0x073636AC, 4) != stock_osdchr_bytes
            _, healed_ptr = run_thumb(g, 0x073636F2, 0x0A002FF0, {RET_TRAP}, h, r0=0x084A, lr=RET_TRAP)
            assert read_utf16(healed_ptr) == "Luminol"

            assert g.rmem(touch_msg_call, 4) != stock_touch_bytes, "Rear touch hook was not installed"
            for event in (touch_down, touch_move, touch_up):
                dispatch_input(event)
            assert delivered_events == [touch_down, touch_move, touch_up], delivered_events
            delivered_events.clear()

            # 10.2: Open Luminol -> default S5_SUBPAGE 6-row root ("Luminol" Power Save Mode list) inside 960x640!
            run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            ust = read_ui_state(g, ui_state_addr)
            assert ust["visible"] == 1 and ust["open_count"] == 1 and c["orig_online_manual"] == 0
            before_touch = ust["key_events"]
            for event in (touch_down, touch_move, touch_up):
                dispatch_input(event)
            assert delivered_events == [], f"Touch passed to the stock menu: {delivered_events}"
            assert read_ui_state(g, ui_state_addr)["key_events"] == before_touch
            delivered_events.clear()
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_def_pre
            assert len(canvas.paints) == 2 and len(canvas.images) == 0 and len(canvas.fdl_paths) == 0 and canvas.fdl_draws > 0
            assert_inside_lcd_960x640("default_root")
            canvas.save_png(out_png_dir / "s5_subpage_root.png", crop=(960, 640))

            def def_gate(b0: int, b1: int = 0):
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, 4, b0)
                struct.pack_into("<I", pkt, 20, b1)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 1

            # Phantom SET guard check + release tick
            def_gate(0x10); def_gate(0x00)

            # On EVF the fifth row (index 4, 98px step from y=89) extends to y=579 and leaves room for the return button.
            def_gate(0x04)  # Wrap to the fifth row (System Setup).
            render_display(True)
            assert canvas.fb[555, 45, 0] > 0.8 and canvas.fb[582, 45, 0] < 0.2
            canvas.save_png(out_png_dir / "evf_subpage.png")
            def_gate(0x08)  # Back to Real-Time LUT.
            def_gate(0x40)
            render_display(True)
            assert canvas.fb[188, 425, 0] > 0.5  # Tooltip top border, 2px below row 1.
            canvas.save_png(out_png_dir / "evf_subpage_help.png")
            def_gate(0x40)
            render_display(False)
            assert_inside_lcd_960x640("after_evf")

            # Drill into row 0 ("Real-Time LUT") -> render 6-row single-page LUT sub-page!
            def_gate(0x10)
            paints_f1, imgs_f1 = len(canvas.paints), len(canvas.images)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_def_pre
            assert len(canvas.paints) == paints_f1 and len(canvas.images) == imgs_f1 and len(canvas.fdl_paths) == 0, "GPU handle leak!"
            assert_inside_lcd_960x640("default_lut17")
            canvas.save_png(out_png_dir / "lut17_ui.png", crop=(960, 640))

            # Press DISP (0x40) on row 0 ("LUT Enable") -> authentic DISP. Feature Detail popup!
            def_gate(0x40)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_def_pre
            assert_inside_lcd_960x640("s5_disp_help")
            canvas.save_png(out_png_dir / "s5_disp_help.png", crop=(960, 640))
            def_gate(0x40)  # Toggle DISP. popup off cleanly

            # Press SET on row 0 ("LUT Enable" TOGGLE) -> opens authentic Right-Side Option Drawer!
            def_gate(0x10)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_def_pre
            assert_inside_lcd_960x640("lut17_drawer")
            canvas.save_png(out_png_dir / "lut17_drawer.png", crop=(960, 640))
            # Cancel the toggle drawer, navigate to LUT Strength using both physical dials,
            # then open its numeric drawer explicitly.
            def_gate(0x01)
            def_gate(0, 0x01)  # Front dial clockwise: LUT Select.
            def_gate(0, 0x08)  # Rear dial clockwise: LUT Strength.
            def_gate(0x10)
            create_path = h[0x072A09B6]
            drawer_text: set[str] = set()

            def record_drawer_text(gdb: GDB):
                raw = gdb.rmem(gdb.rreg(1), 128).split(b"\0", 1)[0]
                drawer_text.add(raw.decode("utf-8"))
                create_path(gdb)

            h[0x072A09B6] = record_drawer_text
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert "100 %" in drawer_text, drawer_text
            drawer_text.clear()
            for _ in range(6):
                def_gate(0x08)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert "70 %" in drawer_text, drawer_text
            # Verify all 3 physical dials: CW increases (+5%) and CCW decreases (-5%)!
            drawer_text.clear()
            def_gate(0, 0x01)        # Front dial CW -> 75 %
            def_gate(0, 0x08)        # Rear top dial CW -> 80 %
            def_gate(0x08000000)     # Control dial CW -> 85 %
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert "85 %" in drawer_text, drawer_text
            drawer_text.clear()
            def_gate(0x04000000)     # Control dial CCW -> 80 %
            def_gate(0, 0x02)        # Front dial CCW -> 75 %
            def_gate(0, 0x04)        # Rear top dial CCW -> 70 %
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert "70 %" in drawer_text, drawer_text
            h[0x072A09B6] = create_path
            assert canvas.snapshot_vg_state() == vg_def_pre
            assert_inside_lcd_960x640("lut17_int_drawer")
            canvas.save_png(out_png_dir / "lut17_int_drawer.png", crop=(960, 640))
            # Cancel INT drawer (LEFT), pop to Root (LEFT), DOWN -> row 1 ("Video Unlock"), enter!
            def_gate(0x01); def_gate(0x01); def_gate(0x08); def_gate(0x10)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_def_pre
            assert_inside_lcd_960x640("default_vpatch")
            canvas.save_png(out_png_dir / "vpatch_ui.png", crop=(960, 640))

            # Pop to Root (LEFT) -> DOWN x3 -> row 4 ("System Setup") -> enter & verify 4-locale rendering!
            def_gate(0x01); def_gate(0x08); def_gate(0x08); def_gate(0x08); def_gate(0x10)
            text_draws: dict[str, tuple[int, int]] = {}
            create_path = h[0x072A09B6]

            def record_text(gdb: GDB):
                w, h_px = gdb.rmem(gdb.rreg(0), 2)
                label = gdb.rmem(gdb.rreg(1), 128).split(b"\0", 1)[0].decode("utf-8")
                text_draws[label] = (w, h_px)
                create_path(gdb)

            h[0x072A09B6] = record_text
            osd_ready = g.rmem(0x0B1C3D6C, 4)
            g.wmem(0x0B1C3D6C, struct.pack("<I", 1))
            for lang_id, locale, label, value in (
                (1, "en", "UI Style", "S5 Sub-Page"),
                (6, "zh_cn", "界面风格", "S5 原生子页"),
                (7, "zh_tw", "UI Style", "S5 Sub-Page"),
                (0, "ja", "UI Style", "S5 Sub-Page"),
            ):
                g.wmem(0x0B1C3D68, bytes([lang_id]))
                text_draws.clear()
                run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                assert text_draws.get(label) == text_draws.get(value) == (48, 48), (locale, text_draws)
                assert_inside_lcd_960x640(f"locale_{locale}")
                def_gate(0x40)
                text_draws.clear()
                run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
                assert not any(s.endswith("...") for s in text_draws), (locale, text_draws)
                assert_inside_lcd_960x640(f"locale_help_{locale}")
                def_gate(0x40)

            g.wmem(0x0B1C3D68, b"\x01")
            def_gate(0x10)  # Open UI Style drawer in EVF 1024x768
            render_display(True)
            canvas.save_png(out_png_dir / "evf_option_drawer.png")
            render_display(False)
            def_gate(0x01)  # Cancel drawer
            h[0x072A09B6] = create_path
            g.wmem(0x0B1C3D6C, osd_ready)

            # Pop to Root (LEFT) -> UP x2 -> row 2 ("Plugin List") -> enter -> SET (lut17.s5p detail dialog)!
            def_gate(0x01); def_gate(0x04); def_gate(0x04); def_gate(0x10)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_def_pre
            assert_inside_lcd_960x640("default_global")

            def_gate(0x10)
            assert read_ui_state(g, ui_state_addr)["dialog_open"] == 1
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg_def_pre
            canvas.save_png(out_png_dir / "s5_modal_dialog.png", crop=(960, 640))
            touch(480, 377)  # Tap the rendered OK button.
            assert read_ui_state(g, ui_state_addr)["dialog_open"] == 0
            assert c["orig_phys_disp"] == 0, f"Physical keys leaked to stock! leaked={c['orig_phys_disp']}"

            # LVF press and release must reach the original poll gate and all stock dispatchers.
            before_lvf = read_ui_state(g, ui_state_addr)
            orig_phys, orig_phys_disp = c["orig_phys"], c["orig_phys_disp"]
            lvf_pkt = 0x0A003560
            for offset in (4, 12):
                pkt = bytearray(0x58)
                struct.pack_into("<I", pkt, offset, 0x4000)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                _, rv = run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
                assert rv == 0
                g.wmem(lvf_pkt, bytes(pkt))
                for dispatch in (0x0663EB5A, 0x0663E87E, 0x0663FE34, 0x0663E3A6):
                    run_thumb(g, dispatch, 0x0A002FF0, {RET_TRAP}, h, r0=lvf_pkt, lr=RET_TRAP)
            assert c["orig_phys"] == orig_phys + 2 and c["orig_phys_disp"] == orig_phys_disp + 8
            after_lvf = read_ui_state(g, ui_state_addr)
            for field in ("visible", "nav_depth", "key_events"):
                assert after_lvf[field] == before_lvf[field], field

            # Pop back: Plugin List -> Root (LEFT) -> Close menu (Q/0x2000) -> flushes S5_UI.LOG
            dispatch_input(touch_down)  # Start a contact on the overlay and keep it held during exit.
            def_gate(0x01); def_gate(0x2000)
            for event in (touch_move, touch_up):
                dispatch_input(event)
            assert delivered_events == [], delivered_events
            for event in (touch_down, touch_move, touch_up):
                dispatch_input(event)
            assert delivered_events == [touch_down, touch_move, touch_up], delivered_events
            assert "A:\\S5_UI.LOG" in sd_default and b"=== S5_UI_DIAG ===" in sd_default["A:\\S5_UI.LOG"]
            assert b"qw=1024 qh_ok=1 qh=768 used=960x640" in sd_default["A:\\S5_UI.LOG"]
            assert b"vp=960x640" in sd_default["A:\\S5_UI.LOG"]

            # Exercise touch through the rendered hit regions in every theme.
            delivered_events.clear()
            h[0x072A09B6] = record_text

            def touch_frame():
                text_draws.clear()
                run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)

            run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            touch_frame()
            # Authentic S5D touch: DOWN highlights Row 1 without entering, MOVE slides amber highlight
            # to Row 0, and UP enters Row 0 ("Real-Time LUT").
            dispatch_input(touch_down, 180, 200)
            drain_touch()
            touch_frame()
            assert "Luminol" in text_draws and "LUT强度" not in text_draws, text_draws
            assert canvas.fb[200, 40, 0] > 0.8 and canvas.fb[200, 40, 1] > 0.5, "Row 1 should highlight on DOWN"
            dispatch_input(touch_move, 180, 120)
            drain_touch()
            touch_frame()
            assert "Luminol" in text_draws and "LUT强度" not in text_draws, text_draws
            assert canvas.fb[120, 40, 0] > 0.8 and canvas.fb[200, 40, 0] < 0.2, "Highlight should follow drag to Row 0"
            dispatch_input(touch_up, 180, 120)
            drain_touch()
            touch_frame()
            assert "LUT强度" in text_draws, text_draws
            # Drag off row before UP cancels activation cleanly.
            dispatch_input(touch_down, 180, 280)
            drain_touch()
            dispatch_input(touch_move, 180, 30)
            dispatch_input(touch_up, 180, 30)
            drain_touch()
            touch_frame()
            assert "OK" not in text_draws, text_draws
            touch(180, 280)  # Open the numeric drawer.
            touch_frame()
            assert "100" in text_draws and "%" in text_draws, text_draws
            dispatch_input(touch_down, 777, 250)
            dispatch_input(touch_move, 777, 370)
            drain_touch()
            touch_frame()
            assert "50" in text_draws, text_draws
            dispatch_input(touch_up, 777, 370)
            drain_touch()
            touch_frame()
            touch(777, 370)  # Official Panasonic tap-bar-at-current-value to confirm & close!
            touch_frame()
            assert any("50" in s and "%" in s for s in text_draws), text_draws
            touch(42, 605)
            touch_frame()
            touch(180, 430)  # System Setup (row 4).
            touch_frame()
            # When EVF/LVF is active (0x0B14BFC0 == 1 or EVF 1024x768 viewport), rear-LCD touch MUST be ignored!
            g.wmem(0x0B14BFC0, struct.pack("<I", 1))
            touch(180, 120)
            touch_frame()
            assert "S5 Sub-Page" in text_draws and "Minimal" not in text_draws, text_draws
            g.wmem(0x0B14BFC0, struct.pack("<I", 0))
            render_display(True)  # EVF 1024x768 viewport with disp_idx==0
            touch(180, 120)
            render_display(False)
            touch_frame()
            assert "S5 Sub-Page" in text_draws and "Minimal" not in text_draws, text_draws
            touch(180, 120)  # UI Style.
            touch_frame()
            touch(780, 200)  # Minimal (row 1).
            touch_frame()
            assert "Luminol" in text_draws and text_draws.get("<") == (26, 26), text_draws
            touch(28, 28)  # Back to the rail.
            touch_frame()
            touch(28, 28)  # Leave Luminol.
            assert read_ui_state(g, ui_state_addr)["visible"] == 0
            assert delivered_events == [], delivered_events

        print(
            "[PASS] QEMU Test 10 (Default Shipped [lut17.s5p, v_patch.s5p] + 05_postboot1 Rename/Self-Heal + "
            "960x640 LCD Scanout + Touch + Right Drawer + Modal Dialog + OpenVG Invariance): 20_osdover=0B diff, 0 GPU leaks!"
        )

        # Test 11: Unified Key-Value User Data Service (lut17.s5p + v_patch.s5p) + A/B Power-Loss Recovery + Strategy A Prune!
        sd_11 = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\nv_patch.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }

        def press_phys(g, h, keys):
            for b0 in keys:
                pkt = bytearray(0x58); struct.pack_into("<I", pkt, 4, b0)
                g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
                run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)

        # 11A: Fresh Boot #1 -> enter LUT -> open toggle drawer -> UP (开启) -> SET -> LEFT -> Q -> Slot A (gen=1), then toggle back -> Slot B (gen=2)
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t11a") as qb:
            g, h, _, _ = init_box(qb, sd_11)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led11 = read_ledger(g, ledger_addr)
            assert led11["loaded_count"] == 2

            # Open UI, release guard, enter LUT (SET), open toggle drawer (SET), UP -> 开启, SET confirm, LEFT -> Root, Q -> flush Slot A (gen=1)
            run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_phys(g, h, (0x00, 0x10, 0x10, 0x04, 0x10, 0x01, 0x2000))
            kv11_a = read_kv_state(g, kv_state_addr)
            assert kv11_a["magic"] == 0x5453564B and kv11_a["generation"] == 1 and kv11_a["active_slot"] == 1
            assert "A:\\S5_UD_A.BIN" in sd_11 and b"lut17" in sd_11["A:\\S5_UD_A.BIN"]

            # Re-open UI, enter LUT (SET), open toggle drawer (SET), DOWN -> 关闭, SET confirm, LEFT -> Root, Q -> flush Slot B (gen=2)
            run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            press_phys(g, h, (0x00, 0x10, 0x10, 0x08, 0x10, 0x01, 0x2000))
            kv11_b = read_kv_state(g, kv_state_addr)
            assert kv11_b["generation"] == 2 and kv11_b["active_slot"] == 2 and "A:\\S5_UD_B.BIN" in sd_11

        # 11B: Cold Reboot #2 -> loads both A/B slots cleanly, picks newer Slot B (gen=2)
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t11b") as qb:
            g, h, _, _ = init_box(qb, sd_11)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            kv11b = read_kv_state(g, kv_state_addr)
            ust11b = read_ui_state(g, ui_state_addr)
            assert kv11b["load_ok_slots"] == 3 and kv11b["generation"] == 2 and kv11b["active_slot"] == 2
            assert ust11b["cfg_status"] == 1 and ust11b["cfg_loaded_records"] >= 1

        # 11C: Power-Loss Recovery -> corrupt newer Slot B (gen=2) by 1 bit -> MUST fall back to Slot A (gen=1)!
        bad_slot_b = bytearray(sd_11["A:\\S5_UD_B.BIN"])
        bad_slot_b[24] ^= 0x01
        sd_11["A:\\S5_UD_B.BIN"] = bytes(bad_slot_b)
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t11c") as qb:
            g, h, _, _ = init_box(qb, sd_11)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            kv11c = read_kv_state(g, kv_state_addr)
            assert kv11c["load_ok_slots"] == 1 and kv11c["generation"] == 1 and kv11c["active_slot"] == 1

        # 11D: Strategy A Listed-But-Corrupt Retention -> corrupt lut17.s5p 1 bit while still listed -> data RETAINED!
        sd_11["A:\\MODS\\lut17.s5p"] = bytes(bad_lut17)
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t11d") as qb:
            g, h, _, _ = init_box(qb, sd_11)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            led11d = read_ledger(g, ledger_addr)
            kv11d = read_kv_state(g, kv_state_addr)
            assert led11d["failed_count"] == 1 and kv11d["pruned_mods"] == 0
            assert b"lut17" in sd_11["A:\\S5_UD_A.BIN"]

        # 11E: Strategy A Prune -> remove lut17.s5p from LIST.TXT -> ENTIRE lut17 namespace purged from RAM & BOTH A/B slots!
        sd_11["A:\\MODS\\LIST.TXT"] = b"v_patch.s5p\n"
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t11e") as qb:
            g, h, _, _ = init_box(qb, sd_11)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            kv11e = read_kv_state(g, kv_state_addr)
            assert kv11e["pruned_mods"] == 1 and kv11e["pruned_entries"] >= 1, f"11E prune failed: {kv11e}"
            assert b"lut17" not in sd_11["A:\\S5_UD_A.BIN"], "11E stale lut17 leaked in Slot A!"
            assert b"lut17" not in sd_11["A:\\S5_UD_B.BIN"], "11E stale lut17 leaked in Slot B!"

        print(
            "[PASS] QEMU Test 11 (KV User Data Service + lut17/v_patch): "
            "A/B sync save/restore, 1-bit Slot-B fallback, Strategy-A dual-slot prune & listed-corrupt retention!"
        )

        # Test 12: Sleep/Wake EGL Context Teardown + Non-Sleep Multi-Context / Wrong-API Guard + Stale-Handle Zero-Tolerance + VG Error Capture -> A:\S5_UI.LOG!
        sd_12 = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\nv_patch.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        vg12 = OpenVGCanvas(960, 640)
        vg12.strict_handles = True  # ANY stale handle passed to vgSetPaint / vgSetParameter / vgDrawSubImageDMP -> immediate AssertionError!
        vg12_pre = vg12.snapshot_vg_state()
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t12_sleep") as qb:
            g, h, _, canvas = init_box(qb, sd_12, vg12)
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)

            # 12A: Open Luminol & render pre-sleep frame cleanly
            run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg12_pre
            u12 = read_ui_state(g, ui_state_addr)
            assert u12["gpu_ready"] == 1 and u12["gpu_reinit_cnt"] == 1 and u12["vg_err_cnt"] == 0
            assert u12["gpu_ctx"] == 0xCAFE0001 and u12["render_count"] == 1

            # 12B: Non-sleep secondary context destroy (0xCAFE0002 != main 0xCAFE0001) -> MUST NOT wipe main handles!
            run_thumb(g, 0x064C33EE, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=0xCAFE0002, lr=RET_TRAP)
            u12 = read_ui_state(g, ui_state_addr)
            assert u12["egl_destroy_ctx_cnt"] == 1 and u12["gpu_ready"] == 1 and u12["gpu_reinit_cnt"] == 1

            # 12C: Non-sleep wrong-API swap (EGL_OPENGL_ES_API=0x30A0) -> MUST skip cleanly without touching VG!
            canvas.egl_api = 0x30A0
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            canvas.egl_api = 0x30A1
            u12 = read_ui_state(g, ui_state_addr)
            assert u12["render_skip_cnt"] == 1 and u12["render_count"] == 1 and u12["vg_err_cnt"] == 0

            # 12D: Camera Sleep -> eglDestroyContext(main) + eglTerminate(dpy) + full DMP handle wipe + wake at SAME ctx addr 0xCAFE0001!
            run_thumb(g, 0x064C33EE, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=0xCAFE0001, lr=RET_TRAP)
            run_thumb(g, 0x064C111C, 0x0A002FF0, {RET_TRAP}, h, r0=1, lr=RET_TRAP)
            canvas.simulate_context_wipe(new_ctx=0xCAFE0001)  # SAME ctx address reused after wake!
            u12 = read_ui_state(g, ui_state_addr)
            assert u12["gpu_ready"] == 0 and u12["visible"] == 0 and u12["egl_terminate_cnt"] == 1

            # Re-open Luminol after wake -> MUST recreate fresh paints+img (0 stale handles!), non-black render!
            run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg12_pre
            u12 = read_ui_state(g, ui_state_addr)
            assert u12["gpu_ready"] == 1 and u12["gpu_reinit_cnt"] == 2 and u12["vg_err_cnt"] == 0
            assert u12["render_count"] == 2
            non_black_px = int(np.sum(np.max(canvas.fb[:, :, :3], axis=2) > 0.1))
            assert non_black_px > 10000, f"Post-sleep render looks black! non_black_px={non_black_px}"

            # 12E: Inject OpenVG error (0x1002 VG_OUT_OF_MEMORY_ERROR) -> MUST be captured & flushed to A:\S5_UI.LOG!
            canvas.vg_err = 0x1002
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=2, lr=RET_TRAP)
            u12 = read_ui_state(g, ui_state_addr)
            assert u12["vg_err_cnt"] == 1 and u12["last_vg_err"] == 0x1002 and u12["last_vg_stage"] == 1

            # Close menu -> flushes A:\S5_UI.LOG cleanly with full EGL/VG telemetry & event ring!
            pkt = bytearray(0x58); struct.pack_into("<I", pkt, 4, 0x2000)
            g.wmem(0x0A002FF0 + 0x48, bytes(pkt))
            run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            ui_log = sd_12.get("A:\\S5_UI.LOG", b"").decode("ascii", errors="replace")
            assert "=== S5_UI_DIAG ===" in ui_log and "reinit=2" in ui_log and "etrm=1" in ui_log
            assert "VGER" in ui_log and "ETRM" in ui_log and "GINI" in ui_log and "SKIP" in ui_log

        print(
            "[PASS] QEMU Test 12 (Sleep/Wake EGL Teardown + Same-Addr Ctx Reuse + Wrong-API Skip + Strict Handle Safety + S5_UI.LOG Error Capture): "
            f"reinit=2, non_black_px={non_black_px}, VGER/ETRM/GINI/SKIP logged!"
        )

        # Test 13: Real DC-S5 V2.9 Hardware Fidelity Suite (calibrated directly from real hardware S5_UI.LOG & NEON.LOG!)
        hw_1024_png = DEVKIT_ROOT / "out" / "ui_hw_1024x768.png"
        sd_13_hw: dict[str, bytes] = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\nneontst.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\neontst.s5p": neontst_bytes,
        }

        vg13 = OpenVGCanvas(1024, 768)
        vg13.strict_handles = True
        vg13.egl_ctx = 0x0D77CA40
        vg13.egl_draw_surf = 0x0D758200
        vg13.matrices[0x1400] = [
            u32_to_f32(0x402AAAAB), 0.0, 0.0,
            0.0, u32_to_f32(0xC02AAAAB), 0.0,
            u32_to_f32(0x412AAAAB), u32_to_f32(0x4392AAAA), 1.0,
        ]
        vg13_pre = vg13.snapshot_vg_state()
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t13_hw") as qb:
            g, h, c, canvas = init_box(qb, sd_13_hw, vg13)

            # 13A: Verify MMU Low-VA <-> High-VA physical aliasing & 07_postboot3 true Low-VA link domain!
            assert g.rmem(0x077537A2, 4) == stock_pb3_bytes, "07_postboot3 not mapped at Low-VA 0x077537A2!"
            assert g.rmem(0x877537A2, 4) == stock_pb3_bytes, "High-VA 0x877537A2 does not mirror Low-VA!"
            pb3_lit = struct.unpack("<I", g.rmem(0x07753918, 4))[0]
            assert pb3_lit == 0x079A3D18, f"Unexpected 07_postboot3 literal pool @ 0x07753918: 0x{pb3_lit:08X}"
            g.wmem(0x0E000100, b"S5MMUALI")
            assert g.rmem(0x8E000100, 8) == b"S5MMUALI", "MMU 0x80000000 alias does not mirror 0x00000000 PA!"
            g.bp(0x077537A6)
            run_thumb(g, 0x077537A2, 0x0A002FF0, {0x077537A6}, h, r0=1, r1=0x0E000000)
            g.unbp(0x077537A6)
            assert c["pb3_get_desc_low"] == 1 and c["pb3_get_desc_high"] == 0

            # Boot DevKit Core + [lut17, neontst]
            g.wmem(0x0A003000, struct.pack("<II", 3, 1))
            run_thumb(g, 0x064759C6, 0x0A002FF0, {0x064759CA}, h, r0=0x0A003000)
            assert c["fs_seek"] >= 1, "FS_SEEK(fd,0,1) should be invoked on S5_DK.LOG write!"

            # 13B: Render real 1024x768 OSD frame with authentic non-identity Panasonic mat_p & handles!
            run_thumb(g, 0x0685942A, 0x0A002FF0, {0x0685942E}, h, r0=0, r1=1)
            run_thumb(g, 0x064C3CDA, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=0x0D758200, lr=RET_TRAP)
            assert canvas.snapshot_vg_state() == vg13_pre, "Real Panasonic mat_p or VG state leaked on 1024x768!"
            non_black_1024 = int(np.sum(np.max(canvas.fb[:, :, :3], axis=2) > 0.1))
            assert non_black_1024 > 15000, f"1024x768 render too dark/shifted: non_black={non_black_1024}"
            canvas.save_png(hw_1024_png)

            # 13C: Run neontst.s5p 15/15 NEON hardware suite using native enable_normal_mmu CPACR/FPEXC + dly_tsk!
            # Default S5_SUBPAGE starts at L1 root (0=LUT, 1=NEON Test):
            press_phys(g, h, (0x00, 0x08, 0x10, 0x10))
            neon_log = sd_13_hw.get("A:\\NEON.LOG", b"").decode("utf-8", errors="replace")
            assert "PASS=15/15 FAIL=0" in neon_log, f"13C NEON failed in authentic QEMU:\n{neon_log}"
            assert c["dly_tsk"] >= 16 and c["dly_ms"] >= 170, f"13C dly_tsk not exercised: {c}"
            neon_hw_tag = f"15/15 PASS (dly_tsk={c['dly_tsk']}, fs_seek={c['fs_seek']})"

            # 13D: Verify ISP lv_lut_apply (0x066AE6BC) 0xBEEF/1 guard accepts valid buffer!
            g.wmem(0x0E001000, struct.pack("<HH", 0xBEEF, 1))
            g.wmem(0x08A9D47C + 4, struct.pack("<I", 0x0E001000))
            run_thumb(g, 0x066AE6BC, 0x0A002FF0, {RET_TRAP}, h, r0=1, r1=1, r2=1, lr=RET_TRAP)
            assert c["lv_lut_apply"] == 1

        print(
            "[PASS] QEMU Test 13 (Real DC-S5 Hardware Fidelity: Low-VA<->High-VA MMU Alias + 1024x768 Native Panasonic mat_p "
            f"+ NEON/VFPv4-D32 + FS_SEEK + lv_lut_apply 0xBEEF): px={non_black_1024}, NEON={neon_hw_tag}!"
        )

        # Test 14: Warm-Reboot (dram_sleep Self-Refresh, Battery Inserted) Automatic Core & Plugin Reload!
        sd_14: dict[str, bytes] = {
            "A:\\S5_DK.BIN": mod_bytes,
            "A:\\MODS\\LIST.TXT": b"lut17.s5p\nv_patch.s5p\n",
            "A:\\MODS\\lut17.s5p": lut17_bytes,
            "A:\\MODS\\v_patch.s5p": vpatch_bytes,
        }
        with QemuBox(args.qemu, "3G", QEMU_LOADS, td_path / "t14_warm") as qb:
            g, h, c, _ = init_box(qb, sd_14)

            # Boot #1: Stage-1 loads S5_DK.BIN + [lut17, v_patch] via phys key poll (0x06642F5C)
            assert struct.unpack("<H", g.rmem(0x068261B6, 2))[0] == 0x4628
            assert struct.unpack("<I", g.rmem(0x067E7074, 4))[0] == 0x03FA
            for va, exp_b in stock_vpatch_sites.items():
                assert g.rmem(va, 4) == exp_b
            run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            assert g.rmem(0x070FC000 + 12, 1) == b"\x01", "Boot #1 failed to set env->loaded=1"
            assert g.rmem(0x0644F9BE, 4) != stock_power_off_bytes, "0x0644F9BE power-off hook not installed!"
            assert struct.unpack("<H", g.rmem(0x068261B6, 2))[0] == 0x4628
            for va, exp_b in stock_vpatch_hook_sites.items():
                assert g.rmem(va, 4) != exp_b, f"Fused v_patch hook @ 0x{va:08X} not active on Boot #1!"
            for va, exp_b in stock_vpatch_zerohook_sites.items():
                assert g.rmem(va, 4) == exp_b, f"0x{va:08X} must remain zero-hook on Boot #1!"
            assert struct.unpack("<I", g.rmem(0x067E7074, 4))[0] == 0x03FC
            assert b"VPAT anc=11/11 hk=6/6 fmt=13/13" in sd_14.get("A:\\VPAT.LOG", b"")
            log1 = sd_14.get("A:\\S5_DK.LOG", b"").decode("ascii", errors="replace")
            assert "bt=00000001 po=1" in log1, f"Boot #1 S5_DK.LOG missing bt/po: {log1!r}"
            led14a = read_ledger(g, ledger_addr)
            assert led14a["records"][0]["name"] == "lut17.s5p" and led14a["records"][1]["name"] == "v_patch.s5p"

            # Power Switch OFF -> camera invokes 0x0644F9BE (v_patch restores 6 hooks + 0x067E6DD8, then core restores hooks!)
            run_thumb(g, 0x0644F9BE, 0x0A002FF0, {RET_TRAP}, h, lr=RET_TRAP)
            assert c["power_off_dram_sleep"] == 1, "Stock 0x0644F9BE body did not run after teardown!"
            assert g.rmem(0x070FC000 + 12, 1) == b"\x00", "env->loaded was NOT cleared on power-off!"
            assert struct.unpack("<H", g.rmem(0x068261B6, 2))[0] == 0x4628
            assert struct.unpack("<I", g.rmem(0x067E7074, 4))[0] == 0x03FA
            assert g.rmem(0x0644F9BE, 4) == stock_power_off_bytes
            assert g.rmem(0x06642F5C, 4) == stock_phys_gate_bl
            assert g.rmem(0x064C111C, 4) == stock_egl_term_bytes
            assert g.rmem(0x064C33EE, 4) == stock_egl_dctx_bytes
            assert g.rmem(0x064C3CDA, 4) == stock_egl_bytes
            assert g.rmem(0x0685942A, 4) == stock_om_bytes
            assert g.rmem(0x073636F2, 4) == stock_osdstr_bytes
            assert g.rmem(0x073636AC, 4) == stock_osdchr_bytes
            assert g.rmem(touch_msg_call, 4) == stock_touch_bytes
            for va, exp_b in {**stock_lut17_sites, **stock_vpatch_sites}.items():
                assert g.rmem(va, 4) == exp_b, f"power_off failed to restore 0x{va:08X}!"

            # Update SD card while camera is in dram_sleep (NO DRAM wipe! Battery stays inserted!)
            sd_14["A:\\MODS\\LIST.TXT"] = b"v_patch.s5p\nlut17.s5p\n"

            # Power Switch ON -> Stage-1 MUST automatically reload S5_DK.BIN + UPDATED plugins ([v_patch, lut17])!
            run_thumb(g, 0x06642F5C, 0x0A002FF0, {0x06642F60}, h)
            assert g.rmem(0x070FC000 + 12, 1) == b"\x01", "Warm-boot reload did not complete!"
            assert g.rmem(0x0644F9BE, 4) != stock_power_off_bytes, "0x0644F9BE hook not re-installed on warm boot!"
            bg_magic, bg_fails, bg_boots, _ = struct.unpack("<4I", g.rmem(0x07202000, 16))
            assert bg_magic == 0x47423553 and bg_fails == 0 and bg_boots == 2, f"Unexpected BootGuard: {(bg_magic, bg_fails, bg_boots)}"
            log2 = sd_14.get("A:\\S5_DK.LOG", b"").decode("ascii", errors="replace")
            assert "bt=00000002 po=1" in log2, f"Warm-boot S5_DK.LOG not refreshed: {log2!r}"
            led14b = read_ledger(g, ledger_addr)
            assert led14b["records"][0]["name"] == "v_patch.s5p" and led14b["records"][1]["name"] == "lut17.s5p"

        print(
            "[PASS] QEMU Test 14 (Warm-Reboot / dram_sleep Automatic Plugin & Core Reload Without Pulling Battery): "
            "0x0644F9BE clean teardown -> env->loaded=0 -> DRAM retained -> Boot #2 auto-reloaded [v_patch, lut17] (bt=2, po=1)!"
        )

    total_dt = round(time.perf_counter() - t_all, 2)
    report = {
        "status": "PASS",
        "abi_version": 3,
        "plugin_abi_major": 2,
        "hook_chaining_supported": True,
        "plugin_loading_policy": "explicit_list_txt_only",
        "kv_storage_policy": "ab_pingpong_sync_strategy_a_prune",
        "partitions_0byte_diff": "47/48 (ONLY [3]program modified; 20_osdover & 05_postboot1 0-byte diff!)",
        "ui_entry": "Setup -> Others -> Online Manual (0x01CA @ 0x0685942A), dynamically renamed via 0x073636F2/0x073636AC to Luminol",
        "elapsed_sec": total_dt,
        "firmware": str(args.firmware),
        "mod_bin": str(args.mod_bin),
        "tests_passed": 14,
        "tests_total": 14,
        "ui_renders": [
            str(DEVKIT_ROOT / "out" / "ui_frame1_full_page1.png"),
            str(DEVKIT_ROOT / "out" / "ui_frame2_subpage_toast.png"),
            str(DEVKIT_ROOT / "out" / "ui_frame3_fusion_page2.png"),
            str(hw_1024_png),
        ],
        "test9_in_camera_gate": t9_res,
    }
    out_rep = DEVKIT_ROOT / "out" / "qemu_verification_report.json"
    out_rep.parent.mkdir(parents=True, exist_ok=True)
    out_rep.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"\n[PASS] ALL 14/14 DEVKIT + UI + KV + SLEEP/EGL + REAL-HW-FIDELITY + WARM-REBOOT QEMU 11.1.0 SCENARIOS PASSED in {total_dt}s -> {out_rep}")


if __name__ == "__main__":
    main()
