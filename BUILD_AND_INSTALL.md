# Fallback runbook: build Luminol and install it on the real camera

This file is self-contained. If whoever is reading this has no other context
from the conversation that produced it, everything needed to go from "source
code" to "camera running Luminol" is below. Follow it top to bottom, in
order. Do not skip ahead.

**Read this whole file once before doing anything.** Several steps below
happen on the real camera and cannot be undone by re-running a script. Going
in with the full picture matters more than usual here.

## 0. What is already done, verified, and safe to build on

- All 16 of Luminol's own plugin files have had their on-screen Chinese text
  translated to English. Verified: zero Chinese characters remain in any
  string the camera would display, every file has the exact same line count
  before and after (541 lines changed, 541 changed back, net zero), and
  every file compiles with no new errors versus its original version.
- Four new plugin files were written and each compiles cleanly on its own:
  `plugins/cinema.c`, `plugins/livend.c`, `plugins/hhrs96.c`,
  `plugins/afboost.c`. They will be picked up automatically by the build (it
  globs `plugins/*.c` with no manifest to edit).
- **None of the above has been linked into a full build, run in an
  emulator, or tested on real hardware yet.** Compiling cleanly on its own
  is real evidence the code is structurally sound; it is not proof it is
  bug-free on a camera.
- Two features were deliberately **not** attempted:
  **10-bit S&Q slow motion** and a **real (not guide-line) CinemaScope
  recording crop**. Both would require discovering an undocumented slot in
  the camera's own internal video-format table — new firmware reverse
  engineering, not code-porting — and were left alone rather than guessed
  at. Do not attempt to add these two without doing that research properly
  first; a wrong guess in that specific table is the single highest-risk
  category of mistake for this whole project (it is how the already-known
  "5.4K Open Gate" hang happened in this lineage).
