# Handover: Luminol English UI translation + build/install runbook

Written 2026-12-12 by the previous agent (Copilot SDK in VS Code) for handover
to the next agent. Read this file first, then follow
`BUILD_AND_INSTALL.md` from section 5 onward. **Do not redo sections 0–4** —
they are done and verified (details below). **Do not `git commit` or
`git push`** unless the user explicitly asks.

Repo root (note the spaces in the path — quote it in shell commands):
`/home/adk/Projects/2026_Lumix Pluggin Project/research/upstream/LumiMod-Luminol`

---

## 1. What was done: English UI translation (16 files)

Followed `TRANSLATE_UI_TO_ENGLISH.md` exactly, in order, one file at a time,
verifying after each file (`grep -cP '[\x{4e00}-\x{9fff}]'` + `wc -l`).
Only on-screen strings were translated; comments, hex addresses,
identifiers, pure-ASCII strings, log-file strings, and format specifiers
were left untouched. 654 strings total. Line counts unchanged in every file.

| # | File | CJK after | Lines |
|---|------|-----------|-------|
| 1 | plugins/dualiso.c | 0 | 577 |
| 2 | plugins/burst.c | 0 | 578 |
| 3 | plugins/hdrgm.c | 0 | 1293 |
| 4 | plugins/sd_fix.c | 0 | 667 |
| 5 | plugins/cinhud.c | 3* | 942 |
| 6 | plugins/shutoff.c | 4* | 1321 |
| 7 | plugins/neontst.c | 1* | 913 |
| 8 | plugins/lidareye.c | 1* | 517 |
| 9 | plugins/wfm.c | 1* | 769 |
| 10 | plugins/netssh.c | 2* | 532 |
| 11 | plugins/menu_bg.c | 0 | 715 |
| 12 | plugins/v_patch.c | 6* | 1731 |
| 13 | plugins/lut17.c | 11* | 5865 |
| 14 | plugins/sfx.c | 0 | 1093 |
| 15 | plugins/lumixlab.c | 0 | 2208 |
| 16 | plugins/flash.c | 13* | 2874 |

\* Remaining CJK is **only inside `/* ... */` / `//` comments**, which the
instructions said to never touch. Every on-screen string is English.

### Two out-of-scope leftovers (NOT translated — not in the named file list)

These headers contain on-screen strings used by translated plugins. They were
deliberately left untouched. Translate only if the user asks:

- `plugins/burst_inc/s5_burst_logic.h:433` — `"尚未拍摄连拍"`, `:443` — `"原厂"`
- `plugins/vpatch_inc/vp_og3k.h:116-119` — `"关闭 (原厂)"`, `"仅 48p (NTSC)"`,
  `"仅 60p/50p"`, `"全开 48/50/60p"` (VP_OG3K_LABELS enum)

### Two later one-line fixes (build-related, already applied)

1. `plugins/spktr.c:1864` — `static const char HEX[16]` → `HEX[17]`.
   GCC 16.2 `-Werror=unterminated-string-initialization` rejected the
   original; behavior-identical (only indices 0–15 are read).
2. `plugins/cinhud.c:863` — L1 tab `"Recording HUD"` → `"Rec HUD"`.
   The long English title truncated to `"Recording …"` in the L1 rail, so
   the QEMU `allplg` test's DISP assertion failed (DISP correctly opens the
   full-text dialog for truncated items). Shortening fixed it.

Current `git diff --stat`: 17 files changed, 542 insertions / 542 deletions
(16 translated plugins + spktr.c fix; the cinhud.c label fix is inside the
cinhud.c diff). Untracked: `BUILD_AND_INSTALL.md`,
`TRANSLATE_UI_TO_ENGLISH.md`, `plugins/afboost.c`, `plugins/cinema.c`,
`plugins/hhrs96.c`, `plugins/livend.c` (the 4 new plugins, pre-existing).

---

## 2. Build & install runbook progress (`BUILD_AND_INSTALL.md`)

### Section 0 — verified ✓
- Official firmware `build/firmware_input/S5___V29.bin`
  SHA-256 `b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1`
  (matches runbook). Re-check before any rebuild.

### Section 1 — one-time setup ✓ DONE
- 1a: `arm-none-eabi-gcc 16.2.0` + `squashfs-tools 4.7.5` installed via pacman
  (user ran it; passwordless sudo is now enabled on this machine).
- 1b: `.venv` created in repo root; `capstone pyelftools pillow numpy`
  installed.
- 1c: `doctor.py` passes fully (see section 3 below).

### Section 2 — build ✓ SUCCEEDED
Command: `.venv/bin/python tools/build_devkit.py --official build/firmware_input/S5___V29.bin`
Result: `ALL 5/5 DEVKIT GATES PASSED`, `46/48 partitions 0-byte diff`,
Safe-Updater `SAFE TO FLASH` (FAIL=0/WARN=0). All 22 plugins compiled
(including the 4 new ones). One INFO note: optional WPA3-SAE binary not
found → `s5netd` falls back to stock WPA2-PSK (not a failure).
Outputs: `out/S5___V29_DEVKIT_NET.bin` (SHA-256
`a77d1d3e53f3fbd98081a357f9d25b150fc717f755a73e465b03702e0259eb85`),
`out/S5_DK.BIN`, `out/mods/` (22 `.s5p` + `LIST.TXT`).

