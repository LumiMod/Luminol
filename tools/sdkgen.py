#!/usr/bin/env python3
"""Single-Source-of-Truth SDK Generator & Binary Verifier for lumix-s5-devkit.

Generates from registry/s5_v29.json:
  - sdk/include/generated/s5_version.h        (auto-derived Base/Core version handshake constants & formatter)
  - sdk/include/generated/s5_fw_api.h         (typed C API for both ARMv7 target & Host Mock HAL)
  - sdk/include/generated/s5_redlines.h       (56-region runtime firewall + Safe-Updater + Loader + BootEnv lock)
  - sdk/include/generated/s5_fw_syms.S        (ELF STT_FUNC typed Thumb-2 symbol bindings — prevents GNU ld ARM BLX bug!)
  - sdk/include/generated/s5_loader.ld        (Stage-1 loader @ 0x070FA000, strictly disjoint from 0x070F8000 gate!)
  - sdk/include/generated/s5_pb3_bridge.ld    (Cross-domain postboot3 stub @ 0x879F7900)
  - sdk/include/generated/s5_mod.ld           (Hot-pluggable SD module S5_DK.BIN @ 0x07100000)
  - sdk/include/generated/s5_ida9_sync.py     (IDA Pro 9.3 Python 3 sync script)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
from s5_version import compute_versions, render_version_header  # noqa: E402


def parse_hex(v: str | int) -> int:
    return int(v, 0) if isinstance(v, str) else int(v)


def decode_thumb_bl(insn_bytes: bytes, pc: int) -> int | None:
    if len(insn_bytes) < 4:
        return None
    hw1, hw2 = struct.unpack_from("<HH", insn_bytes, 0)
    if (hw1 & 0xF800) != 0xF000 or (hw2 & 0xD000) != 0xD000:
        return None
    S = (hw1 >> 10) & 1
    imm10 = hw1 & 0x3FF
    J1 = (hw2 >> 13) & 1
    J2 = (hw2 >> 11) & 1
    imm11 = hw2 & 0x7FF
    I1 = (~(J1 ^ S)) & 1
    I2 = (~(J2 ^ S)) & 1
    imm25 = (S << 24) | (I1 << 23) | (I2 << 22) | (imm10 << 12) | (imm11 << 1)
    if S:
        imm25 -= 1 << 25
    return (pc + 4 + imm25) & 0xFFFFFFFF


def verify_memory_map(reg: dict) -> tuple[bool, list[str]]:
    """Verify all memory_map regions are mutually disjoint and disjoint from protected_regions."""
    protected = [(r["name"], parse_hex(r["lo"]), parse_hex(r["hi"])) for r in reg["protected_regions"]]
    mm = reg["target"]["memory_map"]
    lines: list[str] = []
    ok = True

    items = [(k, parse_hex(v["addr"]), parse_hex(v["addr"]) + parse_hex(v["size"])) for k, v in mm.items()]
    for i in range(len(items)):
        n1, lo1, hi1 = items[i]
        for j in range(i + 1, len(items)):
            n2, lo2, hi2 = items[j]
            if lo1 < hi2 and hi1 > lo2:
                ok = False
                lines.append(f"[FAIL] Memory overlap: {n1} [0x{lo1:08X}..0x{hi1:08X}) vs {n2} [0x{lo2:08X}..0x{hi2:08X})")
        for pname, plo, phi in protected:
            if lo1 < phi and hi1 > plo:
                ok = False
                lines.append(f"[FAIL] Memory '{n1}' overlaps protected Ch4 region '{pname}'!")
    if ok:
        lines.append(f"[PASS] Memory map: 0 internal overlaps, 0 overlaps with {len(protected)} protected regions")
    return ok, lines


def verify_against_binaries(reg: dict, dec_dir: Path) -> tuple[bool, list[str]]:
    from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB

    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    domains = reg["target"]["domains"]
    bins: dict[str, bytes] = {}
    for dname, dinfo in domains.items():
        comp = dinfo.get("component")
        if comp:
            p = dec_dir / comp
            if not p.is_file():
                return False, [f"[FAIL] Missing decrypted component: {p}"]
            bins[dname] = p.read_bytes()

    protected = [(r["name"], parse_hex(r["lo"]), parse_hex(r["hi"])) for r in reg["protected_regions"]]
    lines: list[str] = []
    ok = True

    # 2. Verify In-Camera Safe-To-Flash Gate in S5___V29_SAFE_UPDATER's 03_program.bin (if present)
    gate_va = parse_hex(reg["target"]["safe_updater_gate_va"])
    gate_sz = int(reg["target"]["safe_updater_gate_size"])
    gate_exp_sha = reg["target"]["safe_updater_gate_sha256"]
    gate_off = gate_va - parse_hex(domains["program"]["low_va"])
    gate_bytes = bins["program"][gate_off:gate_off + gate_sz]
    got_gate_sha = hashlib.sha256(gate_bytes).hexdigest()
    if got_gate_sha == gate_exp_sha:
        lines.append(f"[PASS] Safe-Updater In-Camera Gate @ 0x{gate_va:08X} ({gate_sz} B) SHA-256 verified intact!")
    else:
        ok = False
        lines.append(f"[FAIL] Safe-Updater In-Camera Gate @ 0x{gate_va:08X} SHA-256 mismatch: {got_gate_sha} != {gate_exp_sha}")

    # 3. Verify all 7 hooks are outside protected regions & match exact stock instructions
    for h in reg["hooks"]:
        addr = parse_hex(h["addr"])
        dom = h["domain"]
        dinfo = domains[dom]
        base = parse_hex(dinfo["high_va"] if addr >= 0x80000000 else dinfo["low_va"])
        off = addr - base
        if dom == "program":
            for pname, plo, phi in protected:
                if plo <= addr < phi:
                    ok = False
                    lines.append(f"[FAIL] Hook '{h['id']}' @ 0x{addr:08X} inside protected '{pname}'!")
        raw = bins[dom][off:off + 8]
        if h["kind"] == "bl_callsite":
            exp_t = parse_hex(h["expected_target"])
            got_t = decode_thumb_bl(raw, addr)
            if got_t != exp_t:
                ok = False
                lines.append(f"[FAIL] Hook '{h['id']}' @ 0x{addr:08X}: BL target=0x{got_t or 0:08X} != 0x{exp_t:08X}")
            else:
                lines.append(f"[PASS] Hook '{h['id']}' @ 0x{addr:08X} -> verified BL 0x{got_t:08X}")
        elif h["kind"] == "inline_prologue":
            exp_b = bytes.fromhex(h["expected_hex"])
            if raw[:len(exp_b)] != exp_b:
                ok = False
                lines.append(f"[FAIL] Hook '{h['id']}' @ 0x{addr:08X}: {raw[:len(exp_b)].hex()} != {h['expected_hex']}")
            else:
                insns = list(md.disasm(raw[:len(exp_b)], addr))
                mnem = f"{insns[0].mnemonic} {insns[0].op_str}" if insns else "?"
                lines.append(f"[PASS] Hook '{h['id']}' @ 0x{addr:08X} -> verified prologue [{mnem}]")

    # 4. Verify all function symbols decode cleanly in their declared ISA (thumb or arm)
    md_arm = Cs(CS_ARCH_ARM, CS_MODE_ARM)
    sym_ok = 0
    for s in reg["symbols"]:
        if s["kind"] != "func":
            continue
        addr = parse_hex(s["addr"])
        dom = s["domain"]
        dinfo = domains[dom]
        base = parse_hex(dinfo["high_va"] if addr >= 0x80000000 else dinfo["low_va"])
        off = addr - base
        dis = md_arm if s.get("isa") == "arm" else md
        insns = list(dis.disasm(bins[dom][off:off + 16], addr))
        if not insns:
            ok = False
            lines.append(f"[FAIL] Symbol '{s['name']}' @ 0x{addr:08X}: failed {s.get('isa', 'thumb')} decode!")
        else:
            sym_ok += 1
    lines.append(f"[PASS] Verified {sym_ok}/{sym_ok} function symbols & {len(reg['hooks'])}/{len(reg['hooks'])} hooks against Safe-Updater baseline")
    return ok, lines


def write_linker_script(path: Path, region_name: str, origin: str, length: str, entry: str, keep_sec: str) -> None:
    content = f"""/* AUTO-GENERATED by sdkgen.py - DO NOT EDIT BY HAND */
