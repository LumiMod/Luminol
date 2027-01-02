# `pvc03v` Full-Chain Hardware QEMU Machine (L3 System Simulation)

`qemu/pvc03v.c` is a custom QEMU 8.2.2 machine model (`-M pvc03v`, 4× Cortex-A7) for the **Panasonic LUMIX DC-S5 (`panasonic,pvc03v`)**. It boots the complete stock/DevKit boot chain **`loader1 → loader2 → loader3 → 03_program → 287 μITRON tasks`** from a 132 MiB NAND image, renders the official 960×640 camera UI through a software model of the **DMP SMAPH-H OpenVG/2D GPU**, feeds button presses through the modelled **ADC/GPIO hardware matrix**, and audits every NAND `PROGRAM`/`ERASE` operation.

## Complementary Relationship with Gate 5 (`tools/verify_qemu.py`)

This repository uses a **two-tier QEMU verification strategy** — the two tiers are strictly complementary and **do not replace each other**:

| Layer | Machine | Speed | What It Verifies |
| :--- | :--- | :---: | :--- |
| **L2 Fast HLE (`tools/verify_qemu.py` + `test_*_qemu.py`)** | `-M none -cpu cortex-a7` (stock upstream QEMU) | ~2 min total | **20 suites**: `core`, `fdl_cjk`, `vpatch`, `lut17` (17³/33³), `hdrgm`, `sfx` (28-slot 48 kHz WAV), `flash`, `timelapse`, `shutoff`, `burst`, `sdfix`, `menubg`, `cnlang`, `wfm`, `custom`, `lidareye`, `devlink`, `allplg` (18 plugins in 3-segment **1,012 KiB** arena + 16 MiB managed DRAM heap), `netssh`, `lumixlab` |
| **L3 Full-Chain HW (`qemu/pvc03v.c` + `test_pvc03v_fullchain.py` + `test_deploy_e2e.py`)** | `-M pvc03v -smp 4` (QEMU 8.2.2 + `pvc03v.c`) | ~30 s cached | Full `loader1→loader2→loader3→program` cold boot of `out/S5___V29_DEVKIT_BASE.bin`, real RTOS scheduler & 287 tasks, 6 live DRAM anchors, DMP GPU rendering of native menus, ADC/GPIO button pipeline, live SVC EEPROM backup & RAM-unlock E2E, and **zero NAND `PROGRAM`/`ERASE` audit** |

> [!NOTE]
> See [docs/guides/testing-and-qemu.md](../docs/guides/testing-and-qemu.md) for the complete L0–L3 testing workflow, command cheat-sheet, and failure forensics guide. The `qemu/build/qemu-system-arm` binary produced by `./qemu/build_qemu.sh` supports **both** `-M none` (L2) and `-M pvc03v` (L3) and is auto-detected by `tools/qemu_common.py`. If you use a stock upstream QEMU binary without `pvc03v`, `tools/test_pvc03v_fullchain.py` automatically reports `[SKIP]` unless `--require-pvc03v` is passed.

## Directory Layout

| Path | Purpose |
| :--- | :--- |
| `pvc03v.c` | Complete SoC machine model (NAND controller, GICv2, SP804, 7× PL022 SSP + SPI3 RTC peer, 5× I2C error controllers, DMP SMAPH-H GPU, ADC/GPIO matrix, AVIO audio DMA capture, virtual ctl panel `0x7F03E000`, out-of-band SVC channel) |
| `patches/` | Minimal QEMU 8.2.2 integration patches (`hw/arm/meson.build`, `hw/arm/Kconfig`, `hw/timer/arm_timer.c` adding virtual decrementing counter when `ENABLE=0`, `load-rearms-oneshot`, and `PVC03V_SP804_TRACE`) |
| `build_qemu.sh` | Install `pvc03v.c` + patches into a QEMU 8.2.2 source tree and build `qemu/build/qemu-system-arm` |
| `mk_flash_from_upd.py` | **Zero-dump** 132 MiB NAND image builder directly from `out/S5___V29_DEVKIT_BASE.bin` or official `S5___V29.bin` (applies 3 verified bring-up shims `0x5C20`/`0x6CA0`/`0x13F6C`, BBT at pages 128/192, linear FTL `L=0..566` at `P=146+L`) |
| `run_full.sh` | Launch an interactive full-chain session (QMP socket + optional VNC; override via `S5_QEMU`, `PVC03V_UPD`, `PVC03V_WORK_DIR`, `PVC03V_FULL_FLASH`, `PVC03V_LOADER1`, `PVC03V_PROGRAM`, `PVC03V_QMP`, `PVC03V_VNC`) |
| `keys.py` | Inject hardware button presses via QMP (`enter`, arrows, `esc`, `back`, `d`, `p`, `i`/`iso`, `f1`/`fn1`, `f5`/`fn5`, `e`/`evf`, `joyleft`/`up`/`right`/`down`, `kp_*`; default `--hold 1500` ms for 3-poll ~4 Hz TCG debounce) |
| `screen.py` | Capture the 960×640 OSD screen via QMP to PNG/PPM |

