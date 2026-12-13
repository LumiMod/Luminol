# Task: translate Luminol's on-screen menu text to English

## What this is

`LumiMod/Luminol` (this repo) is a feature add-on for the Panasonic Lumix
DC-S5 camera. Its 18 plugin files, under `plugins/*.c`, each draw their own
settings menu on the camera's screen using calls like `gfx_draw_text(...)`.
All of that on-screen text is currently hardcoded in Chinese. The job is to
translate **only that on-screen text** to English, leaving everything else
in the files completely untouched.

Do this one plugin file at a time, in this exact order (smallest first, so
mistakes are cheap to catch early):

1. `plugins/dualiso.c` (8 strings)
2. `plugins/burst.c` (18 strings)
3. `plugins/hdrgm.c` (17 strings)
4. `plugins/sd_fix.c` (13 strings)
5. `plugins/cinhud.c` (20 strings)
6. `plugins/shutoff.c` (21 strings)
7. `plugins/neontst.c` (22 strings)
8. `plugins/lidareye.c` (22 strings)
9. `plugins/wfm.c` (31 strings)
10. `plugins/netssh.c` (32 strings)
11. `plugins/menu_bg.c` (28 strings)
12. `plugins/v_patch.c` (41 strings)
13. `plugins/lut17.c` (55 strings)
14. `plugins/sfx.c` (63 strings)
15. `plugins/lumixlab.c` (68 strings)
16. `plugins/flash.c` (195 strings — by far the biggest, do it last)

Finish one file, run its verification (below), then move to the next.
**Do not start file N+1 until file N passes verification.**

## Exactly what counts as "on-screen text" to translate

A C string literal — text between double quotes, like `"关闭"` — **that
contains at least one Chinese character**, AND that is passed as an argument
to one of these functions (directly, or stored in a `static const char *`
array that's later passed to one of them):

- `gfx_draw_text(...)`, `s5_ui_gfx_draw_text(...)`
- `lut17_draw_text_trunc(...)` (only appears in `lut17.c`)
- any function whose name contains `_render`, `_draw`, or `_hud_render`
- a `title`, `label`, `name`, or `desc` field inside a struct literal used to
  register a menu item (e.g. `.title = "开启"`, `{ .name = "强度" }`)

## What to NEVER touch, even if it looks related

- **Anything inside a `/* ... */` or `// ...` comment.** Comments describe
  verified hardware addresses and firmware behavior; mistranslating or
  "cleaning up" a comment can mislead whoever reads the code next, even
  though it changes nothing the camera runs.
- **Any hex number, memory address, or struct field name** (e.g.
  `0x064A847C`, `wait_vds`, `VA_BURST_WAIT_VD_CALL`). Never rename, reformat,
  or "fix" these even if they look like they could read better.
- **Any string that is pure ASCII with no Chinese in it already** — leave it
  exactly as-is.
- **Log file strings written to `A:\*.LOG` files** (e.g. `BURST.LOG` content)
  — these are developer diagnostic logs read on a computer, not on-camera
  menu text. If a string is built for a log file and happens to contain
  Chinese, leave it in Chinese; ask if genuinely unsure which category a
  specific string falls into, rather than guessing.
- **Format specifiers** (`%d`, `%u`, `%s`, `%.1f`, etc.) and any `\n` /
  `\t` inside a string — keep them in the exact same position relative to
  the surrounding text's meaning.

## How to translate each string

- Natural, concise English — not a word-for-word literal translation. Match
  the tone of an English camera menu (e.g. "Off" / "On" / "Auto", short
  labels, plain short sentences for descriptions).
- **Keep it roughly the same length as the original, or shorter.** Chinese
  characters are visually wider than Latin letters on this camera's font, so
  a same-length English translation already has some safety margin — but an
  English sentence that's twice as long as the Chinese one risks getting cut
  off on screen. If in doubt, prefer the shorter, plainer phrasing.
- Where a short status word repeats across many strings (关闭/开启/自动 etc.),
  translate it the same way every time it means the same thing: 关闭 → "Off",
  开启 → "On", 自动 → "Auto". Consistency matters more than finding a fancier
  synonym each time.
- Leave any English words, model numbers, or brand names already inside a
  Chinese string exactly as they are (e.g. `"开启 (全速 6.66fps)"` → `"On
  (Full-speed 6.66fps)"` — only the Chinese part changes).

## Example of the kind of edit to make

Before:
```c
static const char *const DISO_LABELS[3] = { "自动切换", "锁定低增益", "锁定高增益" };
```
After:
```c
static const char *const DISO_LABELS[3] = { "Auto", "Lock Low Gain", "Lock High Gain" };
```
Nothing else on that line, or anywhere else in the file, changes.

## After finishing each file, verify it before moving on

Run these two checks from the repository root (`research/upstream/LumiMod-Luminol/`):

```bash
# 1. Confirm zero Chinese characters remain in the file you just edited
grep -cP '[\x{4e00}-\x{9fff}]' plugins/<file>.c
# Must print 0. If it prints anything else, you missed a string or left one
# inside a comment that should have stayed — check which, then re-run.

# 2. Confirm the file still has the exact same number of lines as before
#    your edit (a translation should never add or remove lines)
wc -l plugins/<file>.c
```

If a compiler is available (`arm-none-eabi-gcc` or `clang` with the
`armv7-none-eabi` target), also try compiling just that one file to catch any
accidentally broken string syntax (an unescaped quote, etc.):

```bash
arm-none-eabi-gcc --target=armv7-none-eabi -mcpu=cortex-a7 -mthumb -mno-movt \
  -mfpu=none -mfloat-abi=soft -ffreestanding -fno-builtin -fsyntax-only \
  -I sdk/include -I plugins plugins/<file>.c
```
If no such compiler is available, skip this step — it's a bonus check, not
required. The two checks above (grep count, line count) are the required
ones for every file.

## When all 16 files are done

Report back: for each file, the result of the "zero CJK" grep check and the
line-count comparison (before vs. after). Don't `git commit` or `git push` —
leave the working tree as edited files for review.
