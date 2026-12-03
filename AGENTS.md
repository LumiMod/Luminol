# AGENTS.md — Luminol Developer & AI Agent Quick-Brief

> **Purpose**: Single high-signal onboarding page for engineers and AI coding agents taking over **Luminol** (Panasonic LUMIX DC-S5 `MC801` V2.90 DevKit). Read this first, then open **only** the 1 deep doc matching your task from the router below — do not bulk-load all `docs/*.md`.

---

## 1. Repository Layout & SSOT Architecture

- **Target Hardware**: Panasonic LUMIX DC-S5 (`MC801`, firmware V2.90, 4-core ARMv7-A **Cortex-A7** — CPU0–CPU2 μITRON RTOS + CPU3 Linux 3.18.18).
- **Single Source of Truth (SSOT)**: [`registry/s5_v29.json`](registry/s5_v29.json) (`71` verified Thumb-2 functions, `10` RAM vars/arrays, `21` hook fingerprints, `47` firmware redline ranges, memory map).
- **Never hand-edit** `sdk/include/generated/*`. Always edit `registry/s5_v29.json` and regenerate via `python3 tools/sdkgen.py`.
- **3-Layer Architecture**:
  1. **Base ROM (`S5___V29_DEVKIT_BASE.bin` / optional `S5___V29_DEVKIT_NET.bin`)**: Flashed once (UPD shell `0x0300` Ver 3.0 → `S5___V30.BIN`; flashed body `0x0200` Ver 2.0 @ `0x063B0000/02`). Contains Safe-Updater v2.1 (`5,224 B` @ `0x070F8000`) + Stage-1 Loader (`0x070FA000`). **47/48 partitions 0-byte diff vs official V2.90** (`DEVKIT_NET` additionally adds CPU3 `s5netd` + `s5_sae.ko` to `[30] rootfs1`, 46/48 0-byte diff).
  2. **Hot-Pluggable Core (`A:\S5_DK.BIN`, ~58 KB payload / ~155 KB total)**: Loaded from SD at boot into `0x07100000` (`256 KiB` slot). Runs Chained Hook Engine (`128` sites / `256` nodes), Core Photo Pipeline & Kahn Still-DAG, Native FDL Vector-Font UI (`Luminol` menu), KV Store, **Core Managed `16 MiB` DRAM Heap (`s5_heap` via official `0x067E2E80` + `4.53 MiB` PB3 fallback)**, Cross-CPU `s5_net`/`s5_bt` (`384 KiB` SHM @ `0x87A00000`), Unified Key Service (`s5_key`), USB-C PTP DevLink (`0x07F6943E`), and `S5P1` Coalescing Plugin Loader. **Zero NAND reflash for Core/UI/Plugin updates.**
  3. **Relocatable Plugins (`A:\MODS\*.s5p`, `S5P1` ABI v2)**: Explicitly listed in `A:\MODS\LIST.TXT` (line order = init = hook chain = UI order). Built-in: `lut17.s5p`, `v_patch.s5p` (fused 6-hook + zero-hook `0x067E6DD8` direct table write, default `200M` stock bitrate / optional `250M`/`265M` VBV2), `sfx.s5p` (optional), `flash.s5p` (optional), `shutoff.s5p` (optional, one-shot physical power-off shutter curtain close, zero SD I/O), `menu_bg.s5p` (optional), `wfm.s5p` (optional, 3 hooks), `cinhud.s5p` (optional, top status bar default), `dualiso.s5p` (optional, 32-bit atomic CAS), `netssh.s5p` (optional, Wire v2.0 AP/LAN debug), `lumixlab.s5p` (optional, official LUMIX Lab v3.1.0 BLE + USB-C PTP + Wi-Fi AP TLS 1.2 compat, `A:\LUT\` bridge to `lut17.s5p`), `spktr.s5p` (optional, beta, mutually exclusive with `lut17.s5p`), `lidareye.s5p` (optional, unstable/test), `neontst.s5p` (self-test).

```text
Luminol/
├── registry/s5_v29.json      # SSOT: 71 funcs + 10 RAM vars + 21 hooks + 47 redlines + memory map
├── loader/                   # Layer 0 Stage-1 bootstrapper (0x070FA000)
├── core/                     # Layer 1 S5_DK.BIN runtime (Hook Engine / UI / FDL / KV / Heap / DevLink / Plugin Mgr)
├── plugins/                  # Layer 2 built-in plugins (lut17 / v_patch / sfx / flash / shutoff / menu_bg / wfm / cinhud / dualiso / netssh / lumixlab / spktr [beta] / lidareye / neontst)
├── sdk/include/              # ABI headers (s5_sdk.h, s5_hook.h, s5_heap_abi.h, s5_plugin_abi.h, s5_ui_abi.h, s5_kv_abi.h, s5_devlink.h + generated/)
├── tools/                    # build_devkit, sdkgen, doctor, check_docs, QEMU suites, s5_dev, deploy_sd, s5_usb_deploy, bake_s5l, make_bg
├── safe-updater/             # Safe-Updater v2.1 PC verifier & in-camera gate builder (zero npm deps)
├── qemu/                     # QEMU-S5 (pvc03v) full-chain machine & VNC/key harness
└── docs/                     # 7 single-owner deep engineering/devlink/vpatch/deploy/testing/hardware guides
```

## 2. Compact Runtime Memory Map (`03_program` RWX Cave + `07_postboot3`)

| Region | Address | Size | Role |
| :--- | :--- | ---: | :--- |
| `plugin_arena_2` | `0x070DD000` | `108 KiB` | 3-Seg Best-Fit Plugin Arena Seg 2 (`03_program` tail cave) |
| `safe_updater_gate` | `0x070F8000` | `8 KiB` | **LOCKED** In-camera Safe-To-Flash Gate v2.1 (`5,224 B`) |
| `loader_code` | `0x070FA000` | `8 KiB` | **LOCKED** Stage-1 Loader (`0x070FA000`) |
| `abi_region` | `0x070FC000` | `16 KiB` | `S5BootstrapEnv` (`+0x0000`), lock (`+0x0100`), `2 KiB` Stage-1 DMA (`+0x0400`) |
| `mod_code` | `0x07100000` | `256 KiB` | `S5_DK.BIN` Core Runtime (~39 KB payload + ~94 KB BSS) |
| `plugin_arena_1` | `0x07140000` | `512 KiB` | 3-Seg Coalescing Plugin Arena Seg 1 (contiguous Core-tail reclaim) |
| `devlink_stage` | `0x071C0000` | `256 KiB` | Dedicated USB-C PTP DevLink staging buffer (`.s5p` / streaming SD chunks) |
| `app_state` / `persist` / `low_tramp` | `0x07200000` | `20 KiB` | `S5HP` heap warm-reboot guard (`8K`) + breaker/log (`8K`) + Low-VA trampolines (`4K`) |
| `plugin_arena` (0) | `0x07205000` | `392 KiB` | 3-Seg Coalescing Plugin Arena Seg 0 (**Total Plugin Arena = `1,012 KiB`**) |
| `high_tramp_pool` | `0x879F7900` | `16 KiB` | High-VA Trampoline Pool in `07_postboot3` RAM (0B NAND patch) |
| `s5_net_shm` | `0x87A00000` | `384 KiB` | **LOCKED** Cross-CPU `s5_net`/`s5_bt` SHM (`128 KiB` rings + `256 KiB` Plan-A ZC pool) |
| `s5_heap` (Primary) | `0x0FC00000..0x3FFFFFFF` | `16 MiB` (lazy) | Wholesale Bank-0 Cached RWX slab via official `0x067E2E80(tag=1)` (1/1,000 handles); `api->heap_alloc/free` |
| `s5_heap` (PB3 Fallback) | `0x07A60000..0x07EE6FFF` | `4.53 MiB` | Automatic fallback for `-M none` QEMU / early boot (`0x07707000 == "LOAD"` guard) |

## 3. Non-Negotiable Red Lines (Violating Any = Crash or Brick)

1. **FAT32 Strict 8.3 Filenames**: Camera FAT32 parser (`0x067DBF38 -> 0x06678908`) has **zero LFN support** (returns `0xA402` on `<= 32 GB` FAT32 SDHC). Core MUST be `S5_DK.BIN`; all plugins & SD paths MUST be strict ASCII `<= 8.3`.
2. **File Open Flags**: Always open SD files read-only with **`0x0001`** (never `0x0401`, which returns `0xA403`). Plugins should use `api->file_read_all/write_all`.
3. **Default Zero-FPU (Opt-in NEON)**: Core & default plugins compile with `-mcpu=cortex-a7+nofp -mthumb -mfloat-abi=soft`. Heavy DSP plugins may opt in via `/* S5_ALLOW_NEON */` in the first 1024 B (`-mfpu=neon-vfpv4 -mfloat-abi=softfp`; **never `-mfloat-abi=hard`**).
4. **Native FDL Vector Font Only**: Core text uses official `05_postboot1` (`0x072A09B6/09BE/09F0`, `*(void **)0x0B14BF4C`) + `20_osdover` SC font (`2,411` base + `20,902` CJK glyphs = 100% GB2312 + Unicode CJK). **Zero TTF build deps**; never re-introduce external TTF/bitmap font generators.
5. **Never Touch `0x0F000000..0x0F9FFFFF` (`20_osdover`)**: Live 10 MiB font + EN string table (`0x0F300000`). Writing there corrupts OSD text.
6. **Stack <= `1,024 B` & Zero-`BLX` ARM**: `uiTSK001` stack is tight (`build_devkit.py` audits `max_stack <= 1024 B` & `Zero-ARM-BLX`); never place large buffers on stack or use VLA.
7. **Protected Regions & Safe-Updater**: Never patch inside the `49` runtime redline ranges (`s5_redlines.h`) or `48` Safe-Updater v2.1 ranges (`1,965,678 B`). **Never create `MC801e.upd` on SD** (skips Phase C calibration preservation!).
8. **Clean Repo & Git Discipline**: Keep host tools lean (Python + zero-npm Node.js for `safe-updater`). Never `git push` unless explicitly instructed.

## 4. Standard Build & Verification Gates (Run Before Every Commit/PR)

```bash
# 1. Regenerate SDK headers if registry/s5_v29.json changed
python3 tools/sdkgen.py

# 2. Build S5_DK.BIN + all plugins (0 NAND reflash)
python3 tools/build_devkit.py --mod-only

# 3. Full base ROM build from official S5___V29.bin + Safe-Updater v2.1 audit
python3 tools/build_devkit.py --official /path/to/S5___V29.bin

# 4. Run full pre-flight doctor (12 checks: toolchain, registry, docs, QEMU, static gates)
python3 tools/doctor.py

# 5. Run full QEMU test matrix (L2: core 14 + fdl_cjk 12 + neon 15 + vpatch 12 + lut17 15 + sfx 6 + flash 4 + shutoff 6 + menubg 5 + wfm 8 + custom 6 + lidareye 5 + devlink 10 + allplg 1 + netssh 6 + lumixlab 7; L3: pvc03v + deploy)
python3 tools/build_devkit.py --mod-only --all-tests

# 6. Documentation link & anti-drift check alone
python3 tools/check_docs.py
```

## 5. On-Demand Documentation Router (Read Only What Your Task Needs)

| If your task is... | Read ONLY this doc |
| :--- | :--- |
| Writing or debugging a `.s5p` plugin / UI / KV / `LIST.TXT` | [`docs/PLUGIN_LIFECYCLE_GUIDE.md`](docs/PLUGIN_LIFECYCLE_GUIDE.md) |
| Hot-loading `.s5p`, live OSD screenshot, streaming SD put/get, or debugging over USB-C PTP (`s5_dev.py`) | [`docs/DEVLINK_USB_PTP.md`](docs/DEVLINK_USB_PTP.md) |
| Cross-CPU Wi-Fi/BT/AP (`s5_net`/`s5_bt`/`s5netd`/`s5_sae.ko`), generic BLE GATT, or Wire v2.0 debug (`netssh.s5p`) | [`docs/NET_SSH_ARCHITECTURE_AND_SECURITY.md`](docs/NET_SSH_ARCHITECTURE_AND_SECURITY.md) |
| Modifying Core runtime, Hook Engine, OpenVG/FDL UI, `v_patch`, `lut17`, or checking hardware iron rules & pitfalls | [`docs/DEVKIT_ENGINEERING_GUIDE.md`](docs/DEVKIT_ENGINEERING_GUIDE.md) |
| Building or debugging still-photo CDU/DAG, Live View 9³ LUT, or 3-core SMP photo plugins (`s5_photo_cdu.h` / `s5_lv_lut.h` / `s5_smp_pool.h`) | [`docs/PHOTO_PIPELINE_GUIDE.md`](docs/PHOTO_PIPELINE_GUIDE.md) |
| Maintaining `highres.s5p`, handheld stabilization, MODE2, or High Resolution exposure limits | [`docs/HIGHRES_ENHANCEMENT_GUIDE.md`](docs/HIGHRES_ENHANCEMENT_GUIDE.md) |
| Extending or debugging `v_patch.s5p` (6K Open Gate, 400M ALL-I, video tables & VCL rate-control limits) | [`docs/VPATCH_OPENGATE_PITFALLS.md`](docs/VPATCH_OPENGATE_PITFALLS.md) |
| Using, tuning, or extending `flash.s5p` (TTL delay fix, FLASH120, MBURST v1.4, Fn2 preview) | [`docs/FLASH_PLUGIN_GUIDE.md`](docs/FLASH_PLUGIN_GUIDE.md) |
| Checking exact `S5DK` / `S5P1` / `S5CoreApi` ABI structs, error codes, or built-in plugin specs | [`FIRMWARE_FEATURES.md`](FIRMWARE_FEATURES.md) |
| Flashing a new DC-S5, hot-syncing SD card, or Ch4 emergency rescue | [`docs/NEW_CAMERA_DEPLOY_GUIDE.md`](docs/NEW_CAMERA_DEPLOY_GUIDE.md) |
| Adding/debugging QEMU tests (L0–L3), `pvc03v` snapshots, or forensics | [`docs/TESTING_AND_QEMU_GUIDE.md`](docs/TESTING_AND_QEMU_GUIDE.md) |
| Reverse-engineering S5 SoC, MMU, MMIO, UPD v2 48-partition layout, or firmware symbols | [`docs/S5_HARDWARE_AND_FIRMWARE_ARCH.md`](docs/S5_HARDWARE_AND_FIRMWARE_ARCH.md) |
| Auditing or modifying the in-camera Safe-Updater v2.1 gate | [`safe-updater/docs/SPEC.md`](safe-updater/docs/SPEC.md) |
| Building or interacting with the custom QEMU `pvc03v` machine | [`qemu/README.md`](qemu/README.md) |