## Build QEMU 8.2.2 with `pvc03v`

Dependencies on Debian/Ubuntu: `ninja-build`, `meson`, `libglib2.0-dev`, `libpixman-1-dev`, `zlib1g-dev`.

```bash
mkdir -p build && cd build
curl -LO https://download.qemu.org/qemu-8.2.2.tar.xz
tar xf qemu-8.2.2.tar.xz
cd ..

./qemu/build_qemu.sh
# -> qemu/build/qemu-system-arm  (auto-detected by tools/verify_qemu.py and tools/doctor.py)
```

## Automated Full-Chain Smoke Test

```bash
python3 tools/test_pvc03v_fullchain.py --require-pvc03v
```

This builds a private temporary 132 MiB NAND image from `out/S5___V29_DEVKIT_BASE.bin`, boots the complete chain into the native camera UI, navigates into the official menu via modelled hardware buttons, saves a real 960×640 screenshot to `out/pvc03v_boot_menu.png`, and asserts **0 NAND `PROGRAM`/`ERASE`** operations.

## Interactive Session

```bash
# Terminal 1: boot with optional VNC display on :1
PVC03V_VNC=:1 ./qemu/run_full.sh /tmp/s5.uart

# Terminal 2: capture screenshots & inject buttons
./qemu/screen.py /tmp/shot.png
./qemu/keys.py enter
./qemu/keys.py back
./qemu/keys.py right
```

## Out-of-Band SVC, Advanced Fidelity Switches & GDB Debugging

- **Service-Mode SVC Channel (`0x5C`/`0x9B`/`0x9C`)**: Set `PVC03V_SVC=1` with `-chardev socket,id=pvc03v-svc,path=/tmp/s5.svc,server=on,wait=off` (optional `PVC03V_SVC_TRACE=1`), then point `tools/s5_usb_deploy.py --qemu-svc /tmp/s5.svc` (or `S5_QEMU_SVC`) at it.
- **NAND Audit & Cold Boot**: `PVC03V_NAND_LOG_PROGRAM=1` / `PVC03V_NAND_LOG_ERASE=1` audit writes (`test_pvc03v_fullchain.py` asserts 0 hits); `PVC03V_FLASH_ALLOW_WRITE=1` + `PVC03V_FLASH_SAVE=<path>` enable opt-in persistence; `PVC03V_NAND_BOOT=1` preloads `program` from NAND page 256 without `-device loader`.
- **Audio, Live View & Virtual Control Panel (`0x7F03E000`)**:
  - `PVC03V_AUDIO_CAPTURE=/tmp/out.wav` (+ `PVC03V_AUDIO_TRACE=1`): captures AVIO DMA ch1 (`0x7C140600..0x7C1408FF`) to WAV.
  - `PVC03V_LIVEVIEW_TEST_PATTERN=1`: fills transparent Live View background with SMPTE color bars + grayscale ramp under the native HUD.
  - Virtual control panel MMIO at `0x7F03E000`: `+0x00` Drive Dial (`PVC03V_DRIVE_DIAL`), `+0x04` Mode Dial (`PVC03V_MODE_DIAL`), `+0x08` Battery ADC (`PVC03V_BATTERY_ADC`), `+0x0C` Aux ADC (`PVC03V_AUX_ADC`), `+0x10` flags (`bit 1` = power-off; also `PVC03V_POWER_OFF=1`).
- **DMP GPU & Peripheral Tracing**: `PVC03V_DMP_PC_TRACE=1`, `PVC03V_DMP_TRACE=1`, `PVC03V_OSD_SELFTEST=1`, `PVC03V_OSD_SENTINEL=1`, `PVC03V_RTC_TRACE=1`, `PVC03V_I2C_TRACE=1`, `PVC03V_SP804_TRACE=1`, `PVC03V_KEY_TRACE=1`.
- **GDB Debugging**: Run `./qemu/run_gdb.sh` (listens on `tcp::1234`, paused at reset; set `PVC03V_GDB_WAIT=0` to boot immediately) and attach with `gdb-multiarch -ex "set architecture arm" -ex "target remote :1234"`.
- **Hardware Mapping Note**: GPIO/ADC button labels in `pvc03v.c` are aligned with verified real DC-S5 hardware pin assignments documented in [`docs/reference/hardware-and-fw.md`](../docs/reference/hardware-and-fw.md).
