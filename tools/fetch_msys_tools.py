#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Download the免安装 MSYS2 squashfs-tools into build/msys_tools (no WSL needed).

Produces:
  build/msys_tools/usr/bin/unsquashfs.exe
  build/msys_tools/usr/bin/mksquashfs.exe
  build/msys_tools/usr/bin/msys-2.0.dll + 依赖 DLL

用法：
  python build/fetch_msys_tools.py          # 幂等；已就位则直接退出 0
  python build/fetch_msys_tools.py --force  # 强制重新下载
"""

from __future__ import annotations

import argparse
import io
import re
import shutil
import sys
import tarfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEST = ROOT / "build" / "msys_tools"
BIN = DEST / "usr" / "bin"
CACHE = ROOT / "build" / "_msys_cache"
REPO = "https://repo.msys2.org/msys/x86_64/"

# squashfs-tools 依赖的 MSYS2 运行时包（含 mksquashfs 用到的压缩库）
PACKAGES = [
    "squashfs-tools",
    "msys2-runtime",
    "liblzo2",
    "lz4",
    "xz",
    "liblzma",
    "zstd",
    "libzstd",
    "liblz4",
    "gcc-libs",
    "zlib",
    "libiconv",
]

NEEDED = ("unsquashfs.exe", "mksquashfs.exe")


def fetch_index() -> list[str]:
    req = urllib.request.Request(REPO, headers={"User-Agent": "Luminol-fetch-msys-tools/1.0"})
    with urllib.request.urlopen(req, timeout=60) as resp:
        html = resp.read().decode("utf-8", "replace")
    return re.findall(r'href="([^"]+\.pkg\.tar\.zst)"', html)


def version_key(name: str) -> tuple:
    # squashfs-tools-4.7.5-1-x86_64.pkg.tar.zst -> (4, 7, 5, 1)
    stem = name[: -len("-x86_64.pkg.tar.zst")] if name.endswith("-x86_64.pkg.tar.zst") else name
    tail = stem.split("-")
    nums: list[int] = []
    for part in tail[1:]:
        for bit in part.split("."):
            nums.append(int(bit) if bit.isdigit() else -1)
    return tuple(nums)


def pick(pkg: str, names: list[str]) -> str:
    cands = [n for n in names if re.match(rf"^{re.escape(pkg)}-[0-9]", n)]
    if not cands:
        raise SystemExit(f"[FAIL] 仓库里找不到 {pkg} 的安装包")
    return max(cands, key=version_key)


def download(name: str, force: bool) -> Path:
    CACHE.mkdir(parents=True, exist_ok=True)
    dst = CACHE / name
    if dst.is_file() and not force:
        return dst
    url = REPO + name
    print(f"[dl] {url}")
    req = urllib.request.Request(url, headers={"User-Agent": "Luminol-fetch-msys-tools/1.0"})
    tmp = dst.with_suffix(".part")
    with urllib.request.urlopen(req, timeout=120) as resp, tmp.open("wb") as fh:
        shutil.copyfileobj(resp, fh)
    tmp.replace(dst)
    print(f"[dl] OK {dst.name} ({dst.stat().st_size / 1024 / 1024:.1f} MiB)")
    return dst


def extract(pkg: Path, want: tuple[str, ...]) -> list[str]:
    """只取 usr/bin 下的 .exe / .dll，其余内容不需要。"""
    import zstandard

    BIN.mkdir(parents=True, exist_ok=True)
    written: list[str] = []
    with pkg.open("rb") as raw, zstandard.ZstdDecompressor().stream_reader(raw) as stream:
        with tarfile.open(fileobj=stream, mode="r|") as tar:
            for member in tar:
                if not member.isfile():
                    continue
                name = member.name
                if not name.startswith("usr/bin/"):
                    continue
                base = name.split("/")[-1].lower()
                if base.endswith(want) or (base.startswith("msys-") and base.endswith(".dll")):
                    data = tar.extractfile(member)
                    if data is None:
                        continue
                    target = BIN / name.split("/")[-1]
                    target.write_bytes(data.read())
                    written.append(target.name)
    return written


def main() -> None:
    ap = argparse.ArgumentParser(description="下载 MSYS2 squashfs-tools 到 build/msys_tools")
    ap.add_argument("--force", action="store_true", help="忽略缓存重新下载")
    args = ap.parse_args()

    if all((BIN / n).is_file() for n in NEEDED) and not args.force:
        print(f"[skip] 已就位：{BIN}")
        return

    try:
        import zstandard  # noqa: F401
    except ImportError:
        raise SystemExit("缺少 zstandard：请先执行 D:\\Python312\\python.exe -m pip install zstandard")

    names = fetch_index()
    for pkg in PACKAGES:
        name = pick(pkg, names)
        archive = download(name, args.force)
        got = extract(archive, (".exe", ".dll"))
        print(f"[unpack] {pkg}: {len(got)} 个文件")

    missing = [n for n in NEEDED if not (BIN / n).is_file()]
    if missing:
        raise SystemExit(f"[FAIL] 解包后仍缺少：{missing}")

    # 冒烟：确认 exe 能起来（说明 msys-2.0.dll 与依赖库齐全）
    import subprocess

    for exe in NEEDED:
        probe = subprocess.run([str(BIN / exe), "-version"], capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=30)
        head = (probe.stdout or probe.stderr or "").strip().splitlines()
        # unsquashfs -version 本身就以 1 退出，只校验确实打出了版本行
        if not head or "version" not in head[0].lower():
            raise SystemExit(f"[FAIL] {exe} 无法运行：{probe.returncode}\n{(probe.stderr or '')[:400]}")
        print(f"[ok] {exe}: {head[0][:90]}")

    print(f"[done] {BIN}")


if __name__ == "__main__":
    sys.exit(main())
