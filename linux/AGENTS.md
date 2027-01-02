# linux/ Agent Instructions

Applies when editing CPU3 Linux components (`linux/s5netd/*`, `linux/s5_sae/*`, `linux/build_hostapd_sae.sh`). Read [`../AGENTS.md`](../AGENTS.md) first.

## Cross-CPU Contract & Hardware Rules

1. **SHM & ICC Boundaries**:
   - Shared memory is strictly fixed at `0x87A00000..0x87A5FFFF` (`384 KiB`: `128 KiB` dual rings + `256 KiB` Plan-A zero-copy pool, matching `S5_MM_NET_SHM_*` in [`sdk/include/s5_memmap.h`](../sdk/include/s5_memmap.h)).
   - Control doorbell runs over Panasonic ICC Channel 2 (`0xC002` / `/dev/icc2` via SGI14).
   - Both sides MUST use full memory barriers (`dmb sy` / `__sync_synchronize()`) around ring head/tail and `linux_ready` transitions.
2. **MT6630 Power-Rail Safety**:
   - RTOS MUST NOT cut MT6630 power rail while `hdr->linux_ready != 0`. `s5netd` must cleanly tear down `ap0` / `/dev/stpbt` / SDIO before clearing `linux_ready = 0` so CPU3 Linux never hangs in D-state during `dram_sleep`.
3. **Target Toolchain, Kernel & Invariants**:
   - Target is ARMv7 Linux `3.18.18` (`MC801` `[30] rootfs1`). Keep `s5netd` statically linked / minimal-dependency (all FDs `O_CLOEXEC`/`SOCK_CLOEXEC`, close `3..63` before `execve`, `tx_head_blocked()` for `SEND_PHYS` ordering) and `s5_sae.ko` vermagic-matched (`nm -u == ["kallsyms_lookup_name", "printk"]`, `g_active_hooks` atomic drain on `rmmod`, `ucBssIdx < 5`, `DCIMVAC + dsb sy` after `s5_dma` reads).
   - `DEVKIT_NET` firmware packing (`tools/build_net_firmware.py`) modifies ONLY `[3] program` and `[30] rootfs1` (46/48 partitions 0-byte diff vs official V2.90) and MUST pass Safe-Updater v2.1 `--strict`.
4. **Host Safety**: Never modify host Wi-Fi interfaces or system network configuration during testing.
5. **Debug Logging TODO**: `linux/s5_sae.c` (`28` kernel `printk` sites -> CPU3 `dmesg` only, zero SD writes) is intentionally untouched to avoid reflashing `[30] rootfs1`; on the next `DEVKIT_NET` base rebuild, propagate the RTOS Global Settings debug-log flag via `0x87A00000` SHM to gate `s5_sae.ko` `printk`.
6. **Zero-Reboot CPU3 Live Shell (`c3_sh`)**: `s5netd` supports authenticated one-shot `/bin/bash -c` execution via `S5_NET_MSG_C3_EXEC_REQ/ABORT/OUT/DONE` (`0x0032/0x0033/0x8032/0x8033`, single active slot, 15 s timeout, `O_CLOEXEC` + FD `3..63` closed before `execve`). Use `python3 tools/s5_ssh_dev.py --host <IP> c3 "<cmd>"` to inspect `/proc`, `iwpriv`, `dmesg`, `wpa_cli`, etc. live on CPU3 without rebooting.

## Verification

```bash
python3 tools/verify_s5_sae.py
python3 tools/run_qemu_suite.py --only netssh,lumixlab
```

Deep doc: [`docs/reference/net-and-bt.md`](../docs/reference/net-and-bt.md).
