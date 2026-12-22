#ifndef S5_MEMMAP_H
#define S5_MEMMAP_H

#include <stdint.h>

/* ============================================================================
 * Luminol Single Source of Truth (SSOT) Memory Map — Lumix DC-S5 (MC801 V2.90)
 *
 * Canonical ownership registry for EVERY carved region in:
 *   1. 03_program.bin tail RWX cave (0x070DD000..0x07266FFF, 1,576 KiB)
 *   2. 07_postboot3.bin tail cave   (0x079F7900..0x07EE6FFF, 0 B NAND patch)
 *
 * Compile-time _Static_assert checks enforce strict monotonicity and zero
 * overlap between every adjacent region. Never hardcode cave addresses outside
 * this header!
 * ============================================================================ */

/* --- 1. 03_program.bin Tail RWX Cave (0x070DD000..0x07266FFF) --- */
#define S5_MM_PROG_CAVE_LO         0x070DD000u
#define S5_MM_PROG_CAVE_HI         0x07267000u

#define S5_MM_PLG_ARENA2_BASE      0x070DD000u
#define S5_MM_PLG_ARENA2_SIZE      0x0001B000u /* 108 KiB: Plugin Arena 2 */

#define S5_MM_SAFE_GATE_BASE       0x070F8000u
#define S5_MM_SAFE_GATE_SIZE       0x00002000u /*   8 KiB: LOCKED Safe-Updater Gate v2.2 (5,384 B) */

#define S5_MM_LOADER_CODE_BASE     0x070FA000u
#define S5_MM_LOADER_CODE_SIZE     0x00002000u /*   8 KiB: Stage-1 Minimal Bootstrapper */

#define S5_MM_BOOT_ENV_BASE        0x070FC000u
#define S5_MM_BOOT_ENV_SIZE        0x00004000u /*  16 KiB: BootEnv + Spinlock + Stage-1 DMA */

#define S5_MM_CORE_MOD_BASE        0x07100000u
#define S5_MM_CORE_MOD_SIZE        0x00040000u /* 256 KiB: Stage-2 Core (A:\S5_DK.BIN) */

#define S5_MM_PLG_ARENA1_BASE      0x07140000u
#define S5_MM_PLG_ARENA1_SIZE      0x00080000u /* 512 KiB: Plugin Arena 1 */

#define S5_MM_DEVLINK_STAGE_BASE   0x071C0000u
#define S5_MM_DEVLINK_STAGE_SIZE   0x00040000u /* 256 KiB: USB-C PTP DevLink RX Staging */

#define S5_MM_APP_STATE_BASE       0x07200000u
#define S5_MM_APP_STATE_SIZE       0x00002000u /*   8 KiB: Warm-Persist Control (HeapPersistRec) */

#define S5_MM_BOOT_GUARD_BASE      0x07202000u
#define S5_MM_BOOT_GUARD_SIZE      0x00002000u /*   8 KiB: S5BootGuard (+0x00) & 4K Ring Log (+0x40) */

#define S5_MM_LOW_TRAMP_BASE       0x07204000u
#define S5_MM_LOW_TRAMP_SIZE       0x00001000u /*   4 KiB: Low-VA Hook Trampoline Pool */

#define S5_MM_PLG_ARENA0_BASE      0x07205000u
#define S5_MM_PLG_ARENA0_SIZE      0x00062000u /* 392 KiB: Plugin Arena 0 */

/* --- 2. 07_postboot3.bin Tail Cave (Low-VA 0x079F7900..0x07EE6FFF, High-VA +0x80000000) --- */
#define S5_MM_PB3_CAVE_LO          0x079F7900u
#define S5_MM_PB3_CAVE_HI          0x07EE7000u

#define S5_MM_HIGH_TRAMP_LOW_BASE      0x079F7900u
#define S5_MM_HIGH_TRAMP_HIGH_BASE     0x879F7900u
#define S5_MM_HIGH_TRAMP_SIZE          0x00004000u /*  16 KiB: High-VA Hook Trampoline Pool */

#define S5_MM_CPU3_LDR_STATE_LOW_BASE  0x079FFFF8u
#define S5_MM_CPU3_LDR_STATE_HIGH_BASE 0x879FFFF8u
#define S5_MM_CPU3_LDR_STATE_SIZE      0x00000008u /*     8 B: CPU3 s5ldr Status (+0) & Marker (+4) */

#define S5_MM_NET_SHM_LOW_BASE         0x07A00000u
#define S5_MM_NET_SHM_HIGH_BASE        0x87A00000u
#define S5_MM_NET_SHM_SIZE             0x00060000u /* 384 KiB: s5_net Cross-CPU SHM */

#define S5_MM_PB3_HEAP_BASE        0x07A60000u
#define S5_MM_PB3_HEAP_SIZE        0x00487000u /* 4.53 MiB: s5_heap PB3 Fallback Pool */