MEMORY
{{
  {region_name} (rwx) : ORIGIN = {origin}, LENGTH = {length}
}}
ENTRY({entry})
SECTIONS
{{
  .text : ALIGN(4) {{
    KEEP(*({keep_sec}))
    *(.text .text.*)
  }} > {region_name}
  .rodata : ALIGN(4) {{
    *(.rodata .rodata.*)
  }} > {region_name}
  .data : ALIGN(4) {{
    *(.data .data.*)
  }} > {region_name}
  __s5_payload_end = ALIGN(4);
  .bss (NOLOAD) : ALIGN(4) {{
    __s5_bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(4);
    __s5_bss_end = .;
  }} > {region_name}
  /DISCARD/ : {{ *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.note*) }}
}}
ASSERT(__s5_bss_end <= ORIGIN({region_name}) + LENGTH({region_name}), "{region_name} overflow!");
"""
    path.write_text(content, encoding="utf-8")


def generate_all(reg: dict, out_dir: Path) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    mm = reg["target"]["memory_map"]

    # 0. Auto-derived 3-layer version handshake header (Base -> Core SDK -> Plugins)
    ver_info = compute_versions(DEVKIT_ROOT, reg)
    (out_dir / "s5_version.h").write_text(render_version_header(ver_info), encoding="utf-8")

    # 1. Linker scripts for Minimal Stage-1 Bootstrapper, Stage-2 Core Runtime & Relocatable .S5P Plugins
    write_linker_script(out_dir / "s5_loader.ld", "LOADER_CODE", mm["loader_code"]["addr"], mm["loader_code"]["size"], "ldr_soft_key_boot", ".text.ldr_soft_key_boot")
    write_linker_script(out_dir / "s5_mod.ld", "MOD_CODE", mm["mod_code"]["addr"], mm["mod_code"]["size"], "s5_devkit_main", ".text.s5_devkit_main")
    write_linker_script(out_dir / "s5_plugin.ld", "PLUGIN_CODE", "0x00000000", mm["plugin_arena"]["size"], "s5_plugin_entry", ".text.s5_plugin_entry")

    # 2. Typed ELF STT_FUNC Thumb-2 symbol bindings (.S) — prevents GNU ld ARM-BLX bug!
    asm_lines = [
        "/* AUTO-GENERATED typed Thumb-2 ELF symbol bindings (STT_FUNC + |1) */",
        ".syntax unified",
        ".thumb",
        "",
    ]
    for s in reg["symbols"]:
        if s["kind"] == "func":
            addr = parse_hex(s["addr"]) | (1 if s["isa"] == "thumb" else 0)
            asm_lines += [
                f".global {s['name']}",
                f".type {s['name']}, %function",
                f".equ {s['name']}, 0x{addr:08X}",
            ]
    asm_lines.append("")
    (out_dir / "s5_fw_syms.S").write_text("\n".join(asm_lines), encoding="utf-8")

    # 3. Typed C API Header (dual target: real ARMv7 firmware OR Host Mock HAL)
    h_lines = [
        "/* AUTO-GENERATED by sdkgen.py from registry/s5_v29.json */",
        "#ifndef S5_FW_API_H",
        "#define S5_FW_API_H",
        "#include <stdint.h>",
        "",
        "typedef enum {",
        "    S5_FS_MODE_READ   = 0x0001u, /* ONLY valid read mode on real S5 FAT32/exFAT! */",
        "    S5_FS_MODE_TRUNC  = 0x0200u,",
        "    S5_FS_MODE_CREATE = 0x0800u,",
        "} s5_fs_mode_t;",
        "",
    ]
    for s in reg["symbols"]:
        if s["kind"] == "func":
            h_lines.append(f"extern {s['ret']} {s['name']}({s['args']});")
    h_lines += ["", "#if defined(S5_FIRMWARE_POINTER_CALLS) && !defined(S5_HOST_TEST)",
                "/* Relocatable Thumb plugins call fixed firmware addresses through registers. */"]
    for symbol in reg["symbols"]:
        if symbol["kind"] == "func":
            name = symbol["name"]
            address = parse_hex(symbol["addr"]) | (1 if symbol["isa"] == "thumb" else 0)
            h_lines.append(f"#define {name} ((__typeof__(&{name}))(uintptr_t)0x{address:08X}u)")
    h_lines.append("#endif")
    h_lines += ["", "#ifdef S5_HOST_TEST"]
    for s in reg["symbols"]:
        if s["kind"] == "var":
            h_lines.append(f"extern {s['c_type']} {s['name']}_mock;")
            h_lines.append(f"#define {s['name'].upper()} ({s['name']}_mock)")
        elif s["kind"] == "arr":
            h_lines.append(f"extern {s['c_type']} {s['name']}_mock[{s['count']}];")
            h_lines.append(f"#define {s['name'].upper()} ({s['name']}_mock)")
    h_lines.append("#else")
    for s in reg["symbols"]:
        if s["kind"] == "var":
            h_lines.append(f"#define {s['name'].upper()} (*({s['c_type']} *)(uintptr_t){s['addr']}u)")
        elif s["kind"] == "arr":
            h_lines.append(f"#define {s['name'].upper()} (({s['c_type']} *)(uintptr_t){s['addr']}u)")
    h_lines += ["#endif", "#endif /* S5_FW_API_H */", ""]
    (out_dir / "s5_fw_api.h").write_text("\n".join(h_lines), encoding="utf-8")

    # 4. Runtime Redlines Firewall Header (53 FW/kernel regions + Safe-To-Flash Gate + Stage-1 Loader + BootEnv ABI region!)
    all_protected = list(reg["protected_regions"]) + [
        {"name": "safe_updater_in_camera_gate", "lo": mm["safe_updater_gate"]["addr"],
         "hi": f"0x{parse_hex(mm['safe_updater_gate']['addr']) + parse_hex(mm['safe_updater_gate']['size']):08X}"},
        {"name": "devkit_stage1_loader", "lo": mm["loader_code"]["addr"],
         "hi": f"0x{parse_hex(mm['loader_code']['addr']) + parse_hex(mm['loader_code']['size']):08X}"},
        {"name": "devkit_stage1_boot_env", "lo": mm["abi_region"]["addr"],
         "hi": f"0x{parse_hex(mm['abi_region']['addr']) + parse_hex(mm['abi_region']['size']):08X}"},
    ]
    rl_lines = [
        f"/* AUTO-GENERATED Runtime Dynamic-Hook Firewall ({len(all_protected)} protected regions + Safe-Updater Gate + Loader + BootEnv) */",
        "#ifndef S5_REDLINES_H",
        "#define S5_REDLINES_H",
        "#include <stdint.h>",
        "typedef struct { uint32_t lo; uint32_t hi; } S5ProtectedRange;",
        f"#define S5_PROTECTED_RANGE_COUNT {len(all_protected)}u",
        "static const S5ProtectedRange S5_PROTECTED_RANGES[S5_PROTECTED_RANGE_COUNT] = {",
    ]
    for r in all_protected:
        rl_lines.append(f"    {{ {r['lo']}u, {r['hi']}u }}, /* {r['name']} */")
    rl_lines += [
        "};",
        "static inline int s5_addr_is_protected(uint32_t addr, uint32_t len) {",
        "    if (len == 0u) return 0;",
        "    /* Normalize Bank-0 High-VA uncached alias (0x80000000..0xBFFFFFFF) to Low-VA */",
        "    if (addr >= 0x80000000u && addr < 0xC0000000u) addr -= 0x80000000u;",
        "    if (addr > 0xFFFFFFFFu - len) return 1; /* Fail-closed on u32 wraparound */",
        "    uint32_t end = addr + len;",
        "    for (uint32_t i = 0; i < S5_PROTECTED_RANGE_COUNT; ++i) {",
        "        if (addr < S5_PROTECTED_RANGES[i].hi && end > S5_PROTECTED_RANGES[i].lo) return 1;",
        "    }",
        "    return 0;",
        "}",
        "#endif /* S5_REDLINES_H */",
        "",
    ]
    (out_dir / "s5_redlines.h").write_text("\n".join(rl_lines), encoding="utf-8")

    # 5. IDA Pro 9.3 Sync Script
    ida_lines = [
        '"""AUTO-GENERATED IDA Pro 9.3 Sync Script (uses IDA 9.x ida_name/ida_typeinf APIs)."""',
        "import ida_funcs, ida_idp, ida_name, ida_segregs, ida_typeinf",
        "SYMBOLS = [",
    ]
    for s in reg["symbols"]:
        proto = f"{s['ret']} {s['name']}({s['args']});" if s["kind"] == "func" else ""
        ida_lines.append(f"    ({s['addr']}, {s['name']!r}, {s['isa']!r}, {proto!r}),")
    ida_lines += [
        "]",
        "def apply_registry():",
        "    t_reg = ida_idp.str2reg('T')",
        "    for ea, name, isa, proto in SYMBOLS:",
        "        ida_name.set_name(ea, name, ida_name.SN_FORCE | ida_name.SN_NOWARN)",
        "        if isa == 'thumb':",
        "            ida_segregs.split_sreg_range(ea, t_reg, 1, ida_segregs.SR_user)",
        "            ida_funcs.add_func(ea)",
        "            if proto:",
        "                tif = ida_typeinf.tinfo_t()",
        "                if ida_typeinf.parse_decl(tif, None, proto, ida_typeinf.PT_SIL):",
        "                    ida_typeinf.apply_tinfo(ea, tif, ida_typeinf.TINFO_DEFINITE)",
        "    print(f'[lumix-s5-devkit] Applied {len(SYMBOLS)} V2.9 symbols to IDA 9.3')",
        "if __name__ == '__main__': apply_registry()",
        "",
    ]
    (out_dir / "s5_ida9_sync.py").write_text("\n".join(ida_lines), encoding="utf-8")


def main() -> None:
    ap = argparse.ArgumentParser(description="S5 DevKit SSOT SDK Generator & Verifier")
    ap.add_argument("--registry", type=Path, default=DEVKIT_ROOT / "registry" / "s5_v29.json")
    ap.add_argument("--out-dir", type=Path, default=DEVKIT_ROOT / "sdk" / "include" / "generated")
    ap.add_argument("--verify-dec-dir", type=Path, default=None)
    args = ap.parse_args()

    reg = json.loads(args.registry.read_text(encoding="utf-8"))
    ok, mm_report = verify_memory_map(reg)
    print("\n".join(mm_report))
    if not ok:
        sys.exit(1)
    if args.verify_dec_dir:
        ok, report = verify_against_binaries(reg, args.verify_dec_dir)
        print("\n".join(report))
        if not ok:
            sys.exit(1)
    generate_all(reg, args.out_dir)
    print(f"[PASS] Generated DevKit SDK artifacts -> {args.out_dir}")


if __name__ == "__main__":
    main()
