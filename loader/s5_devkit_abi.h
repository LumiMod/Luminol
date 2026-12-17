#ifndef S5_DEVKIT_ABI_H
#define S5_DEVKIT_ABI_H

#include <stdint.h>
#include "s5_memmap.h"
#include "s5_version.h"

/* ============================================================================
 * Lumix DC-S5 (MC801 V2.9) Clean-Slate DevKit ABI v3
 * Built strictly on top of lumix-s5-safe-updater (47/48 partitions 0-byte diff!)
 *
 * Non-colliding 03_program.bin tail RWX cave map (0x070DC95C..0x07267000):
 *   0x070DD000..0x070F7FFF (108 KB) : Plugin Arena 2 (pre-gate 03_program tail cave, 100% 0xFF)
 *   0x070F8000..0x070F9FFF (  8 KB) : LOCKED — lumix-s5-safe-updater In-Camera Gate v2.1 (5,224 B)
 *   0x070FA000..0x070FBFFF (  8 KB) : Stage-1 Minimal Bootstrapper (ZERO hardcoded feature hooks!)
 *   0x070FC000..0x070FFFFF ( 16 KB) : S5BootstrapEnv (+0x0000), Spinlock (+0x0100), 14KB DMA (+0x0400)
 *   0x07100000..0x0713FFFF (256 KB) : Hot-pluggable SD module A:\S5_DK.BIN (~80KB payload + ~49KB bss, official FDL font)
 *   0x07140000..0x071BFFFF (512 KB) : Plugin Arena 1 (contiguous RWX reclaimed from 1MB Core slot tail)
 *   0x071C0000..0x071FFFFF (256 KB) : DevLink USB-C PTP RX staging buffer (exclusive, non-arena)
 *   0x07200000..0x07201FFF (  8 KB) : Reserved App/UI shared runtime state (unused, cleared at build)
 *   0x07202000..0x07203FFF (  8 KB) : S5BootGuard (+0x00) & 4KB diagnostic ring log (+0x40)
 *                                     (safely inside 03_program cave — avoids 20_osdover @ 0x0F000000!)
 *   0x07204000..0x07204FFF (  4 KB) : Low-VA Dynamic Hook Trampoline Pool (128 x 32B slots; engine caps at 64)
 *   0x07205000..0x07266FFF (392 KB) : Plugin Arena 0 primary (total 3-segment arena = 1,012 KB RWX)
 *
 * High-VA Dynamic Hook Trampoline Pool & Shared Caves (07_postboot3.bin tail — 0 bytes patched in NAND!
 * Canonical SSOT ownership with compile-time non-overlap assertions lives in sdk/include/s5_memmap.h):
 *   0x879F7900..0x879FB8FF ( 16 KB) : High-VA Dynamic Hook Trampoline Pool (512 x 32B slots; engine caps at 128)
 *   0x87A00000..0x87A5FFFF (384 KB) : s5_net Cross-CPU Shared-Memory Rings & Zero-Copy Pools
 *   0x07A60000..0x07EE6FFF (4.53MB) : s5_heap PB3 Fallback Pool (primary heap = 16 MiB Bank-0 DRAM)
 * ============================================================================ */

#define S5_SAFE_GATE_ADDR         S5_MM_SAFE_GATE_BASE
#define S5_LOADER_CODE_ADDR       S5_MM_LOADER_CODE_BASE
#define S5_BOOT_ENV_ADDR          S5_MM_BOOT_ENV_BASE
#define S5_LOADER_LOCK_ADDR       (S5_MM_BOOT_ENV_BASE + 0x0100u)
#define S5_LOADER_DMA_BUF_ADDR    (S5_MM_BOOT_ENV_BASE + 0x0400u)
#define S5_LOADER_DMA_BUF_SIZE    14336u /* 14 KiB (0x070FC400..0x070FFBFF, inside 16 KiB BootEnv) */
#define S5_MOD_LOAD_ADDR          S5_MM_CORE_MOD_BASE
#define S5_MOD_MAX_SIZE           S5_MM_CORE_MOD_SIZE /* 256 KiB Core budget (0x07100000..0x0713FFFF) */
#define S5_APP_STATE_ADDR         S5_MM_APP_STATE_BASE
#define S5_BOOT_GUARD_ADDR        S5_MM_BOOT_GUARD_BASE
#define S5_PERSIST_LOG_ADDR       (S5_MM_BOOT_GUARD_BASE + 0x0040u)
#define S5_LOW_TRAMP_POOL_ADDR    S5_MM_LOW_TRAMP_BASE
#define S5_LOW_TRAMP_POOL_SIZE    S5_MM_LOW_TRAMP_SIZE
#define S5_HIGH_TRAMP_POOL_ADDR   S5_MM_HIGH_TRAMP_HIGH_BASE
#define S5_HIGH_TRAMP_POOL_SIZE   S5_MM_HIGH_TRAMP_SIZE

#define S5_DK_HDR_MAGIC           0x4B443553u  /* "S5DK" */
#define S5_DK_ENV_MAGIC           0x334B4453u  /* "SDK3" */
#define S5_DK_ABI_MAJOR           S5_BASE_ABI_MAJOR
#define S5_DK_ABI_MINOR           S5_BASE_ABI_MINOR
#define S5_BOOT_GUARD_MAGIC       0x47423553u  /* "S5BG" */
#define S5_BOOT_GUARD_MAX_FAILS   2u

