#!/usr/bin/env python3
"""Build a self-contained 132 MiB pvc03v full-chain NAND image directly from an UPD container.

Requires ZERO private NAND dumps: unpacks all 48 verified partitions from either
`out/S5___V29_DEVKIT_BASE.bin` or official `S5___V29.bin` using the repository's
`tools/pack_from_safe_updater.mjs`, packs them into the exact 2112-byte physical
NAND page layout expected by the Panasonic Venus Engine (`pvc03v`) boot ROM and
RTOS FTL scanner, and applies the three emulator bring-up shims on the flash copy
only (never modifying source firmware files).

Output layout (65,536 physical pages x 2,112 B = 138,412,032 B):
  - Pages   0..7   : 00_loader1.bin (4 copies, OOB marker 0xC9)
  - Pages   8..26  : 01_loader2.bin (38 KiB, OOB marker 0xC9)
  - Pages  27..50  : 02_loader3.bin (48 KiB, OOB marker 0xC9)
  - Pages  51..127 : Erased boot-block tail (OOB marker 0xC9)
  - Pages 128, 192 : Minimal BBT sentinel pages (blocks 2 & 3, OOB marker 0xBB)
  - Pages 256..    : 03_program.bin (OOB marker 0x59)
  - Blocks 146..   : Resource partition (flash_addr >= 0x01240000, L=0..566,
                     linearly placed at physical block 146 + L with OOB 0xDD + BE16(L))

Also copies `00_loader1.bin` and `03_program.bin` next to the flash image (when
`--export-dir` is given) so `qemu-system-arm -M pvc03v` can boot immediately.
"""

from __future__ import annotations

import argparse
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
UNPACK_SCRIPT = DEVKIT_ROOT / "tools" / "pack_from_safe_updater.mjs"

PAGE_DATA = 2048
PAGE_PHYS = 2112
PAGES_PER_BLK = 64
BLK_DATA = PAGES_PER_BLK * PAGE_DATA  # 131,072 B (128 KiB)
BLK_PHYS = PAGES_PER_BLK * PAGE_PHYS  # 135,168 B
TOTAL_PAGES = 65536                   # 1024 blocks = 138,412,032 B

PROGRAM_PAGE = 256
RES_BASE_ADDR = 0x01240000
RES_PHYS_BLK_START = 146
BLOCK0_SPARE = 22
BLOCK_SPARE = 14

# Emulator bring-up shims (applied to the temporary flash copy only)
SHIM_PATCHES = (
    (0x5C20, bytes.fromhex("0300000a"), bytes.fromhex("0000a0e1"),
     "loader2: force image3 read (ARM beq -> nop)"),
    (0x6CA0, bytes.fromhex("fee7"), bytes.fromhex("00bf"),
     "loader2: skip platform probe fail loop (Thumb b . -> nop)"),
    (0x13F6C, bytes.fromhex("2de9f041"), bytes.fromhex("00207047"),
     "loader3: NAND probe -> movs r0,#0; bx lr"),
)


def _encode_phys_page(data_2k: bytes, spare0_prefix: bytes) -> bytes:
    if len(data_2k) < PAGE_DATA:
        data_2k = data_2k + b"\xff" * (PAGE_DATA - len(data_2k))
    sp0 = spare0_prefix + b"\xff" * (BLOCK0_SPARE - len(spare0_prefix))
    spn = b"\xff" * BLOCK_SPARE
    out = bytearray(PAGE_PHYS)
    pos = 0
    out[pos:pos + 512] = data_2k[0:512]
    pos += 512
    out[pos:pos + BLOCK0_SPARE] = sp0
    pos += BLOCK0_SPARE
    for q in range(1, 4):
        out[pos:pos + 512] = data_2k[q * 512:(q + 1) * 512]
        pos += 512
        out[pos:pos + BLOCK_SPARE] = spn
        pos += BLOCK_SPARE
    return bytes(out)


def _encode_resource_block(data_128k: bytes, logical: int) -> bytes:
    if len(data_128k) < BLK_DATA:
        data_128k = data_128k + b"\xff" * (BLK_DATA - len(data_128k))
    sp0_prefix = bytes([0xDD, 0xFF, (logical >> 8) & 0xFF, logical & 0xFF])
    out = bytearray()
    for pg in range(PAGES_PER_BLK):
        base = pg * PAGE_DATA
        out += _encode_phys_page(data_128k[base:base + PAGE_DATA], sp0_prefix)
    return bytes(out)


