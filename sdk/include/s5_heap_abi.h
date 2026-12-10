#ifndef S5_HEAP_ABI_H
#define S5_HEAP_ABI_H

#include <stdint.h>

/* ============================================================================
 * Luminol Unified Dynamic DRAM Heap Service (Tier 1 Managed Data Pool)
 *
 * Wholesale-from-firmware, retail-to-plugins design:
 *   - Primary backend (real DC-S5 hardware): lazily acquires ONE single 16 MiB
 *     contiguous Bank-0 Cached RWX block from Panasonic's 1.75 GiB unified DRAM
 *     allocator (0x067E2E80, tag=1, flags=0 -> 0x0FC00000..0x3FFFFFFF).
 *       * Consumes only 1 of 1,000 official handles (< 0.9% of 1.75 GiB pool)
 *       * Zero interference with burst RAW / 6K / 96MP high-res superblocks
 *       * Warm-reboot leak-proof via S5_APP_STATE_ADDR (0x07200000) sentinel:
 *         freed cleanly via 0x067E2F40 on dram_sleep power-off, and safely
 *         reclaimed/reused on warm reboot if an unexpected crash skipped teardown!
 *   - Fallback backend (single-core QEMU or if official allocator is not yet
 *     initialized / OOM): transparently falls back to the verified 4.92 MiB
 *     07_postboot3 tail cave (0x079FC000..0x07EE6FFF, guarded by "LOAD" magic).
 *   - Internal allocator:
 *       * Zero in-band headers (metadata lives in Core .bss, safe from buffer overrun)
 *       * Minimum 64-byte alignment & 64-byte size granularity (Cortex-A7 L1 D-Cache line)
 *       * Best-fit allocation + immediate left/right span coalescing on free
 *       * Automatic owner_slot tracking (works in both s5_plugin_init and runtime UI/hook
 *         callbacks via caller-PC lookup) -> 100% auto-reclaimed on hot-unload / init fail!
 * ============================================================================ */

#define S5_HEAP_BACKEND_NONE        0u /* Lazy: not yet initialized (0 B consumed) */
#define S5_HEAP_BACKEND_OFFICIAL    1u /* Official 1.75 GiB DRAM allocator (Bank 0 Cached) */
#define S5_HEAP_BACKEND_PB3_CAVE    2u /* Fallback: 07_postboot3 4.92 MiB tail cave */
#define S5_HEAP_BACKEND_HOST_MOCK   3u /* Tier 1 Host-native unit test mock pool */

#define S5_HEAP_DEFAULT_POOL_BYTES  (16u * 1024u * 1024u) /* 16 MiB wholesale Bank-0 Cached slab */
#define S5_HEAP_MIN_ALIGN           64u                   /* Cortex-A7 L1 D-Cache line */
#define S5_HEAP_MAX_ALIGN           4096u                 /* Page alignment cap */

typedef struct {
    uint32_t backend;          /* S5_HEAP_BACKEND_* */
    uint32_t pool_base;        /* Backing pool VA (Bank 0 Cached) */
    uint32_t pool_size;        /* Backing pool total bytes */
    uint32_t used_bytes;       /* Currently allocated bytes (64B-rounded) */
    uint32_t free_bytes;       /* Currently available bytes */
    uint32_t largest_free;     /* Largest contiguous free span */
    uint32_t alloc_count;      /* Number of active allocations */
    uint32_t peak_used_bytes;  /* High-water mark since boot */
    uint32_t official_handle;  /* Official 0x067E2E80 handle (0 if fallback) */
    uint32_t warm_reclaims;    /* Count of warm-reboot handle reclaims from 0x07200000 */
} S5HeapStats;

/* Core lifecycle & internal owner-tracked heap API */
void     s5_heap_init(void);
void     s5_heap_shutdown(void);
void     s5_heap_shutdown_poweroff(void);
void     s5_heap_set_loading_owner(int32_t owner_slot);
void    *s5_heap_alloc_for_owner(uint32_t size, uint32_t align, int32_t owner_slot);
void    *s5_heap_alloc(uint32_t size, uint32_t align);
void     s5_heap_free(void *ptr);
uint32_t s5_heap_free_owner(int32_t owner_slot);
void     s5_heap_get_stats(S5HeapStats *out_stats);

#endif /* S5_HEAP_ABI_H */
