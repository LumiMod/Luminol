# AGENTS.md — Luminol Root Briefing & Progressive Router

> **How to use**: Read this brief first (< 80 lines), then read **only** the scoped `AGENTS.md` for the directory you are editing and **at most 1** deep doc from the router below. Never bulk-load all of `docs/`.

---

## 1. Architecture & Scoped Instructions

Target: **Panasonic LUMIX DC-S5 / DC-S5D** (`MC801`, firmware V2.90, 4-core Cortex-A7: CPU0–CPU2 μITRON RTOS + CPU3 Linux 3.18.18).

```text
Luminol/
├── registry/s5_v29.json      # SSOT firmware symbols, hooks, redlines (never hand-edit sdk/include/generated/*)
├── loader/                   # Stage-1 bootstrapper @ 0x070FA000 (LOCKED; rarely touched)
├── core/  + sdk/             # Stage-2 Core runtime (A:\S5_DK.BIN)  -> read core/AGENTS.md
├── plugins/                  # Relocatable S5P3 ABI v3 plugins      -> read plugins/AGENTS.md
├── tools/                    # 5-gate builder, deploy, DevLink, QEMU -> read tools/AGENTS.md
├── linux/                    # CPU3 s5netd / s5_sae.ko (DEVKIT_NET) -> read linux/AGENTS.md
├── safe-updater/             # Safe-Updater v2.1 gate & verifier    -> read safe-updater/docs/SPEC.md
├── qemu/                     # L3 pvc03v full-chain QEMU machine    -> read qemu/README.md
└── docs/{user,guides,reference,design}/
```

- **Memory Map SSOT**: [`sdk/include/s5_memmap.h`](sdk/include/s5_memmap.h) (compile-time `_Static_assert` invariants) & [`docs/reference/memory-map.md`](docs/reference/memory-map.md).
- **ABI v3 SSOT**: [`sdk/include/s5_service_abi.h`](sdk/include/s5_service_abi.h) & [`sdk/include/s5_plugin_abi.h`](sdk/include/s5_plugin_abi.h) & [`docs/reference/abi-v3.md`](docs/reference/abi-v3.md).

---

## 2. Non-Negotiable Red Lines (Violating Any = Crash or Brick)

1. **FAT32 Strict 8.3 Filenames**: Camera FAT32 parser (`0x06678908`) rejects LFN with `0xA402` on `<= 32 GB` SDHC cards. Core MUST stay `S5_DK.BIN`; all `plugins/<stem>.c` and SD paths MUST be ASCII `<= 8.3`.
2. **Never Create `MC801e.upd`**: Triggers factory mode and skips Phase C calibration preservation. Channel-4 rescue uses `MC801.upd` only.
3. **Never Touch Protected Regions or `20_osdover`**: Do not patch/hook any runtime redline in `s5_redlines.h` (including Safe-Updater v2.1 `@ 0x070F8000` and Stage-1 `@ 0x070FA000`), and never write `0x0F000000..0x0F9FFFFF`.
4. **Default Hardware FPU/NEON (`softfp`) & Tight Stack**: Core and all plugins compile by default with `-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mthumb -mfloat-abi=softfp -fno-optimize-sibling-calls` and `max_stack <= 1,024 B` (no VLA, no ARM `BLX`, **never `-mfloat-abi=hard`**, no `libm` calls). Only Stage-1 Loader (`0x070FA000`) and CPU3 Linux kernel modules (`s5_sae.ko`) stay Zero-FPU (`+nofp -mfloat-abi=soft`).
5. **Native FDL Vector Font Only**: Core UI uses official `05_postboot1` FDL vector fonts (0 external TTF/bitmap font generators).
6. **File Open Flags**: Raw Panasonic `s5_fw_fs_open()` MUST use `0x0001` (`S5_FS_MODE_READ`, never `0x0401`). SDK `s5_file_open` / `S5FsSvc::open` translates `S5_FOPEN_READ=0` / `S5_FOPEN_WRITE=1` automatically.
7. **Git, AI CR & Live Hardware Discipline**: Never `git push` unless explicitly requested. Never touch host Wi-Fi interfaces or wipe live camera `A:\S5_UD_A/B.BIN`. Every code commit/PR MUST undergo AI Code Review per [`docs/guides/ai-code-review.md`](docs/guides/ai-code-review.md) and resolve all non-"by design" findings before merge.

---

## 3. Standard Verification Commands

