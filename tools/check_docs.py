#!/usr/bin/env python3
"""Documentation integrity & anti-drift gate (also invoked by tools/doctor.py).

Verifies:
  1. Every relative Markdown link in active documentation resolves to an existing file.
  2. Every doc in docs/**/*.md is indexed in docs/README.md (and docs/README.md
     is linked from README.md) so there are no orphan guides.
  3. Key operational facts stay synchronized with the codebase:
     - Active build/docs do not advertise stale "11-Scenario" / "11 场景" counts
       when verify_qemu.py executes 14 scenarios.
     - Tool/header comments do not instruct deploying stale "S5_DEVKIT.BIN"
       (which violates FAT32 8.3 and fails with 0xA402 on <= 32 GB SDHC cards).

Usage:
    python3 tools/check_docs.py
"""

from __future__ import annotations

import glob
import os
import re
import sys
from pathlib import Path

DEVKIT_ROOT = Path(__file__).resolve().parent.parent

SCOPE_GLOBS = (
    "README.md",
    "AGENTS.md",
    "CONTRIBUTING.md",
    "core/AGENTS.md",
    "plugins/AGENTS.md",
    "tools/AGENTS.md",
    "linux/AGENTS.md",
    "docs/*.md",
    "docs/*/*.md",
    "qemu/*.md",
    "safe-updater/*.md",
    "safe-updater/docs/*.md",
)

LINK_RE = re.compile(r"\[[^\]]*\]\(([^)\s]+)")
TEST_CASE_RE = re.compile(r"^\s*Test\s+(\d+)\s*:", re.M)


def active_docs() -> list[Path]:
    seen: set[Path] = set()
    for pat in SCOPE_GLOBS:
        for hit in glob.glob(str(DEVKIT_ROOT / pat)):
            p = Path(hit)
            if p.is_file():
                seen.add(p)
    return sorted(seen)


def check_links(docs: list[Path]) -> tuple[int, list[str]]:
    total = 0
    broken: list[str] = []
    for doc in docs:
        text = doc.read_text(encoding="utf-8", errors="replace")
        text = re.sub(r"```.*?```", "", text, flags=re.S)
        for m in LINK_RE.finditer(text):
            tgt = m.group(1).split("#", 1)[0]
            if not tgt or tgt.startswith(("http://", "https://", "mailto:", "file://")):
                continue
            total += 1
            resolved = (doc.parent / tgt).resolve()
            if not resolved.exists():
                rel = doc.relative_to(DEVKIT_ROOT)
                broken.append(f"{rel} -> {tgt}")
    return total, broken


def check_orphans() -> list[str]:
    readme = DEVKIT_ROOT / "README.md"
    if not readme.is_file():
        return ["README.md missing"]
    readme_txt = readme.read_text(encoding="utf-8", errors="replace")
    docs_dir = DEVKIT_ROOT / "docs"
    docs_index = docs_dir / "README.md"
    orphans: list[str] = []
    if docs_index.is_file():
        if "docs/README.md" not in readme_txt:
            orphans.append("docs/README.md (not linked from README.md)")
        index_txt = docs_index.read_text(encoding="utf-8", errors="replace")
        for doc in sorted(docs_dir.rglob("*.md")):
            if doc == docs_index:
                continue
            rel_repo = doc.relative_to(DEVKIT_ROOT).as_posix()
            rel_docs = doc.relative_to(docs_dir).as_posix()
            if rel_docs not in index_txt and rel_repo not in index_txt:
                orphans.append(rel_repo)
    elif docs_dir.is_dir():
        for doc in sorted(docs_dir.rglob("*.md")):
            rel = doc.relative_to(DEVKIT_ROOT).as_posix()
            if rel not in readme_txt:
                orphans.append(rel)
    return orphans


