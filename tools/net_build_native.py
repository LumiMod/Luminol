#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""免 WSL 的 NET 重打包：用 MSYS2 squashfs-tools 在 Windows 上生成 S5___V29_DEVKIT_NET.bin。

与 tools/build_net_firmware.py 等效，但把「Linux 里 unsquashfs/mksquashfs」换成
build/msys_tools 下的 Windows 原生二进制，并用 mksquashfs 的 pseudo 定义
（m/C/B/S/I 等）补回 NTFS 上无法承载的元数据：
  - 40 个字符设备 + 4 个块设备（/dev/*）
  - 全部符号链接的属主与权限
  - 每个条目的 mode / uid / gid（-all-root 统一 uid/gid=0）

用法（控制台功能块 03 的 full-net 第 2 步就是这条命令）：
  python tools/net_build_native.py --base out/S5___V29_DEVKIT_BASE.bin --out out/S5___V29_DEVKIT_NET.bin
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import build_net_firmware as bnf  # noqa: E402
from build_devkit import NODE, find_default_arm_bin  # noqa: E402

MSYS_BIN = ROOT / "build" / "msys_tools" / "usr" / "bin"
UNSQ = MSYS_BIN / "unsquashfs.exe"
MKSQ = MSYS_BIN / "mksquashfs.exe"
ROOTFS1_EXACT_SIZE = bnf.ROOTFS1_EXACT_SIZE

LIST_RE = re.compile(r"^(?P<pre>.+?)\s+(?P<date>\d{4}-\d\d-\d\d \d\d:\d\d)\s+(?P<path>.+)$")


def mode_octal(sym: str) -> int:
    """'drwxr-sr-x' -> 0o2755"""
    perms = sym[1:10]
    mode = 0
    for i, ch in enumerate(perms):
        cls, pos = divmod(i, 3)
        base = 1 << (6 - 3 * cls)
        if ch == "r":
            mode |= 4 * base
        elif ch == "w":
            mode |= 2 * base
        elif ch == "x":
            mode |= 1 * base
        elif ch in "sS":
            mode |= base
            mode |= 0o4000 if cls == 0 else 0o2000
        elif ch in "tT":
            mode |= base
            mode |= 0o1000
    return mode


@dataclass
class Entry:
    path: str          # 相对 src 根，形如 /dev/icc2
    kind: str          # d f l c b p s
    mode: int
    target: str = ""   # 符号链接目标
    majmin: str = ""   # 设备号 "5 1"


def parse_listing(text: str) -> list[Entry]:
    """不依赖 -ll 的属主列（原厂镜像里有带空格的组名，比如 ENTERPRISE ... BETA）。"""
    out: list[Entry] = []
    for line in text.splitlines():
        m = LIST_RE.match(line.strip())
        if not m:
            continue
        pre = m.group("pre").split()
        perm = pre[0]
        if len(perm) != 10 or perm[0] not in "-dlcbps":
            continue
        raw_path = m.group("path")
        target = ""
        if perm[0] == "l" and " -> " in raw_path:
            raw_path, target = raw_path.split(" -> ", 1)
        if raw_path == "squashfs-root":
            rel = "/"
        elif raw_path.startswith("squashfs-root/"):
            rel = "/" + raw_path[len("squashfs-root/"):]
        else:
            raise SystemExit(f"[FAIL] 意外路径：{raw_path}")
        majmin = ""
        if perm[0] in "cb" and len(pre) >= 2:
            majmin = f"{pre[-2].rstrip(',')} {pre[-1]}"
        kind = "f" if perm[0] == "-" else perm[0]
        out.append(Entry(path=rel, kind=kind, mode=mode_octal(perm),
                         target=target, majmin=majmin))
    return out


def run(cmd: list, **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", **kw)


def listing(image: Path) -> str:
    proc = run([str(UNSQ), "-ll", str(image)])
    if proc.returncode not in (0, 2) or not proc.stdout.strip():
        raise SystemExit(f"[FAIL] unsquashfs -ll 失败：{proc.returncode}\n{proc.stderr[:400]}")
    return proc.stdout


def ensure_tools() -> None:
    if UNSQ.is_file() and MKSQ.is_file():
        return
    fetcher = ROOT / "tools" / "fetch_msys_tools.py"
    if not fetcher.is_file():
        raise SystemExit(f"[FAIL] 缺少 {fetcher}")
    print("[tools] 未找到 msys squashfs-tools，自动下载…")
    proc = subprocess.run([sys.executable, str(fetcher)], cwd=str(ROOT))
    if proc.returncode != 0 or not (UNSQ.is_file() and MKSQ.is_file()):
        raise SystemExit("[FAIL] 自动下载 squashfs-tools 失败")


def purge_mismatched(entries: list[Entry], root: Path) -> None:
    """删掉 unsquashfs 在 NTFS 上退化出来的实体对象：符号链接会变成目标副本（文件或目录），
    设备节点则完全缺席。交给 pseudo 定义重建，避免 m 改不动链接类型。"""
    import shutil as _sh

    for e in entries:
        if e.path == "/" or e.kind not in "lcbp":
            continue
        disk = root / e.path.lstrip("/")
        if not (disk.exists() or disk.is_symlink()):
            continue
        try:
            if disk.is_dir() and not disk.is_symlink():
                _sh.rmtree(disk, ignore_errors=True)
            else:
                disk.unlink()
        except OSError as exc:
            print(f"[warn] 清理 {e.path} 失败：{exc}")


def write_pseudo(entries: list[Entry], root: Path, extra_files: dict[str, int], pf: Path) -> None:
    """生成 pseudo 定义：已存在条目用 m 改属性，缺失的符号链接/设备节点用 s/c/b 补建。"""
    lines = ["# Luminol native rootfs1 metadata reconstruction"]
    # 父目录先于子条目，mksquashfs 要求父目录存在
    for e in sorted(entries, key=lambda x: (x.path.count("/"), x.path)):
        if e.path == "/":      # 根目录交给 -root-mode，pseudo 的 m 不接受 "/"
            continue
        rel = e.path.lstrip("/")
        disk = root / rel
        if e.kind == "d":
            if disk.is_dir():
                lines.append(f"/{rel} m {e.mode:o} 0 0")
            else:
                lines.append(f"/{rel} d {e.mode:o} 0 0")
        elif e.kind == "f":
            if disk.is_file():
                lines.append(f"/{rel} m {e.mode:o} 0 0")
            else:
                print(f"[warn] 普通文件缺失，跳过伪定义：/{rel}")
        elif e.kind == "l":
            lines.append(f"/{rel} s {e.mode:o} 0 0 {e.target}")
        elif e.kind in "cb":
            lines.append(f"/{rel} {e.kind} {e.mode:o} 0 0 {e.majmin}")
        elif e.kind == "p":
            lines.append(f"/{rel} i {e.mode:o} 0 0 f")
        elif e.kind == "s":
            lines.append(f"/{rel} i {e.mode:o} 0 0 s")
    for rel, mode in extra_files.items():
        lines.append(f"/{rel.lstrip('/')} m {mode:o} 0 0")
    pf.write_text("\n".join(lines) + "\n", encoding="utf-8")


def main() -> None:
    ap = argparse.ArgumentParser(description="免 WSL 生成 S5___V29_DEVKIT_NET.bin")
    ap.add_argument("--base", type=Path, default=ROOT / "out" / "S5___V29_DEVKIT_BASE.bin")
    ap.add_argument("--out", type=Path, default=ROOT / "out" / "S5___V29_DEVKIT_NET.bin")
    ap.add_argument("--arm-bin", type=Path, default=find_default_arm_bin())
    ap.add_argument("--version-bcd", default="0x0300")
    ap.add_argument("--hostapd-sae", type=Path, default=None)
    ap.add_argument("--hostapd-sae-url", default=None)
    ap.add_argument("--hostapd-sae-sha256", default=None)
    ap.add_argument("--no-hostapd-sae", action="store_true")
    ap.add_argument("--wsl-distro", default="")  # 兼容旧命令行，原生后端忽略
    args = ap.parse_args()

    if not args.base.is_file():
        raise SystemExit(f"[FAIL] 找不到 BASE：{args.base}")
    ensure_tools()

    build_dir = ROOT / "build"
    build_dir.mkdir(parents=True, exist_ok=True)
    s5netd_elf = build_dir / "s5netd"
    s5_sae_ko = build_dir / "s5_sae.ko"

    bnf.compile_s5netd(args.arm_bin, s5netd_elf)
    bnf.compile_s5_sae_ko(args.arm_bin, s5_sae_ko)
    hostapd_sae = bnf.resolve_hostapd_sae(args.hostapd_sae, args.hostapd_sae_url,
                                         args.hostapd_sae_sha256, args.no_hostapd_sae)
    if hostapd_sae is not None:
        bnf.verify_hostapd_sae(hostapd_sae)

    with tempfile.TemporaryDirectory(prefix="s5-net-native-") as td:
        td_path = Path(td)
        unpacked = td_path / "unpacked"
        proc = subprocess.run([NODE, str(ROOT / "tools" / "pack_from_safe_updater.mjs"),
                               "--unpack", "--in", str(args.base), "--out-dir", str(unpacked),
                               "--indices", "30"], cwd=str(ROOT))
        if proc.returncode != 0:
            raise SystemExit("[FAIL] 解包 BASE 的 rootfs1 失败")
        stock = unpacked / "30_rootfs1.bin"

        before_txt = listing(stock)
        entries = parse_listing(before_txt)

        work = td_path / "work"
        work.mkdir()
        ext = run([str(UNSQ), "-d", str(work), str(stock)])
        # unsquashfs 的 -d 直接把根铺在目标目录（-ll 里仍显示 squashfs-root 前缀）
        root = work / "squashfs-root"
        if not root.is_dir():
            root = work
        if not (root / "bin").is_dir():
            raise SystemExit(f"[FAIL] unsquashfs 抽取失败：{ext.stderr[:400]}")
        if ext.returncode == 2:
            print("[info] unsquashfs 在 NTFS 上跳过了部分特殊文件（符号链接/设备），改由 pseudo 定义补齐")

        # 加入 3~4 个新文件
        pvc = root / "usr" / "pvc" / "bin"
        pvc.mkdir(parents=True, exist_ok=True)
        (pvc / "s5netd").write_bytes(s5netd_elf.read_bytes())
        (pvc / "s5_sae.ko").write_bytes(s5_sae_ko.read_bytes())
        extra = {"/usr/pvc/bin/s5netd": 0o755, "/usr/pvc/bin/s5_sae.ko": 0o644}
        if hostapd_sae is not None:
            (pvc / "hostapd_sae").write_bytes(hostapd_sae.read_bytes())
            extra["/usr/pvc/bin/hostapd_sae"] = 0o755
        init_src = ROOT / "linux" / "S99-s5netd"
        init_dst = root / "etc" / "init.d" / "S99-s5netd"
        init_dst.parent.mkdir(parents=True, exist_ok=True)
        init_dst.write_bytes(init_src.read_text(encoding="utf-8").replace("\r\n", "\n").encode("utf-8"))
        extra["/etc/init.d/S99-s5netd"] = 0o755

        purge_mismatched(entries, root)

        pf = td_path / "pseudo.txt"
        write_pseudo(entries, root, extra, pf)

        new_sqfs = build_dir / "30_rootfs1_net.bin"
        if new_sqfs.exists():
            new_sqfs.unlink()
        mk = run([str(MKSQ), str(root), str(new_sqfs),
                  "-comp", "lzo", "-b", "131072", "-noI", "-no-xattrs", "-noappend",
                  "-all-root", "-root-mode", "0755", "-pf", str(pf), "-no-progress"])
        if mk.returncode != 0 or not new_sqfs.is_file():
            tail = (mk.stderr or mk.stdout or "").strip().splitlines()[-8:]
            raise SystemExit("[FAIL] mksquashfs 失败：\n  " + "\n  ".join(tail))

        raw = new_sqfs.read_bytes()
        bnf._require(raw[:4] == b"hsqs", "重打包的 rootfs1 缺 SquashFS 'hsqs' 魔数！")
        bnf._require(len(raw) <= ROOTFS1_EXACT_SIZE - 4096,
                     f"重打包的 rootfs1 过大：{len(raw)} > {ROOTFS1_EXACT_SIZE - 4096}")

        after_txt = listing(new_sqfs)
        # 用自己的解析器比对（按路径比 kind/mode/target/设备号），不用 -ll 的属主列：
        # 原厂镜像里有带空格的组名（ENTERPRISE ... BETA），按空格切词会切出假路径
        before_map = {e.path: e for e in entries}
        after_map = {e.path: e for e in parse_listing(after_txt)}
        missing = sorted(set(before_map) - set(after_map))
        added = sorted(set(after_map) - set(before_map))
        changed = sorted(
            p for p in (set(before_map) & set(after_map))
            if (before_map[p].kind, before_map[p].mode, before_map[p].target, before_map[p].majmin)
            != (after_map[p].kind, after_map[p].mode, after_map[p].target, after_map[p].majmin)
        )
        bnf._require(not missing, f"ABORT: 重打包丢了条目：{missing[:10]}")
        expect_added = [
            "/etc/init.d/S99-s5netd",
            "/usr/pvc/bin/s5_sae.ko",
            "/usr/pvc/bin/s5netd",
        ]
        if hostapd_sae is not None:
            expect_added.append("/usr/pvc/bin/hostapd_sae")
            expect_added.sort()
        bnf._require(added == expect_added, f"ABORT: 多出/缺少条目：{added}")
        bnf._require(not changed, f"ABORT: 已有条目被改动（类型/权限/设备号）：{changed[:10]}")
        for dev in ("/dev/icc2", "/dev/icsm", "/dev/mem", "/dev/wmtWifi"):
            bnf._require(dev in after_map and after_map[dev].kind == "c",
                         f"设备节点丢了：{dev}")

        new_sqfs.write_bytes(raw + b"\xff" * (ROOTFS1_EXACT_SIZE - len(raw)))
        print(f"[PASS] rootfs1 重打包完成：计入 {len(raw):,}/{ROOTFS1_EXACT_SIZE:,} B，"
              f"+{len(expect_added)} 个文件，0 个已有条目被改动")

        pack = subprocess.run([NODE, str(ROOT / "tools" / "pack_from_safe_updater.mjs"),
                               "--pack", "--base", str(args.base), "--rootfs1", str(new_sqfs),
                               "--out", str(args.out), "--version-bcd", str(args.version_bcd)],
                              cwd=str(ROOT))
        if pack.returncode != 0 or not args.out.is_file():
            raise SystemExit("[FAIL] 打包 NET bin 失败")
        print(f"[done] {args.out} ({args.out.stat().st_size:,} B)")


if __name__ == "__main__":
    main()