#define S5_LOAD_OK                0u
#define S5_LOAD_ERR_NOT_FOUND     1u
#define S5_LOAD_ERR_BAD_HDR       2u
#define S5_LOAD_ERR_BAD_CRC       3u
#define S5_LOAD_ERR_IO            4u
#define S5_LOAD_ERR_SAFE_MODE     5u
#define S5_LOAD_ERR_VER_MISMATCH  6u

#define S5_ENTRY_OK                   0
#define S5_ENTRY_ERR_GENERIC         (-1)
#define S5_ENTRY_ERR_VER_MISMATCH    (-2)
#define S5_VER_MISMATCH_COOLDOWN_MS  5000u

typedef struct {
    uint32_t magic;            /* S5_BOOT_GUARD_MAGIC */
    uint32_t consecutive_fail; /* incremented before entry, cleared to 0 after entry returns 0 */
    uint32_t total_boots;
    uint32_t last_crc32;
} S5BootGuard;

/* Ultra-clean Stage-1 -> SD Module bootstrap environment (ZERO hardcoded app callbacks!) */
typedef struct {
    uint32_t magic;            /* +0x00: S5_DK_ENV_MAGIC ("SDK3") */
    uint16_t abi_major;        /* +0x04: 3 */
    uint16_t abi_minor;        /* +0x06: S5_DK_ABI_MINOR (2) */
    uint32_t struct_size;      /* +0x08: sizeof(S5BootstrapEnv) */
    uint8_t  loaded;           /* +0x0C: 1 once S5_DK.BIN init succeeded */
    uint8_t  safe_mode;        /* +0x0D: 1 if boot-loop breaker tripped -> stock only */
    uint8_t  load_err;         /* +0x0E: S5_LOAD_* */
    uint8_t  drive_idx;        /* +0x0F: 0='A', 1='B' */
    uint32_t probe_attempts;   /* +0x10: supports hot-insert retry */
    uint32_t mod_size;         /* +0x14 */
    uint32_t mod_crc32;        /* +0x18 */
    /* Low-level hardware primitives shared by Stage-1 loader */
    void     (*dcache_clean)(uint32_t addr, uint32_t bytes);
    void     (*dcache_clean_inv)(uint32_t addr, uint32_t bytes);
    void     (*icache_sync_smp)(uint32_t addr, uint32_t bytes);
    uint32_t (*crc32)(const uint8_t *buf, uint32_t len);
    void    *dma_bounce_buf;
    uint32_t dma_bounce_size;
    /* ABI v3.1 telemetry (appended for 100% backward compatibility via struct_size) */
    uint32_t stage1_ms;        /* Stage-1 SD read + CRC32 + BSS zero duration in ms */
    /* ABI v3.2 version handshake (appended after stage1_ms; refreshed on every boot attempt) */
    uint32_t ver_magic;        /* +0x38: S5_VER_HANDSHAKE_MAGIC ("S5VR") */
    uint32_t base_version;     /* +0x3C: S5_BASE_VERSION (auto-derived Stage-1 version) */
    uint32_t last_probe_ms;    /* +0x40: SYSTIM ms of last VER_MISMATCH (cooldown; auto-resets on dram_sleep wake) */
} S5BootstrapEnv;

_Static_assert(sizeof(S5BootstrapEnv) <= 0x100u,
               "S5BootstrapEnv overflows into S5_LOADER_LOCK_ADDR (+0x0100)");
_Static_assert(S5_LOADER_DMA_BUF_ADDR + S5_LOADER_DMA_BUF_SIZE <= S5_MOD_LOAD_ADDR,
               "Stage-1 DMA bounce buffer overflows BootEnv into Core slot");

/* 48-byte binary header at offset 0 of A:\S5_DK.BIN / B:\S5_DK.BIN */
typedef struct {
    uint32_t magic;        /* +0x00: S5_DK_HDR_MAGIC ("S5DK") */
    uint32_t abi_major;    /* +0x04: S5_DK_ABI_MAJOR (3) */
    uint32_t load_addr;    /* +0x08: must equal S5_MOD_LOAD_ADDR (0x07100000) */
    uint32_t entry_addr;   /* +0x0C: Thumb address (|1) of s5_devkit_main(volatile S5BootstrapEnv *env) */
    uint32_t payload_size; /* +0x10: 4-byte padded bytes following this 48B header */
    uint32_t bss_size;     /* +0x14: bytes to zero at load_addr + payload_size */
    uint32_t crc32;        /* +0x18: IEEE 802.3 CRC32 over payload[0..payload_size) */
    uint32_t flags;        /* +0x1C: reserved, 0 */
    uint32_t ver_magic;    /* +0x20: S5_VER_HANDSHAKE_MAGIC ("S5VR") */
    uint32_t base_version; /* +0x24: required Stage-1 Base version (S5_BASE_VERSION) */
    uint32_t core_version; /* +0x28: this Stage-2 Core SDK version (S5_CORE_VERSION) */
    uint32_t reserved;     /* +0x2C: reserved, 0 (48 B total, 16B-aligned) */
} S5DevKitHeader;

_Static_assert(sizeof(S5DevKitHeader) == 48u, "S5DevKitHeader must be 48 bytes");

typedef int (*s5_devkit_entry_fn)(volatile S5BootstrapEnv *env);

#endif /* S5_DEVKIT_ABI_H */