- The official Panasonic firmware has already been downloaded, its
  checksum verified, and a working copy placed at
  `build/firmware_input/S5___V29.bin` (relative to this repo's root). Its
  SHA-256 is `b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1`
  — re-check this before using it; if it doesn't match, stop and get a fresh
  copy from https://av.jpn.support.panasonic.com/support/global/cs/dsc/download/ff/dl/s5_dl.html
  rather than proceeding with a file that might be corrupted or tampered.

## 1. One-time setup

### 1a. System packages (needs a human with sudo — cannot be scripted around)

```bash
sudo pacman -S arm-none-eabi-gcc squashfs-tools
```

If whoever is running this is an AI agent without interactive terminal
access to type a sudo password, **stop here and ask the person operating
this session to run that one command themselves**, then continue once it's
done. Do not attempt to work around needing this; there is no safe
substitute for the real ARM compiler at this stage (the project used a
`ziglang`-based substitute earlier only to syntax-check individual files,
not to produce a real, linkable build — see the note in the git history of
`tools/build_all.py`'s sibling project for why that substitute needed a
hand-added compatibility fix even for simple syntax checks; don't repeat
that approach for the real build).

Check `gcc` (host, not the ARM cross-compiler) is also present:
```bash
gcc --version
```
It almost certainly already is, as it's a very common base dependency.

### 1b. Python packages (no sudo needed)

```bash
cd research/upstream/LumiMod-Luminol   # this repo's root
python3 -m venv .venv
.venv/bin/pip install capstone pyelftools pillow numpy
```

### 1c. Confirm everything is in place

```bash
.venv/bin/python tools/doctor.py
```

Read its output. It should report all checks passing (`PASS`), possibly
with a `WARN` or two for optional things. If anything shows `FAIL`, resolve
that specific thing before continuing — don't proceed past a failing
prerequisite check.

## 2. Build

From this repo's root, with the venv active:

```bash
.venv/bin/python tools/build_devkit.py --official build/firmware_input/S5___V29.bin
```

This one command:
- Compiles every plugin in `plugins/*.c` (including the 4 new ones) into
  `.s5p` files
- Builds the Stage-2 core runtime (`S5_DK.BIN`)
- Uses the official firmware to produce the two base firmware variants
  (`S5___V30.BIN`, the one you actually flash, plus the internal
  mode-2.0 program image)
- Runs Luminol's own Safe-Updater v2.1 verification on the result

Watch for it to finish without raising an exception. It prints a summary at
the end; read it, specifically the partition-diff counts it reports (it
should say something like "46/48 partitions 0-byte diff" for the networked
build, or "47/48" for a `--no-net` build — either is fine, just confirm it
printed a clean diff count and not an error).

If you'd rather not include the Wi-Fi bridge feature at all (smaller attack
surface, matches this project's own more conservative choices elsewhere),
add `--no-net` to that command. This produces an internal-only base that
still has everything else.

## 3. Mandatory verification before touching a camera

Run every one of these. All must pass. If any fails, stop and figure out
why before proceeding — do not continue to SD card prep or the camera with
a failing check.

```bash
.venv/bin/python tools/build_devkit.py --mod-only --sanitize-host
.venv/bin/python tools/doctor.py
.venv/bin/python tools/check_docs.py
.venv/bin/python tools/run_qemu_suite.py --only allplg
```

The last one specifically exercises every plugin, including the 4 new
ones, inside Luminol's own ARM emulator — this is the closest thing to a
real test these new files will get before actually going on the camera.
Read its output carefully for the 4 new plugin names (`cinema`, `livend`,
`hhrs96`, `afboost`) and confirm each one is listed as passing, not just
that the suite as a whole exits with success.

## 4. Prepare the SD card (still no camera involved yet)

```bash
.venv/bin/python tools/deploy_sd.py stage-first-flash --target /path/to/sd_card
```

Replace `/path/to/sd_card` with wherever the SD card is actually mounted on
this machine. This command itself refuses to proceed if it detects several
specific dangerous conditions (a leftover `MC801e.upd` file, a filename
that isn't strict FAT32 8.3, a bad Safe-Updater verification, the plugin
set not fitting in the available memory). If it refuses, read exactly why
and fix that specific thing — don't try to force past its refusal.

After it succeeds, safely eject the SD card.

## 5. From here on, a human with the physical camera is required

Everything past this point needs the actual DC-S5 body, a USB cable, and
someone physically pressing buttons on it at the right moments. An AI agent
cannot press a camera's power switch or confirm an on-screen menu prompt.
**If you are an agent reading this and no human is actively available to
do the physical steps below, stop here and report that the build and SD
card are ready, waiting on the physical install steps.**

The full, exact procedure is in `docs/user/install-and-rescue.md` in this
same repo — read it in full before starting, it has more detail and more
safety caveats than this summary. Shape of it, with each step marked:

1. **[HUMAN]** Camera into USB service mode: drive dial to Single, hold
   `AF-ON` + `PLAY`, switch power on, connect USB.
2. **[COMPUTER]** `python3 tools/s5_usb_deploy.py probe` — confirm it
   reports the camera as genuine MC801 V2.90 before doing anything else.
3. **[COMPUTER]** `python3 tools/s5_usb_deploy.py backup-eeprom --out-dir
   ./my_s5_eeprom_backup` — **do this before anything else touches the
   camera.** This backs up the camera's own unique factory calibration
   data. Keep this backup folder somewhere safe off the SD card (a
   different drive, cloud storage, anywhere that isn't the card going into
   the camera) — it's the recovery path if anything goes wrong later.
4. **[COMPUTER]** `python3 tools/s5_usb_deploy.py unlock-flash --backup-dir
   ./my_s5_eeprom_backup --confirm UNLOCK_S5_V29` — note the exact
   confirmation phrase is required verbatim. This only writes to the
   camera's volatile RAM; nothing permanent happens yet.
5. **[HUMAN]** Unplug the USB cable **without turning the camera off**.
   Insert the prepared SD card (from step 4 above) into card slot 1.
6. **[HUMAN]** On the camera itself: Menu → Setup (wrench icon) → Other →
   Version Display → Firmware Update. Confirm the update. Wait for the
   progress bar to finish and the camera to restart on its own.
7. **[HUMAN]** Confirm Setup → Other now shows **"Luminol"** where "Online
   Manual" used to be. This is the sign the install actually worked.

### Before step 1, also make a rescue card

Do this in parallel with the above, using a second SD card, so there's
always a way back to 100% stock firmware with no computer needed:

```bash
.venv/bin/python tools/deploy_sd.py make-rescue \
  --official build/firmware_input/S5___V29.bin \
  --target /path/to/rescue_sd_card
```

Keep that card somewhere findable. If anything ever goes wrong on the
camera, the camera's own built-in recovery mode (hold `AF-ON` + `PLAY` with
the rescue card in slot 1, drive dial on Self-Timer, power on) restores
100% stock firmware automatically, no computer required at that point.

## 6. Once it's on the camera

- Day-to-day changes (a new plugin version, a settings change) never need
  the USB/EEPROM/unlock steps again — just `python3 tools/deploy_sd.py
  sync-mods --target /path/to/sd_card`, swap the card into the camera, and
  power-cycle normally.
- To check everything on the card is still healthy at any point:
  `python3 tools/deploy_sd.py audit --target /path/to/sd_card`.
- To go back to 100% stock at any time: delete `S5_DK.BIN` and the `MODS`
  folder from the SD card (or just pull the card) and restart the camera.

## 7. What to tell the person who asked for this, when done

Report plainly:
- Whether the build (section 2) succeeded, and what warnings if any it
  printed
- Whether all four verification commands (section 3) passed, specifically
  calling out the 4 new plugins' individual pass/fail status from the QEMU
  suite
- Whether the SD card staged successfully (section 4)
- If you reached section 5: exactly which physical steps were completed and
  which were not, and if the camera now shows "Luminol" in its Setup menu
- Do not claim anything was tested on hardware unless a human in this
  session actually confirmed watching it happen on the real camera — "the
  build succeeded" and "it works on the camera" are different claims, and
  only the second one means this is actually finished.