def check_facts() -> list[str]:
    problems: list[str] = []
    docs = active_docs()

    # 1. Verify QEMU scenario count consistency against tools/verify_qemu.py
    vq_path = DEVKIT_ROOT / "tools" / "verify_qemu.py"
    if vq_path.is_file():
        vq_txt = vq_path.read_text(encoding="utf-8", errors="replace")
        nums = [int(n) for n in TEST_CASE_RE.findall(vq_txt[:3000])]
        expected_scenarios = max(nums) if nums else 14
        if expected_scenarios >= 14:
            stale_targets = list(docs) + [DEVKIT_ROOT / "tools" / "build_devkit.py"]
            for p in stale_targets:
                if not p.is_file():
                    continue
                txt = p.read_text(encoding="utf-8", errors="replace")
                if re.search(r"11[-\s]*Scenario|11\s*场景|11\s*组", txt, re.I):
                    problems.append(
                        f"{p.relative_to(DEVKIT_ROOT)} still references stale 11-scenario count "
                        f"(verify_qemu.py runs {expected_scenarios} scenarios)"
                    )

    # 2. Anti-drift checks for retired facts across all active docs
    retired_patterns = (
        (r"5,144\s*B", "stale Safe-Updater v2.0 gate size 5,144 B (current v2.2 is 5,384 B)"),
        (r"5,224\s*B", "stale Safe-Updater v2.1 gate size 5,224 B (current v2.2 is 5,384 B)"),
        (r"1,965,682\s*B", "stale Safe-Updater v2.0 protected size 1,965,682 B (current v2.2 is 52 regions / 1,995,604 B)"),
        (r"1,965,678\s*B", "stale Safe-Updater v2.1 protected size 1,965,678 B (current v2.2 is 52 regions / 1,995,604 B)"),
        (r"S99-s5netd", "retired rootfs1 init script 'S99-s5netd' (replaced by S99-s5ldr + S5BD hot-load)"),
        (r"gen_font_pack\.py|3,755\+", "stale 2-bit TTF font pack reference (Core now uses native official FDL vector font)"),
        (r"自定义控制面板", "stale UI menu entry name '自定义控制面板' (current entry name is 'Luminol')"),
        (r"零堆分配", "stale '零堆分配' rule (Core now provides 16 MiB managed DRAM heap via api->heap_alloc/heap_free)"),
        (r"1,268\s*KiB|1,268\s*KB", "stale 1,268 KiB plugin arena total (current 3-seg arena is 1,012 KiB = 392K + 512K + 108K after 256K devlink_stage)"),
    )
    # Normative-only anti-drift checks (exempt historical records under docs/design/)
    normative_retired = (
        (r"\bS5P1\b", "stale ABI v2 magic 'S5P1' (current ABI v3 magic is 'S5P3')"),
        (r"\bs5_plugin_init\b", "stale ABI v2 entrypoint 's5_plugin_init' (current ABI v3 uses s5_plugin_entry() -> on_register)"),
        (r"4\.92\s*Mi?B", "stale PB3 fallback size '4.92 MiB' (current SSOT size is 4.53 MiB @ 0x07A60000)"),
        (r"44,?100\s*Hz", "incorrect audio sample rate 44,100 Hz (DC-S5 native PCM audio is 48,000 Hz)"),
        (r"\bBearSSL\b", "retired TLS library 'BearSSL' (lumixlab uses freestanding RFC 8439 + P-256 TLS 1.2)"),
        (r"\bplg_list\b", "nonexistent netssh command 'plg_list' (use 'status' or 'mods')"),
        (r"0x08AB6398[^\n]{0,40}(?:tick|SYSTIM|毫秒|1\s*ms|中断嵌套)", "misidentified 0x08AB6398 (1 ms SYSTIM tick is 0x08AB6394; 0x08AB6398 is ThreadX _tx_thread_preempt_disable; real per-core IRQ nesting depth is 0x000209C0[0..2])"),
        (r"twai_sem[^\n]{0,60}-31\b", "incorrect twai_sem timeout code -31 (real uITRON 4.0 E_TMOUT from 0x0677BACC mvn r4,#0x31 is -50)"),
        (r"0x066C1958[^\n]{0,40}(?:机型码|model_id)", "misidentified 0x066C1958 as model_id (0x066C1958 is gui_get_screen_state reading OSDMD 0x08A9288C; real MC801 getter is 0x067FF130)"),
        (r"0x00F00140[^\n]{0,30}(?:缓冲|VA)", "misidentified 0x00F00140 as a shared buffer VA (it is packed {u16 width=320, u16 height=240} in koutei DYC0 header)"),
        (r"(?:49|53|55)\s*(?:个|区间)[^\n]{0,12}(?:保护区|红线|防火墙)|(?:49|55)\s*保护区", "stale runtime redline count (current S5_PROTECTED_RANGE_COUNT is 68 = 66 firmware/kernel + Safe-Updater v2.2 gate + Stage-1 loader)"),
        (r"48\s*个[^\n]{0,18}核心保护区|48\s*保护区", "stale Safe-Updater v2.1 protected region count 48 (current v2.2 has 52 protected regions / 1,995,604 B)"),
        (r"Zero-FPU\s*默认红线|默认[^\n]{0,8}禁[^\n]{0,8}浮点|严禁[^\n]{0,12}(?:生成\s*VFP|VFP/NEON\s*指令|浮点指令)", "retired Zero-FPU default myth for Core/plugins (DC-S5 RTOS saves VFPv4-D32 + NEONv2 in softfp; only Stage-1 Loader and s5_sae.ko stay Zero-FPU)"),
    )
    for p in docs:
        rel_posix = p.relative_to(DEVKIT_ROOT).as_posix()
        txt = p.read_text(encoding="utf-8", errors="replace")
        for pat, desc in retired_patterns:
            if re.search(pat, txt):
                problems.append(f"{rel_posix} contains {desc}")
        if not rel_posix.startswith("docs/design/"):
            for pat, desc in normative_retired:
                if re.search(pat, txt):
                    problems.append(f"{rel_posix} contains {desc}")

    # 2B. Ensure docs/reference/memory-map.md stays synchronized with sdk/include/s5_memmap.h
    mm_doc = DEVKIT_ROOT / "docs" / "reference" / "memory-map.md"
    if mm_doc.is_file():
        mm_txt = mm_doc.read_text(encoding="utf-8", errors="replace")
        for anchor in ("0x070DD000", "0x07100000", "0x071C0000", "0x07205000", "0x079FFFF8", "0x879FFFF8", "0x87A00000", "0x07A60000"):
            if anchor not in mm_txt:
                problems.append(f"docs/reference/memory-map.md missing SSOT anchor {anchor}")

    # 3. Ensure core build/sdkgen comments do not instruct stale non-8.3 S5_DEVKIT.BIN
    for rel in ("tools/build_devkit.py", "tools/sdkgen.py"):
        p = DEVKIT_ROOT / rel
        if p.is_file() and "S5_DEVKIT.BIN" in p.read_text(encoding="utf-8", errors="replace"):
            problems.append(f"{rel} still mentions stale non-8.3 filename S5_DEVKIT.BIN (should be S5_DK.BIN)")

    return problems