def _parse_component_table(tbl_bytes: bytes) -> list[tuple[int, str, int, int]]:
    """Return list of (idx, name, size, flash_addr) from 48-entry component_table_48.bin."""
    out: list[tuple[int, str, int, int]] = []
    entry_sz = 0x5C
    for idx in range(48):
        rec = tbl_bytes[idx * entry_sz:(idx + 1) * entry_sz]
        name = rec[:12].split(b"\x00", 1)[0].decode("ascii", errors="ignore")
        if not name:
            break
        _rel_off, size, flash_addr, _enc = struct.unpack_from("<IIII", rec, 12)
        out.append((idx, name, size, flash_addr))
    return out


def build_flash_from_upd(
    upd_path: Path,
    out_flash: Path,
    export_dir: Path | None = None,
    quiet: bool = False,
) -> dict:
    """Synthesize a full-chain 132 MiB pvc03v NAND image from a verified UPD package."""
    if not upd_path.is_file():
        raise FileNotFoundError(f"UPD firmware not found: {upd_path}")

    with tempfile.TemporaryDirectory(prefix="s5-pvc03v-flash-") as td:
        unpack_dir = Path(td) / "unpacked"
        all_indices = ",".join(str(i) for i in range(48))
        subprocess.run(
            [
                "node", str(UNPACK_SCRIPT),
                "--unpack", "--in", str(upd_path),
                "--out-dir", str(unpack_dir),
                "--indices", all_indices,
            ],
            check=True,
            stdout=subprocess.DEVNULL if quiet else None,
        )

        tbl_bytes = (unpack_dir / "component_table_48.bin").read_bytes()
        comps = _parse_component_table(tbl_bytes)
        comp_files = {idx: unpack_dir / f"{idx:02d}_{name}.bin" for idx, name, _sz, _fa in comps}

        loader1 = comp_files[0].read_bytes()
        loader2 = comp_files[1].read_bytes()
        loader3 = comp_files[2].read_bytes()
        program = comp_files[3].read_bytes()

        if len(loader1) != 2 * PAGE_DATA:
            raise RuntimeError(f"Unexpected loader1 size {len(loader1)} (expected {2 * PAGE_DATA})")
        if len(loader2) != 19 * PAGE_DATA:
            raise RuntimeError(f"Unexpected loader2 size {len(loader2)} (expected {19 * PAGE_DATA})")
        if len(loader3) != 24 * PAGE_DATA:
            raise RuntimeError(f"Unexpected loader3 size {len(loader3)} (expected {24 * PAGE_DATA})")

        out = bytearray(b"\xff" * (TOTAL_PAGES * PAGE_PHYS))

        def write_page(pg: int, raw_phys: bytes) -> None:
            off = pg * PAGE_PHYS
            out[off:off + PAGE_PHYS] = raw_phys

        # 1. Boot blocks 0..1 (pages 0..127)
        sp_l1 = bytes([0xC9, 0xFF, 0x40, 0x00, 0x00, 0x02])
        sp_l23 = bytes([0xC9, 0xFF, 0x92, 0x00, 0xFF, 0x02])
        for copy_idx in range(4):
            for p in range(2):
                chunk = loader1[p * PAGE_DATA:(p + 1) * PAGE_DATA]
                write_page(copy_idx * 2 + p, _encode_phys_page(chunk, sp_l1))
        for p in range(19):
            chunk = loader2[p * PAGE_DATA:(p + 1) * PAGE_DATA]
            write_page(8 + p, _encode_phys_page(chunk, sp_l23))
        for p in range(24):
            chunk = loader3[p * PAGE_DATA:(p + 1) * PAGE_DATA]
            write_page(27 + p, _encode_phys_page(chunk, sp_l23))
        empty_l23 = _encode_phys_page(b"\xff" * PAGE_DATA, sp_l23)
        for pg in range(51, 128):
            write_page(pg, empty_l23)

        # 2. BBT sentinel pages at block 2 (page 128) and block 3 (page 192)
        bbt_data = bytes([0x00, 0x03]) + b"\xff" * (PAGE_DATA - 2)
        write_page(128, _encode_phys_page(bbt_data, bytes([0xBB, 0xFF, 0x03, 0x00, 0x00, 0xFF])))
        write_page(192, _encode_phys_page(bbt_data, bytes([0xBB, 0xFF, 0x02, 0x00, 0x00, 0xFF])))

        # 3. 03_program.bin starting at page 256 (block 4)
        prog_pages = (len(program) + PAGE_DATA - 1) // PAGE_DATA
        sp_prog = bytes([0x59, 0xFF, 0x00, 0x00])
        for p in range(prog_pages):
            chunk = program[p * PAGE_DATA:(p + 1) * PAGE_DATA]
            write_page(PROGRAM_PAGE + p, _encode_phys_page(chunk, sp_prog))

        # 4. Resource partitions (flash_addr >= 0x01240000) -> 128 KiB logical blocks L
        l_data: dict[int, bytearray] = {}
        for idx, _name, size, flash_addr in comps:
            if size == 0 or flash_addr < RES_BASE_ADDR:
                continue
            blob = comp_files[idx].read_bytes()
            rel = flash_addr - RES_BASE_ADDR
            cur_l = rel // BLK_DATA
            in_blk = rel % BLK_DATA
            pos = 0
            while pos < len(blob):
                buf = l_data.setdefault(cur_l, bytearray(b"\xff" * BLK_DATA))
                take = min(BLK_DATA - in_blk, len(blob) - pos)
                buf[in_blk:in_blk + take] = blob[pos:pos + take]
                pos += take
                in_blk = 0
                cur_l += 1

        # Linearly place logical block L at physical block 146 + L (well within 1000-block FTL)
        for logical, buf in sorted(l_data.items()):
            pblk = RES_PHYS_BLK_START + logical
            if pblk >= 1000:
                raise RuntimeError(f"Resource physical block {pblk} exceeds 1000-block FTL limit")
            boff = pblk * BLK_PHYS
            out[boff:boff + BLK_PHYS] = _encode_resource_block(bytes(buf), logical)

        # 5. Apply 3 emulator bring-up shims with exact pre-patch verification (cannot be stripped by -O)
        for off, expected, repl, desc in SHIM_PATCHES:
            got = bytes(out[off:off + len(expected)])
            if got != expected:
                raise RuntimeError(
                    f"Unexpected bytes for shim '{desc}' @ {off:#x}: "
                    f"expected {expected.hex()}, got {got.hex()}"
                )
            out[off:off + len(repl)] = repl

        out_flash.parent.mkdir(parents=True, exist_ok=True)
        out_flash.write_bytes(out)

        exported: dict[str, str] = {}
        if export_dir is not None:
            export_dir.mkdir(parents=True, exist_ok=True)
            l1_out = export_dir / "00_loader1.bin"
            prog_out = export_dir / "03_program.bin"
            shutil.copy2(comp_files[0], l1_out)
            shutil.copy2(comp_files[3], prog_out)
            exported = {"loader1": str(l1_out), "program": str(prog_out)}

        summary = {
            "source_upd": str(upd_path),
            "flash_path": str(out_flash),
            "flash_bytes": len(out),
            "program_pages": prog_pages,
            "resource_blocks": len(l_data),
            "max_logical_block": max(l_data) if l_data else -1,
            **exported,
        }
        if not quiet:
            print(
                f"[PASS] Built pvc03v NAND image: {out_flash} ({len(out):,} B, "
                f"program={prog_pages} pages, resource={len(l_data)} blocks L=0..{summary['max_logical_block']})"
            )
        return summary


def main() -> None:
    ap = argparse.ArgumentParser(description="Build 132 MiB pvc03v full-chain NAND image from UPD package")
    ap.add_argument(
        "--in", dest="in_upd", type=Path,
        default=DEVKIT_ROOT / "out" / "S5___V29_DEVKIT_BASE.bin",
        help="Input UPD firmware (default: out/S5___V29_DEVKIT_BASE.bin)",
    )
    ap.add_argument(
        "-o", "--out", type=Path,
        default=DEVKIT_ROOT / "build" / "pvc03v" / "flash_full.bin",
        help="Output 132 MiB NAND flash image",
    )
    ap.add_argument(
        "--export-dir", type=Path,
        default=DEVKIT_ROOT / "build" / "pvc03v",
        help="Directory to also export 00_loader1.bin and 03_program.bin",
    )
    args = ap.parse_args()
    build_flash_from_upd(args.in_upd, args.out, args.export_dir)


if __name__ == "__main__":
    main()
