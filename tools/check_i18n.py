#!/usr/bin/env python3
"""Static i18n verification gate for Luminol (TRANSLATION(key, lang_id, text)).

Verifies across core/, sdk/include/, sdk/src/, and plugins/:
  1. Every declared translation key has BOTH S5_LANG_ZH and S5_LANG_EN entries.
  2. Zero duplicate (key, lang_id) entries across the codebase (prevents collisions).
  3. Zero empty keys or empty translated strings.
  4. Every file declaring TRANSLATION() entries invokes table registration; array
     count stays within S5_TR_MAX_TABLES (32) and S5_TR_MAX_PER_TABLE (1024).
  5. Multiline strings AND dialog .message / .title / .btn_left / .btn_right keys
     fit exact Core UI byte & 4-line x 652 px FDL vector layout budgets.
  6. Static toast keys (including ternary expressions) fit S5_UI_TOAST_MAX (47 B).
  7. Every static key literal passed to s5_ui_tr / s5_ui_tr_lang / S5_UI_TR /
     S5_API_TR / ->tr / ->ui_tr or using a registered namespace prefix exists
     in the declared TRANSLATION() tables (catches typos at build time).
  8. Zero legacy packed-string macros (S5_TR / S5_UI_L / S5_API_L).
"""
from __future__ import annotations

import re
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

S5_TR_MAX_TABLES = 32
S5_TR_MAX_PER_TABLE = 1024
S5_UI_TOAST_MAX_BYTES = 47
S5_UI_DIALOG_TITLE_MAX_BYTES = 47
S5_UI_DIALOG_MSG_MAX_BYTES = 159
S5_UI_DIALOG_BTN_MAX_BYTES = 23
S5_UI_DIALOG_LINE_MAX_PX = 652

# Exact 32 px FDL ASCII glyph widths from sdk/src/s5_ui_render.c (s_ascii_w32)
S_ASCII_W32 = (
    10, 10, 13, 20, 19, 27, 23,  8, 12, 12, 16, 20, 10, 12, 10, 13,
    19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 10, 10, 20, 20, 20, 18,
    29, 22, 22, 22, 23, 20, 19, 24, 23, 10, 17, 22, 19, 27, 23, 25,
    21, 25, 22, 21, 20, 23, 21, 29, 21, 20, 20, 12, 13, 12, 18, 18,
    11, 18, 19, 17, 19, 18, 12, 19, 19,  9,  9, 18,  9, 28, 19, 19,
    19, 19, 13, 16, 12, 19, 17, 25, 17, 17, 16, 13, 10, 13, 20,
)


def measure_char_px(ch: str, sz: int = 32) -> int:
    cp = ord(ch)
    if 0x20 <= cp <= 0x7E:
        return (S_ASCII_W32[cp - 0x20] * sz + 16) >> 5
    if cp >= 0x2E80:
        return sz
    return (sz * 18 + 16) >> 5


def layout_dialog_lines(
    msg: str, max_w: int = S5_UI_DIALOG_LINE_MAX_PX, max_lines: int = 4
) -> tuple[list[tuple[str, int]], bool]:
    """Exact simulation of ui_dialog_layout_lines() from sdk/src/s5_ui_render.c."""
    lines: list[tuple[str, int]] = []
    i = 0
    n = len(msg)
    overflowed = False
    while i < n and len(lines) < max_lines:
        cx = 0
        buf: list[str] = []
        while i < n and msg[i] != "\n":
            if msg[i] == "\r":
                i += 1
                continue
            adv = measure_char_px(msg[i], 32)
            if cx > 0 and cx + adv > max_w and len(lines) + 1 < max_lines:
                break
            cx += adv
            buf.append(msg[i])
            i += 1
        lines.append(("".join(buf), cx))
        if cx > max_w:
            overflowed = True
        if i < n and msg[i] == "\n":
            i += 1
    if i < n:
        overflowed = True
    return lines, overflowed