def run() -> tuple[str, str]:
    docs = active_docs()
    total, broken = check_links(docs)
    orphans = check_orphans()
    fact_issues = check_facts()
    issues: list[str] = []
    if broken:
        issues.append(f"{len(broken)} broken link(s): " + "; ".join(broken[:5]))
    if orphans:
        issues.append("orphan docs not in README.md: " + ", ".join(orphans))
    issues.extend(fact_issues)
    if issues:
        return "FAIL", " | ".join(issues)
    return "PASS", f"{len(docs)} docs, {total} links OK, 0 orphans, facts in sync"


def main() -> int:
    docs = active_docs()
    total, broken = check_links(docs)
    orphans = check_orphans()
    fact_issues = check_facts()
    print(f"docs scanned : {len(docs)}")
    print(f"links checked: {total}  broken: {len(broken)}")
    for b in broken:
        print(f"  [BROKEN] {b}")
    print(f"orphan docs  : {len(orphans)}")
    for o in orphans:
        print(f"  [ORPHAN] {o}")
    print(f"fact issues  : {len(fact_issues)}")
    for f in fact_issues:
        print(f"  [DRIFT ] {f}")
    if broken or orphans or fact_issues:
        print("[FAIL] Documentation integrity check failed")
        return 1
    print("[PASS] Documentation integrity check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