### Section 3 — mandatory verification ✓ ALL FOUR PASSED
1. `build_devkit.py --mod-only --sanitize-host` — PASS
2. `doctor.py` — PASS (12 PASS, 0 FAIL; QEMU is stock 11.1.3, L2 only)
3. `check_docs.py` — PASS (270 links, 0 broken)
4. `run_qemu_suite.py --only allplg` — PASS (after the `Rec HUD` fix).
   Co-loads the **18 built-in plugins**, all `status=0 rc=0`, `failed=0`.
   **Caveat:** the 4 new plugins (`cinema`, `livend`, `hhrs96`, `afboost`)
   are NOT in the `allplg` list — they compiled cleanly (Gate 3) and are
   staged on the SD card, but QEMU did not individually exercise them.

### Section 4 — SD card staging ✓ DONE
Staged to `/run/media/adk/SDCARD` (59.5G exFAT) via
`deploy_sd.py stage-first-flash`. Contents: `S5___V30.BIN`, `S5_DK.BIN`,
`MODS/` (22 `.s5p` + `LIST.TXT`). Read-back verified, synced.
**The card still needs safe ejection before use** (it was left mounted).

### Section 5 — physical camera steps ⏸️ NOT STARTED (waiting on human)
No camera was detected on USB and no second (rescue) SD card was present.
Stopped at **step 1 [HUMAN]**. Remaining, in order (full detail in
`docs/user/install-and-rescue.md` — read it in full first):

1. **[HUMAN]** Camera USB service mode: dial Single, hold `AF-ON` + `PLAY`,
   power on, connect USB.
2. **[COMPUTER]** `python3 tools/s5_usb_deploy.py probe` — confirm genuine
   MC801 V2.90 before anything else.
3. **[COMPUTER]** `python3 tools/s5_usb_deploy.py backup-eeprom --out-dir ./my_s5_eeprom_backup`
   — **before anything else touches the camera.** Keep the backup off the SD
   card (different drive/cloud). This is the recovery path.
4. **[COMPUTER]** `python3 tools/s5_usb_deploy.py unlock-flash --backup-dir ./my_s5_eeprom_backup --confirm UNLOCK_S5_V29`
   — exact phrase required; volatile RAM only, nothing permanent yet.
5. **[HUMAN]** Unplug USB **without turning camera off**; insert the staged
   SD card (`/run/media/adk/SDCARD`, after safe eject) into slot 1.
6. **[HUMAN]** Menu → Setup (wrench) → Other → Version Display → Firmware
   Update. Confirm; wait for progress bar + auto-restart.
7. **[HUMAN]** Confirm Setup → Other now shows **"Luminol"** (replacing
   "Online Manual").

**Rescue card (do before step 1, needs a second SD card):**
`.venv/bin/python tools/deploy_sd.py make-rescue --official build/firmware_input/S5___V29.bin --target <rescue_mount>`
Recovery if anything goes wrong: rescue card in slot 1, hold `AF-ON` + `PLAY`,
dial Self-Timer, power on → restores 100% stock, no computer needed.

### Section 6 — after install (reference)
- Day-to-day: `deploy_sd.py sync-mods --target <card>`, swap card, power-cycle.
- Health check: `deploy_sd.py audit --target <card>`.
- Back to stock: delete `S5_DK.BIN` + `MODS/` from card (or pull card), restart.

### Section 7 — final report requirements
Report: build result + warnings; all 4 section-3 results with the 4 new
plugins' individual status called out; SD staging result; which physical
steps completed; whether the camera shows "Luminol". **Never claim hardware
testing unless the user confirms watching it on the real camera.**

---

## 3. Environment notes / gotchas

- Workspace path contains spaces — always quote paths in shell commands.
  QEMU's `configure` refuses spaced paths (`ERROR: main directory cannot
  contain spaces nor colons`); the custom `pvc03v` QEMU build
  (`./qemu/build_qemu.sh`) therefore does **not** work in-place. Stock
  `qemu-system-arm` 11.1.3 (pacman) is installed and suffices for the L2
  suites (`doctor.py` PASS, L2-only). L3 `pvc03v` full-chain testing would
  need a space-free copy of the tree — not attempted.
- Passwordless sudo is enabled on this machine.
- The permission gate in the previous environment repeatedly blocked
  retries after failures ("stop-and-wait"). If you hit similar blocks,
  give the user the exact terminal command instead of retrying blindly.
- Deliberately NOT attempted (per runbook section 0): 10-bit S&Q slow
  motion and real CinemaScope recording crop — both need undocumented
  firmware table research; do not guess.
- Nothing has been tested on real hardware. "Build succeeded" ≠ "works on
  camera". No `git commit`/`git push` has been run.
