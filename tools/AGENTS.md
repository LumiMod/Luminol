# tools/ Agent Instructions

Applies when editing build, deployment, verification, or QEMU harness scripts under `tools/`. Read [`../AGENTS.md`](../AGENTS.md) first.

## Tooling Invariants

1. **ABI v3 Sync Across All Host Tools**: Every tool that parses `S5_DK.BIN` or `*.s5p` (`build_devkit.py`, `doctor.py`, `deploy_sd.py`, `s5_dev.py`) MUST agree on:
   - `S5_DK_MAGIC = 0x4B443553` (`S5DK`), `S5_DK_ABI = 3`
   - `S5_PLG_MAGIC = 0x33503553` (`S5P3`), `S5_PLG_ABI = 3`
   - `PLUGIN_MAX_COUNT = 24`, 3-segment arena total `1,036,288 B` (`1,012 KiB`)
2. **Compiler & Static Audit Gates (`build_devkit.py`)**:
   - Always keep `-fno-optimize-sibling-calls`, `-mno-unaligned-access`, `-Wall -Wextra -Werror`, `-fstack-usage`, and `MAX_FUNC_STACK = 1024`.
   - Use `_require()` (never bare `assert`) for safety gates so `python3 -O` cannot strip checks.
   - Enforce FAT32 8.3 plugin stems, SoftFP-ABI (`EF_ARM_ABI_FLOAT_HARD == 0` / `TAG_ABI_VFP_ARGS == 0`, with Zero-FPU + `TAG_FP_ARCH == 0` reserved for `s5_devkit_loader` & CPU3 `s5_sae.ko`), Zero-ARM-BLX, and relocation whitelist (`R_ARM_ABS32` / `R_ARM_TARGET1` + PC-relative only).
3. **Deployment Safety (`deploy_sd.py` / `s5_usb_deploy.py`)**:
   - Strictly reject `MC801e.upd` everywhere.
   - `sync-mods` MUST preserve user KV (`S5_UD_A/B.BIN`), `LUT/`, `SFX/`, `DCIM/`, and custom `LIST.TXT`, and MUST account for retained on-card `.s5p` plugins during arena preflight before copying.
4. **QEMU Suite Conventions (`run_qemu_suite.py` / `test_*_qemu.py`)**:
   - Use `verify_qemu.add_common_qemu_args()` and `resolve_qemu_bin()` so `S5_QEMU` and `--qemu` work cross-platform.
   - Remember v3 deferred boot hydration: plugins hydrate heavy SD assets via `s5_sched` on the `0x06475E62` heartbeat (`run_thumb(..., 0x06475E62, ..., {0x06475E66}, h)`).
   - Register every new L2 plugin test in `tools/run_qemu_suite.py` and keep `tools/test_all_plugins_qemu.py` passing with all plugins co-loaded.
5. **Documentation Integrity (`check_docs.py`)**: Keep `SCOPE_GLOBS`, orphan checks, and retired-fact anti-drift rules synchronized whenever docs are added or moved.
6. **Live Wi-Fi Zero-Reboot Debug (`tools/s5_ssh_dev.py`)**: When a live camera is reachable via Core's built-in **Network → Debug SSH** (`:2222`, default OFF, optional `S5_SSH_HOST`/`S5_SSH_PASS` env), prefer zero-reboot iteration over full reboot cycles:
   - `python3 tools/s5_ssh_dev.py --host <IP> c3 "<cmd>"` — run `/bin/bash -c` on CPU3 Linux via `s5netd` ICC (15 s timeout, stdout+stderr+rc).
   - `python3 tools/s5_ssh_dev.py --host <IP> mod list | unload <name> | reload <name> | push <name> [--build]` — hot-reload/push any RTOS `.s5p` plugin in RAM (0 SD writes, 0 reboot).
   - `python3 tools/s5_ssh_dev.py --host <IP> hotrun [<file.c> | -c "<inline C>"] [--arg <str>]` — locally compiles & Gate-3-audits a `FLAG_HOTRUN` `S5P3` snippet (`s5_hotrun_main(S5HotRunCtx *ctx)`) and runs it once in RTOS RWX arena RAM (0 SD writes, immediately zeroed & freed).
   - `python3 tools/s5_ssh_dev.py --host <IP> trace add <0xADDR> [bl|inline] [--bt 8] [--dump r0:24,r1:24] | read [--clear] | watch | del all` — non-stopping Thumb-2 `BL`/`BLX`-verified stack backtrace + pre/post pointer memory dumps with automatic symbolication (`registry/s5_v29.json` + optional `build/s5_devkit_core.elf`) and `d0`/`d1` XOR bit diffing.

## Mandatory Verification After Tooling Edits

```bash
python3 -m py_compile tools/*.py
python3 tools/check_docs.py
python3 tools/doctor.py
python3 tools/test_deploy_e2e.py
```

Deep docs: [`docs/guides/testing-and-qemu.md`](../docs/guides/testing-and-qemu.md) · [`docs/guides/devlink-debugging.md`](../docs/guides/devlink-debugging.md).