def strip_c_comments(src: str) -> str:
    """Replace C block and line comments with spaces, preserving string literals & newlines."""
    out: list[str] = []
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c == '"':
            out.append(c)
            i += 1
            while i < n:
                ch = src[i]
                out.append(ch)
                i += 1
                if ch == '\\' and i < n:
                    out.append(src[i])
                    i += 1
                elif ch == '"':
                    break
        elif c == "'":
            out.append(c)
            i += 1
            while i < n:
                ch = src[i]
                out.append(ch)
                i += 1
                if ch == '\\' and i < n:
                    out.append(src[i])
                    i += 1
                elif ch == "'":
                    break
        elif c == '/' and i + 1 < n and src[i + 1] == '/':
            i += 2
            while i < n and src[i] != '\n':
                i += 1
        elif c == '/' and i + 1 < n and src[i + 1] == '*':
            i += 2
            while i + 1 < n and not (src[i] == '*' and src[i + 1] == '/'):
                if src[i] == '\n':
                    out.append('\n')
                i += 1
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def decode_c_string_literal(raw_parts: str) -> str | None:
    """Decode one or more adjacent C string literals into a UTF-8 Python str."""
    raw_bytes = bytearray()
    found_part = False
    i = 0
    n = len(raw_parts)
    while i < n:
        while i < n and raw_parts[i].isspace():
            i += 1
        if i >= n:
            break
        if raw_parts[i] != '"':
            return None
        found_part = True
        i += 1
        while i < n and raw_parts[i] != '"':
            if raw_parts[i] == '\\' and i + 1 < n:
                esc = raw_parts[i + 1]
                if esc == 'n':
                    raw_bytes.append(0x0A)
                    i += 2
                elif esc == 'r':
                    raw_bytes.append(0x0D)
                    i += 2
                elif esc == 't':
                    raw_bytes.append(0x09)
                    i += 2
                elif esc in ('"', "'", '\\'):
                    raw_bytes.append(ord(esc))
                    i += 2
                elif esc == 'x':
                    j = i + 2
                    while j < n and j < i + 4 and raw_parts[j] in "0123456789abcdefABCDEF":
                        j += 1
                    if j == i + 2:
                        return None
                    raw_bytes.append(int(raw_parts[i + 2 : j], 16) & 0xFF)
                    i = j
                else:
                    raw_bytes.extend(esc.encode("utf-8"))
                    i += 2
            else:
                raw_bytes.extend(raw_parts[i].encode("utf-8"))
                i += 1
        if i >= n or raw_parts[i] != '"':
            return None
        i += 1
    if not found_part:
        return None
    try:
        return raw_bytes.decode("utf-8")
    except UnicodeDecodeError:
        return None


def split_c_args(arg_str: str) -> list[str]:
    """Split comma-separated macro/call arguments respecting string literals and parens."""
    args: list[str] = []
    cur: list[str] = []
    depth = 0
    in_str = False
    i = 0
    n = len(arg_str)
    while i < n:
        c = arg_str[i]
        if in_str:
            cur.append(c)
            if c == '\\' and i + 1 < n:
                i += 1
                cur.append(arg_str[i])
            elif c == '"':
                in_str = False
        else:
            if c == '"':
                in_str = True
                cur.append(c)
            elif c == '(':
                depth += 1
                cur.append(c)
            elif c == ')':
                depth -= 1
                cur.append(c)
            elif c == ',' and depth == 0:
                args.append("".join(cur).strip())
                cur = []
            else:
                cur.append(c)
        i += 1
    tail = "".join(cur).strip()
    if tail:
        args.append(tail)
    return args


def find_calls(src: str, pattern: str) -> list[tuple[int, str]]:
    """Find all calls matching regex pattern ending at '(' returning (line_no, raw_args)."""
    results: list[tuple[int, str]] = []
    pat = re.compile(pattern)
    pos = 0
    n = len(src)
    while True:
        m = pat.search(src, pos)
        if not m:
            break
        line_start = src.rfind('\n', 0, m.start()) + 1
        if src[line_start : m.start()].lstrip().startswith("#define"):
            pos = m.end()
            continue
        line_no = src.count('\n', 0, m.start()) + 1
        i = m.end()
        depth = 1
        in_str = False
        while i < n and depth > 0:
            c = src[i]
            if in_str:
                if c == '\\' and i + 1 < n:
                    i += 2
                    continue
                if c == '"':
                    in_str = False
            else:
                if c == '"':
                    in_str = True
                elif c == '(':
                    depth += 1
                elif c == ')':
                    depth -= 1
                    if depth == 0:
                        break
            i += 1
        results.append((line_no, src[m.end() : i]))
        pos = i + 1
    return results