/* --- 3. Bank-0 Cached Managed DRAM Bounds --- */
#define S5_MM_BANK0_CACHED_LO      0x07000000u
#define S5_MM_BANK0_CACHED_HI      0x40000000u
#define S5_MM_DRAM_ALLOC_LO        0x0FC00000u
#define S5_MM_DRAM_ALLOC_HI        0x40000000u

/* ============================================================================
 * Compile-Time Non-Overlap Invariants (Fail Build Immediately on Collision!)
 * ============================================================================ */
_Static_assert(S5_MM_PLG_ARENA2_BASE >= S5_MM_PROG_CAVE_LO, "Arena2 underflows prog cave");
_Static_assert(S5_MM_PLG_ARENA2_BASE + S5_MM_PLG_ARENA2_SIZE <= S5_MM_SAFE_GATE_BASE, "Arena2 overlaps SafeGate");
_Static_assert(S5_MM_SAFE_GATE_BASE + S5_MM_SAFE_GATE_SIZE <= S5_MM_LOADER_CODE_BASE, "SafeGate overlaps Loader");
_Static_assert(S5_MM_LOADER_CODE_BASE + S5_MM_LOADER_CODE_SIZE <= S5_MM_BOOT_ENV_BASE, "Loader overlaps BootEnv");
_Static_assert(S5_MM_BOOT_ENV_BASE + S5_MM_BOOT_ENV_SIZE <= S5_MM_CORE_MOD_BASE, "BootEnv overlaps Core");
_Static_assert(S5_MM_CORE_MOD_BASE + S5_MM_CORE_MOD_SIZE <= S5_MM_PLG_ARENA1_BASE, "Core overlaps Arena1");
_Static_assert(S5_MM_PLG_ARENA1_BASE + S5_MM_PLG_ARENA1_SIZE <= S5_MM_DEVLINK_STAGE_BASE, "Arena1 overlaps DevLink");
_Static_assert(S5_MM_DEVLINK_STAGE_BASE + S5_MM_DEVLINK_STAGE_SIZE <= S5_MM_APP_STATE_BASE, "DevLink overlaps AppState");
_Static_assert(S5_MM_APP_STATE_BASE + S5_MM_APP_STATE_SIZE <= S5_MM_BOOT_GUARD_BASE, "AppState overlaps BootGuard");
_Static_assert(S5_MM_BOOT_GUARD_BASE + S5_MM_BOOT_GUARD_SIZE <= S5_MM_LOW_TRAMP_BASE, "BootGuard overlaps LowTramp");
_Static_assert(S5_MM_LOW_TRAMP_BASE + S5_MM_LOW_TRAMP_SIZE <= S5_MM_PLG_ARENA0_BASE, "LowTramp overlaps Arena0");
_Static_assert(S5_MM_PLG_ARENA0_BASE + S5_MM_PLG_ARENA0_SIZE <= S5_MM_PROG_CAVE_HI, "Arena0 overflows prog cave");

_Static_assert(S5_MM_HIGH_TRAMP_LOW_BASE >= S5_MM_PB3_CAVE_LO, "HighTramp underflows PB3 cave");
_Static_assert(S5_MM_HIGH_TRAMP_LOW_BASE + S5_MM_HIGH_TRAMP_SIZE <= S5_MM_CPU3_LDR_STATE_LOW_BASE, "HighTramp overlaps Cpu3LdrState");
_Static_assert(S5_MM_CPU3_LDR_STATE_LOW_BASE + S5_MM_CPU3_LDR_STATE_SIZE <= S5_MM_NET_SHM_LOW_BASE, "Cpu3LdrState overlaps NetSHM");
_Static_assert(S5_MM_HIGH_TRAMP_LOW_BASE + S5_MM_HIGH_TRAMP_SIZE <= S5_MM_NET_SHM_LOW_BASE, "HighTramp overlaps NetSHM");
_Static_assert(S5_MM_NET_SHM_LOW_BASE + S5_MM_NET_SHM_SIZE <= S5_MM_PB3_HEAP_BASE, "NetSHM overlaps PB3Heap");
_Static_assert(S5_MM_PB3_HEAP_BASE + S5_MM_PB3_HEAP_SIZE <= S5_MM_PB3_CAVE_HI, "PB3Heap overflows PB3 cave");
_Static_assert(S5_MM_CPU3_LDR_STATE_HIGH_BASE == S5_MM_CPU3_LDR_STATE_LOW_BASE + 0x80000000u, "Cpu3LdrState High/Low alias mismatch");
_Static_assert(S5_MM_NET_SHM_HIGH_BASE == S5_MM_NET_SHM_LOW_BASE + 0x80000000u, "NetSHM High/Low alias mismatch");
_Static_assert(S5_MM_HIGH_TRAMP_HIGH_BASE == S5_MM_HIGH_TRAMP_LOW_BASE + 0x80000000u, "HighTramp High/Low alias mismatch");

#endif /* S5_MEMMAP_H */