```bash
# 1. Regenerate SDK headers after editing registry/s5_v29.json
python3 tools/sdkgen.py

# 2. Fast build + static audits + Host/ASan/UBSan + Gate 5 QEMU (0 NAND reflash)
python3 tools/build_devkit.py --mod-only --sanitize-host

# 3. Full pre-flight doctor (12 checks) & docs integrity
python3 tools/doctor.py
python3 tools/check_docs.py

# 4. Full QEMU regression matrix (L2 21 suites + L3 pvc03v + deploy E2E)
python3 tools/build_devkit.py --mod-only --all-tests

# 5. Live camera zero-reboot debug over Wi-Fi (CPU3 bash, RTOS hot-reload, RAM C hotrun)
python3 tools/s5_ssh_dev.py --host <IP> c3 "<linux cmd>"
python3 tools/s5_ssh_dev.py --host <IP> mod push <plugin> --build
python3 tools/s5_ssh_dev.py --host <IP> hotrun -c '<C body with ctx, api, hr_str/hr_u32/hr_hex>'
```

---

## 4. On-Demand Documentation Router

| Quadrant | If your task is... | Read ONLY this doc |
| :--- | :--- | :--- |
| **Scoped** | Editing `core/` or `sdk/` | [`core/AGENTS.md`](core/AGENTS.md) |
| **Scoped** | Writing or modifying `plugins/*.c` | [`plugins/AGENTS.md`](plugins/AGENTS.md) |
| **Scoped** | Editing build / deploy / QEMU scripts in `tools/` | [`tools/AGENTS.md`](tools/AGENTS.md) |
| **Scoped** | Editing CPU3 Linux `s5netd` / `s5_sae.ko` | [`linux/AGENTS.md`](linux/AGENTS.md) |
| **Reference** | Checking `S5DK`/`S5P3` binary headers, 11-domain Service Registry, or error codes | [`docs/reference/abi-v3.md`](docs/reference/abi-v3.md) |
| **Reference** | Checking `03_program` / `07_postboot3` / `s5_heap` addresses & budgets | [`docs/reference/memory-map.md`](docs/reference/memory-map.md) |
| **Reference** | Reverse-engineering SoC, MMU, MMIO, UPD-v2 partitions, or firmware symbols | [`docs/reference/hardware-and-fw.md`](docs/reference/hardware-and-fw.md) |
| **Reference** | Working on `s5_net`/`s5_bt`/BLE GATT/Wi-Fi AP/Wire v2.0 protocol | [`docs/reference/net-and-bt.md`](docs/reference/net-and-bt.md) |
| **Guides** | High-speed Wi-Fi Perf Mode (`Stock`/`High Speed`) & Reliable Bulk-UDP (`BUDP`) zero-copy API | [`docs/guides/bulk-udp-transport.md`](docs/guides/bulk-udp-transport.md) |
| **Guides** | Writing a `.s5p` plugin end-to-end (UI / KV / Heap / Scheduler / Lifecycle) | [`docs/guides/plugin-development.md`](docs/guides/plugin-development.md) |
| **Guides** | Modifying Core runtime, Hook Engine, OpenVG/FDL UI, or hardware iron rules | [`docs/guides/core-engineering.md`](docs/guides/core-engineering.md) |
| **Guides** | Building photo CDU / Still-DAG / Live View LUT / 3-core SMP effects | [`docs/guides/photo-pipeline.md`](docs/guides/photo-pipeline.md) |
| **Guides** | Live USB-C DevLink (`s5_dev.py`) or Wi-Fi zero-reboot hot-run (`s5_ssh_dev.py c3/mod/hotrun`) | [`docs/guides/devlink-debugging.md`](docs/guides/devlink-debugging.md) |
| **Guides** | Adding/debugging L0–L3 QEMU tests or `pvc03v` snapshots | [`docs/guides/testing-and-qemu.md`](docs/guides/testing-and-qemu.md) |
| **Guides** | Performing AI Code Review on new plugins/modules or PRs (ABI v3 safety checklist & prompt) | [`docs/guides/ai-code-review.md`](docs/guides/ai-code-review.md) |
| **User** | Installing on a new DC-S5, hot-updating SD, or Ch4 rescue | [`docs/user/install-and-rescue.md`](docs/user/install-and-rescue.md) |
| **User** | Using built-in plugins (`lut17`, `v_patch`, `lumixlab`, `sfx`, `wfm`, etc.) | [`docs/user/plugins.md`](docs/user/plugins.md) · [`docs/user/flash-guide.md`](docs/user/flash-guide.md) |
| **Design** | Reading **historical** v3 RFC / benchmarks, `v_patch` pitfalls, or SD driver RE *(not live spec)* | [`docs/design/v3-architecture-rfc.md`](docs/design/v3-architecture-rfc.md) · [`docs/design/vpatch-pitfalls.md`](docs/design/vpatch-pitfalls.md) · [`docs/design/sd-driver-speed-analysis.md`](docs/design/sd-driver-speed-analysis.md) |
