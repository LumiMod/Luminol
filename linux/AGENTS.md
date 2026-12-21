# linux/ Agent Instructions

Applies when editing CPU3 Linux components (`linux/s5ldr.c`, `linux/S99-s5ldr`, `linux/s5netd*.c/.h`, `linux/s5_sae.c`, `linux/build_hostapd_sae.sh`). Read [`../AGENTS.md`](../AGENTS.md) first.

## Cross-CPU Contract & Hardware Rules

1. **Permanent Thin `rootfs1` Loader (`s5ldr`) + SD Hot-Loaded `S5BD` Bundle**:
   - `[30] rootfs1` in `DEVKIT_NET` embeds ONLY **`+3` permanent files**: `/usr/pvc/bin/s5ldr` (zero-glibc static loader), `/etc/init.d/S99-s5ldr`, and mandatory `/usr/pvc/bin/hostapd_sae` (WPA3-SAE AP daemon).
   - `s5netd` (TCP/UDP/ZC/BLE/Wi-Fi STA+SoftAP daemon) and `s5_sae.ko` (Linux 3.18 WPA3-SAE + `/proc/s5_dma` kernel module) are appended to SD `A:\S5_DK.BIN` as a trailing **`S5BD` v1 bundle** (`tools/build_devkit.py`) and hot-extracted to `/tmp/s5netd` & `/tmp/s5_sae.ko` by `s5ldr` on demand — **0 NAND reflash needed to iterate `s5netd` or `s5_sae.ko`**.
2. **SHM & ICC Boundaries**:
   - Control doorbell for `s5ldr` runs over Panasonic ICC Channel 2 (`0xC002` / `/dev/icc2` via SGI14), publishing 8 B state at `S5_MM_CPU3_LDR_STATE` (`0x879FFFF8..0x879FFFFF`).
   - Control doorbell for `s5netd` runs over Panasonic ICC Channel 3 (`0xC003` / `/dev/icc3`).
   - Data-plane shared memory is strictly fixed at `0x87A00000..0x87A5FFFF` (`384 KiB`: `128 KiB` dual rings + `256 KiB` Plan-A zero-copy pool, matching `S5_MM_NET_SHM_*` in [`sdk/include/s5_memmap.h`](../sdk/include/s5_memmap.h)).
   - Both sides MUST use full memory barriers (`dmb sy` / `__sync_synchronize()`) around ring head/tail and `linux_ready` transitions.
3. **MT6630 Power-Rail & STA/SoftAP Coexistence Safety**:
   - RTOS MUST NOT cut MT6630 power rail while `hdr->linux_ready != 0`. `s5netd` must cleanly tear down `ap0` / `wlan0` / `/dev/stpbt` / SDIO before clearing `linux_ready = 0` so CPU3 Linux never hangs in D-state during `dram_sleep`.
   - `wifi_sta_start_connect()` must tear down any active SoftAP and clear stale `ap_*` / `wifi_up` / `ipv4_be` / `if_name` telemetry before bringing up `wlan0` (`wpa_supplicant` + `udhcpc`).
4. **Target Toolchain, Kernel & Invariants**:
   - Target is ARMv7 Linux `3.18.18` (`MC801` `[30] rootfs1`). Keep `s5ldr` and `s5netd` statically linked / zero-glibc (all FDs `O_CLOEXEC`/`SOCK_CLOEXEC`, close `3..63` before `execve`, `tx_head_blocked()` for `SEND_PHYS` ordering) and `s5_sae.ko` vermagic-matched (`nm -u == ["kallsyms_lookup_name", "printk"]`, Zero-FPU, `g_active_hooks` atomic drain on `rmmod`, `ucBssIdx < 5`, `DCIMVAC + dsb sy` after `s5_dma` reads).
   - `DEVKIT_NET` firmware packing (`tools/build_net_firmware.py`) modifies ONLY `[3] program` and `[30] rootfs1` (46/48 partitions 0-byte diff vs official V2.90) and MUST pass Safe-Updater v2.2 `--strict --allow-partition rootfs1`.
5. **Host Safety**: Never modify host Wi-Fi interfaces or system network configuration during testing.
6. **Debug Logging**: `linux/s5_sae.c` kernel `printk` sites write only to CPU3 Linux in-memory `dmesg` (zero SD writes); since `s5_sae.ko` is now hot-loaded from `S5_DK.BIN` `S5BD`, future SHM debug-log gating requires zero NAND reflash.

## Verification

```bash
python3 tools/verify_s5_sae.py --strict
python3 tools/run_qemu_suite.py --only netssh,lumixlab
```

Deep doc: [`docs/reference/net-and-bt.md`](../docs/reference/net-and-bt.md).