def main() -> int:
    scan_files: list[Path] = []
    for sub in ("core", "sdk/include", "sdk/src", "plugins"):
        base = ROOT / sub
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if p.suffix in (".c", ".h") and p.is_file():
                scan_files.append(p)

    errors: list[str] = []
    # key -> { lang -> (rel_path, line_no, text) }
    registry: dict[str, dict[str, tuple[str, int, str]]] = defaultdict(dict)
    table_counts: dict[str, int] = defaultdict(int)
    file_key_order: dict[str, list[tuple[int, str]]] = defaultdict(list)
    total_table_arrays = 0
    file_stripped: dict[Path, str] = {}

    legacy_pat = re.compile(
        r"\b(S5_TR|S5_UI_L|S5_API_L|s5_tr_copy|s5_tr_cat|s5_tr_pick|"
        r"s5_tr_resolve_span|s5_ui_tr_pick|s5_ui_get_page_title_buf)\s*\("
    )
    table_decl_re = re.compile(r"\bS5TrEntry\s+[A-Za-z_][A-Za-z0-9_]*\s*\[\s*\]\s*=")
    reg_call_re = re.compile(
        r"\b(?:S5_UI_REG_TR|S5_API_REG_TR|s5_ui_svc_reg_tr|s5_api_reg_tr|"
        r"s5_ui_register_translations|ui_register_translations_owned|"
        r"register_translations|ui_register_translations)\s*\("
    )

    for path in scan_files:
        rel = str(path.relative_to(ROOT))
        raw = path.read_text(encoding="utf-8")
        clean = strip_c_comments(raw)
        file_stripped[path] = clean

        # 1. Forbid legacy macros (everywhere including sdk/include)
        for m in legacy_pat.finditer(clean):
            ln = clean.count('\n', 0, m.start()) + 1
            errors.append(
                f"{rel}:{ln}: legacy i18n symbol '{m.group(1)}()' is forbidden; use TRANSLATION() + key lookup"
            )

        # 2. Parse TRANSLATION(key, lang_id, text) and S5_TRANSLATION(...) in source-line order
        for ln, raw_args in find_calls(clean, r"\b(?:S5_)?TRANSLATION\s*\("):
            args = split_c_args(raw_args)
            if len(args) != 3:
                errors.append(f"{rel}:{ln}: TRANSLATION() expects 3 arguments, got {len(args)}")
                continue
            key = decode_c_string_literal(args[0])
            lang = args[1].strip()
            text = decode_c_string_literal(args[2])
            if key is None or key == "":
                errors.append(f"{rel}:{ln}: invalid or empty translation key: {args[0]}")
                continue
            if text is None or text == "":
                errors.append(f"{rel}:{ln}: invalid or empty translation text for key '{key}' ({lang})")
                continue
            if lang in registry[key]:
                prev_rel, prev_ln, _ = registry[key][lang]
                errors.append(
                    f"{rel}:{ln}: duplicate ({key}, {lang}) — already declared at {prev_rel}:{prev_ln}"
                )
                continue
            registry[key][lang] = (rel, ln, text)
            table_counts[rel] += 1
            file_key_order[rel].append((ln, key))

        if table_counts.get(rel, 0) > 0:
            arr_cnt = len(table_decl_re.findall(clean))
            total_table_arrays += max(arr_cnt, 1)
            if not reg_call_re.search(clean):
                errors.append(
                    f"{rel}: declares {table_counts[rel]} TRANSLATION() entries but never registers its table"
                )
            # Enforce ascending UTF-8 byte order so every built-in table hits O(log N) binary search
            ordered = file_key_order[rel]
            for idx in range(1, len(ordered)):
                prev_ln, prev_k = ordered[idx - 1]
                cur_ln, cur_k = ordered[idx]
                if prev_k.encode("utf-8") > cur_k.encode("utf-8"):
                    errors.append(
                        f"{rel}:{cur_ln}: key '{cur_k}' out of ascending order after '{prev_k}' (line {prev_ln}); "
                        f"keep built-in S5TrEntry tables sorted for O(log N) lookup"
                    )
                    break

    # 3. Enforce key naming convention:
    #    - Core / SDK keys MUST use "CORE.<key>"
    #    - Plugin keys MUST use "<short_plugin_name>.<key>" (2-8 lowercase [a-z0-9_],
    #      never CORE./core., one unique prefix per plugin file, zero cross-plugin collisions)
    core_key_re = re.compile(r"^CORE\.[a-z0-9_.-]+$")
    plg_key_re = re.compile(r"^([a-z][a-z0-9_]{1,7})\.[a-z0-9_.-]+$")
    file_prefixes: dict[str, set[str]] = defaultdict(set)
    prefix_owner: dict[str, str] = {}
    for key, langs in sorted(registry.items()):
        sample_rel, sample_ln, _ = next(iter(langs.values()))
        if sample_rel.startswith(("core/", "sdk/")):
            if not core_key_re.match(key):
                errors.append(
                    f"{sample_rel}:{sample_ln}: Core/SDK key '{key}' MUST follow 'CORE.<key>' naming convention"
                )
        elif sample_rel.startswith("plugins/"):
            m = plg_key_re.match(key)
            if not m or m.group(1).lower() == "core":
                errors.append(
                    f"{sample_rel}:{sample_ln}: plugin key '{key}' MUST follow '<short_plugin_name>.<key>' "
                    f"(2-8 lowercase chars, never CORE./core.)"
                )
            else:
                pfx = m.group(1)
                file_prefixes[sample_rel].add(pfx)
                prev_owner = prefix_owner.get(pfx)
                if prev_owner and prev_owner != sample_rel:
                    errors.append(
                        f"{sample_rel}:{sample_ln}: plugin prefix '{pfx}.' collides with {prev_owner}"
                    )
                else:
                    prefix_owner[pfx] = sample_rel
    for rel, pfxs in sorted(file_prefixes.items()):
        if len(pfxs) > 1:
            errors.append(
                f"{rel}: plugin declares multiple translation prefixes {sorted(pfxs)} — must use ONE '<short_plugin_name>.'"
            )

    # 3b. Check table count budgets
    if total_table_arrays > S5_TR_MAX_TABLES:
        errors.append(
            f"Total translation tables ({total_table_arrays}) exceeds S5_TR_MAX_TABLES ({S5_TR_MAX_TABLES})"
        )
    for rel, cnt in sorted(table_counts.items()):
        if cnt > S5_TR_MAX_PER_TABLE:
            errors.append(f"{rel}: {cnt} entries exceeds S5_TR_MAX_PER_TABLE ({S5_TR_MAX_PER_TABLE})")

    # 4. Enforce mandatory ZH + EN completeness and multiline dialog budgets
    prefixes: set[str] = set()
    for key, langs in sorted(registry.items()):
        if "." in key:
            prefixes.add(key.split(".", 1)[0] + ".")
        if "S5_LANG_ZH" not in langs:
            any_rel, any_ln, _ = next(iter(langs.values()))
            errors.append(f"{any_rel}:{any_ln}: key '{key}' is missing S5_LANG_ZH translation")
        if "S5_LANG_EN" not in langs:
            any_rel, any_ln, _ = next(iter(langs.values()))
            errors.append(f"{any_rel}:{any_ln}: key '{key}' is missing S5_LANG_EN translation")

        for lang, (rel, ln, text) in langs.items():
            if "\n" in text:
                utf8_len = len(text.encode("utf-8"))
                if utf8_len > S5_UI_DIALOG_MSG_MAX_BYTES:
                    errors.append(
                        f"{rel}:{ln}: multiline key '{key}' ({lang}) is {utf8_len} B > {S5_UI_DIALOG_MSG_MAX_BYTES} B"
                    )
                laid_out, overflowed = layout_dialog_lines(text)
                if overflowed:
                    errors.append(
                        f"{rel}:{ln}: multiline key '{key}' ({lang}) overflows 4-line x {S5_UI_DIALOG_LINE_MAX_PX}px "
                        f"dialog box (lines={[(l, px) for l, px in laid_out]})"
                    )

    # 5. Cross-check lookup calls, toast calls (incl. ternary), dialog fields, and namespaced literals
    str_lit_re = re.compile(r'"((?:[^"\\]|\\.)*)"')
    dialog_field_re = re.compile(
        r'\.(title|message|btn_left|btn_right)\s*=\s*([^,;}\n]+)'
    )
    key_lit_re = re.compile(r'"([A-Za-z][A-Za-z0-9_]*\.[a-z0-9_.-]+)"')
    ignore_exts = (
        ".s5p", ".bin", ".txt", ".cfg", ".log", ".lut", ".cube", ".raw", ".jpg", ".dng",
        ".ko", ".sh", ".py", ".c", ".h", ".upd", ".dat", ".png", ".bmp",
    )

    def check_dialog_key(k: str, field: str, src_rel: str, src_ln: int) -> None:
        if k not in registry:
            return
        for lang, (krel, kln, text) in registry[k].items():
            blen = len(text.encode("utf-8"))
            if field == "title" and blen > S5_UI_DIALOG_TITLE_MAX_BYTES:
                errors.append(
                    f"{krel}:{kln}: dialog .title key '{k}' ({lang}, used at {src_rel}:{src_ln}) "
                    f"is {blen} B > {S5_UI_DIALOG_TITLE_MAX_BYTES} B"
                )
            elif field in ("btn_left", "btn_right") and blen > S5_UI_DIALOG_BTN_MAX_BYTES:
                errors.append(
                    f"{krel}:{kln}: dialog .{field} key '{k}' ({lang}, used at {src_rel}:{src_ln}) "
                    f"is {blen} B > {S5_UI_DIALOG_BTN_MAX_BYTES} B"
                )
            elif field == "message":
                if blen > S5_UI_DIALOG_MSG_MAX_BYTES:
                    errors.append(
                        f"{krel}:{kln}: dialog .message key '{k}' ({lang}, used at {src_rel}:{src_ln}) "
                        f"is {blen} B > {S5_UI_DIALOG_MSG_MAX_BYTES} B"
                    )
                laid_out, overflowed = layout_dialog_lines(text)
                if overflowed:
                    errors.append(
                        f"{krel}:{kln}: dialog .message key '{k}' ({lang}, used at {src_rel}:{src_ln}) "
                        f"overflows 4-line x {S5_UI_DIALOG_LINE_MAX_PX}px dialog box"
                    )

    for path, clean in file_stripped.items():
        rel = str(path.relative_to(ROOT))
        if rel.startswith("sdk/include/"):
            continue

        # 5a. All explicit translation lookups (incl. vtable ->tr / ->ui_tr & ternary args)
        for ln, raw_args in find_calls(clean, r"\b(?:S5_UI_TR|S5_API_TR)\s*\("):
            args = split_c_args(raw_args)
            if len(args) < 2:
                continue
            for m in str_lit_re.finditer(args[1]):
                k = m.group(1)
                if k and k not in registry:
                    errors.append(f"{rel}:{ln}: lookup references undeclared translation key '{k}'")

        for ln, raw_args in find_calls(
            clean, r"(?:\b(?:s5_ui_tr|s5_ui_tr_lang)|->\s*(?:tr|ui_tr))\s*\("
        ):
            args = split_c_args(raw_args)
            if not args:
                continue
            for m in str_lit_re.finditer(args[0]):
                k = m.group(1)
                if k and k not in registry:
                    errors.append(f"{rel}:{ln}: lookup references undeclared translation key '{k}'")

        # 5b. All toast calls (incl. ternary first arg)
        for ln, raw_args in find_calls(
            clean, r"(?:\bs5_ui_toast|->\s*(?:toast|ui_toast))\s*\("
        ):
            args = split_c_args(raw_args)
            if not args:
                continue
            for m in str_lit_re.finditer(args[0]):
                k = m.group(1)
                if k in registry:
                    for lang, (krel, kln, text) in registry[k].items():
                        blen = len(text.encode("utf-8"))
                        if blen > S5_UI_TOAST_MAX_BYTES:
                            errors.append(
                                f"{krel}:{kln}: toast key '{k}' ({lang}, used at {rel}:{ln}) "
                                f"is {blen} B > {S5_UI_TOAST_MAX_BYTES} B: {text!r}"
                            )

        # 5c. Dialog struct fields (.title / .message / .btn_left / .btn_right)
        for m in dialog_field_re.finditer(clean):
            field = m.group(1)
            rhs = m.group(2)
            ln = clean.count('\n', 0, m.start()) + 1
            for sm in str_lit_re.finditer(rhs):
                check_dialog_key(sm.group(1), field, rel, ln)

        # 5d. All string literals starting with a registered translation namespace prefix
        for m in key_lit_re.finditer(clean):
            k = m.group(1)
            if any(k.endswith(ext) for ext in ignore_exts):
                continue
            pfx = k.split(".", 1)[0] + "."
            if (pfx in prefixes or pfx.lower() == "core.") and k not in registry:
                if "%" in k or "/" in k or "\\" in k:
                    continue
                ln = clean.count('\n', 0, m.start()) + 1
                errors.append(f"{rel}:{ln}: undeclared key '{k}' under translation namespace '{pfx}'")

    if errors:
        print(f"[FAIL] check_i18n: {len(errors)} issue(s) found:", file=sys.stderr)
        for e in errors[:60]:
            print(f"  - {e}", file=sys.stderr)
        if len(errors) > 60:
            print(f"  ... and {len(errors) - 60} more", file=sys.stderr)
        return 1

    total_entries = sum(len(v) for v in registry.values())
    print(
        f"[PASS] check_i18n: {len(registry)} keys ({total_entries} TRANSLATION entries) "
        f"across {total_table_arrays} tables — 100% ZH+EN complete, 0 duplicates, 0 overflows"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
