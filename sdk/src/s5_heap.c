/* Luminol Unified Dynamic DRAM Heap Service (s5_heap.c)
 *
 * Wholesale 16 MiB Bank-0 Cached slab from Panasonic's 1.75 GiB unified DRAM
 * allocator (0x067E2E80 / 0x067E2F40 / 0x067E30C8 / 0x067E310C), with automatic
 * warm-reboot leak guard @ S5_APP_STATE_ADDR (0x07200000) and transparent fallback
 * to the verified 4.53 MiB 07_postboot3 tail cave (0x07A60000..0x07EE6FFF).
 */
#include "s5_heap_abi.h"
#include "s5_plugin_abi.h"
#include "s5_sdk.h"

#define S5_DRAM_INIT_FLAG_VA    0x08AB0F98u /* 1 once uiTSK001 ran 0x067E2E5C */
#define S5_DRAM_BANK0_LO        S5_MM_DRAM_ALLOC_LO
#define S5_DRAM_BANK0_HI        S5_MM_DRAM_ALLOC_HI
#define S5_DRAM_TAG_BANK0       1u          /* Class 0: upward from Superblock 0 (Bank 0 Cached) */

#define S5_PB3_FALLBACK_ADDR    S5_MM_PB3_HEAP_BASE /* SSOT: 0x07A60000..0x07EE6FFF = 4.53 MiB RW */
#define S5_PB3_FALLBACK_SIZE    S5_MM_PB3_HEAP_SIZE

#define S5_HEAP_PERSIST_ADDR    S5_APP_STATE_ADDR /* 0x07200000 (survives dram_sleep!) */
#define S5_HEAP_PERSIST_MAGIC   0x50483553u       /* "S5HP" */

#define S5_HEAP_MAX_ALLOCS      128u
#define S5_HEAP_MAX_FREE        (S5_HEAP_MAX_ALLOCS + 1u)

typedef struct {
    uint32_t magic;
    uint32_t handle;
    uint32_t base_va;
    uint32_t size;
    uint32_t crc32;
} S5HeapPersistRec;

typedef struct {
    uintptr_t base;
    uint32_t  size;
    uint8_t   used;
    uint8_t   pad[3];
} S5HeapSpan;

typedef struct {
    uintptr_t base;       /* Raw span start (64B-aligned) */
    uint32_t  size;       /* Raw span size (64B-aligned, covers alignment padding if >64B) */
    uintptr_t user_ptr;   /* Aligned pointer returned to caller */
    int8_t    owner_slot; /* -1 = Core/system, 0..15 = plugin slot */
    uint8_t   used;
    uint8_t   pad[2];
} S5HeapAllocRec;

#ifdef S5_HOST_TEST
static uint8_t           s_host_heap_mem[262144] __attribute__((aligned(64)));
#endif

static S5HeapSpan        s_free_spans[S5_HEAP_MAX_FREE];
static S5HeapAllocRec    s_allocs[S5_HEAP_MAX_ALLOCS];
static S5HeapStats       s_stats;
static const char       *s_heap_pool_msg      = 0;
static uint8_t           s_heap_init_logged   = 0u;
static int32_t           s_heap_loading_owner = -1;
static S5TaskMutex       s_heap_lock = S5_TASK_MUTEX_INIT;

static void heap_lock_acquire(void) {
    s5_mutex_lock(&s_heap_lock);
}

static void heap_lock_release(void) {
    s5_mutex_unlock(&s_heap_lock);
}

static void heap_reset_tables_unlocked(uintptr_t pool_base, uint32_t pool_size) {
    for (uint32_t i = 0u; i < S5_HEAP_MAX_FREE; ++i) {
        s_free_spans[i].base = 0u;
        s_free_spans[i].size = 0u;
        s_free_spans[i].used = 0u;
    }
    for (uint32_t i = 0u; i < S5_HEAP_MAX_ALLOCS; ++i) {
        s_allocs[i].base       = 0u;
        s_allocs[i].size       = 0u;
        s_allocs[i].user_ptr   = 0u;
        s_allocs[i].owner_slot = -1;
        s_allocs[i].used       = 0u;
    }

    if (pool_base != 0u && pool_size >= S5_HEAP_MIN_ALIGN) {
        uintptr_t aligned_base = (pool_base + (uintptr_t)(S5_HEAP_MIN_ALIGN - 1u)) & ~(uintptr_t)(S5_HEAP_MIN_ALIGN - 1u);
        uint32_t lost = (uint32_t)(aligned_base - pool_base);
        uint32_t aligned_size = (pool_size > lost) ? ((pool_size - lost) & ~(S5_HEAP_MIN_ALIGN - 1u)) : 0u;
        s_free_spans[0].base = aligned_base;
        s_free_spans[0].size = aligned_size;
        s_free_spans[0].used = (aligned_size > 0u) ? 1u : 0u;
        s_stats.pool_base    = (uint32_t)aligned_base;
        s_stats.pool_size    = aligned_size;
        s_stats.free_bytes   = aligned_size;
        s_stats.largest_free = aligned_size;
    } else {
        s_stats.pool_base    = 0u;
        s_stats.pool_size    = 0u;
        s_stats.free_bytes   = 0u;
        s_stats.largest_free = 0u;
    }
    s_stats.used_bytes      = 0u;
    s_stats.alloc_count     = 0u;
    s_stats.peak_used_bytes = 0u;
}

static void heap_recalc_stats_unlocked(void) {
    uint32_t free_b = 0u;
    uint32_t max_f  = 0u;
    for (uint32_t i = 0u; i < S5_HEAP_MAX_FREE; ++i) {
        if (s_free_spans[i].used) {
            free_b += s_free_spans[i].size;
            if (s_free_spans[i].size > max_f)
                max_f = s_free_spans[i].size;
        }
    }
    uint32_t used_b = 0u;
    uint32_t cnt    = 0u;
    for (uint32_t i = 0u; i < S5_HEAP_MAX_ALLOCS; ++i) {
        if (s_allocs[i].used) {
            used_b += s_allocs[i].size;
            cnt++;
        }
    }
    s_stats.used_bytes   = used_b;
    s_stats.free_bytes   = free_b;
    s_stats.largest_free = max_f;
    s_stats.alloc_count  = cnt;
    if (used_b > s_stats.peak_used_bytes)
        s_stats.peak_used_bytes = used_b;
}

#ifndef S5_HOST_TEST
static volatile S5HeapPersistRec *heap_persist_ptr(void) {
    return (volatile S5HeapPersistRec *)(uintptr_t)S5_HEAP_PERSIST_ADDR;
}

static uint32_t heap_persist_crc(const S5HeapPersistRec *r) {
    return s5_crc32_fast((const uint8_t *)r, 16u);
}

static void heap_persist_write(uint32_t handle, uint32_t base_va, uint32_t size) {
    S5HeapPersistRec tmp;
    tmp.magic   = S5_HEAP_PERSIST_MAGIC;
    tmp.handle  = handle;
    tmp.base_va = base_va;
    tmp.size    = size;
    tmp.crc32   = heap_persist_crc(&tmp);

    volatile S5HeapPersistRec *dst = heap_persist_ptr();
    dst->handle  = tmp.handle;
    dst->base_va = tmp.base_va;
    dst->size    = tmp.size;
    dst->crc32   = tmp.crc32;
    __asm__ volatile("dmb sy" ::: "memory");
    dst->magic   = tmp.magic;
    s5_dcache_clean(S5_HEAP_PERSIST_ADDR, (uint32_t)sizeof(S5HeapPersistRec));
}

static void heap_persist_clear(void) {
    volatile S5HeapPersistRec *dst = heap_persist_ptr();
    dst->magic   = 0u;
    dst->handle  = 0u;
    dst->base_va = 0u;
    dst->size    = 0u;
    dst->crc32   = 0u;
    s5_dcache_clean(S5_HEAP_PERSIST_ADDR, (uint32_t)sizeof(S5HeapPersistRec));
}

static int heap_is_valid_bank0(uint32_t pa, uint32_t size) {
    if (size == 0u || pa < S5_DRAM_BANK0_LO || pa >= S5_DRAM_BANK0_HI)
        return 0;
    if (size > S5_DRAM_BANK0_HI - pa)
        return 0;
    return 1;
}
#endif

static int heap_is_valid_handle(uint32_t h) {
    return (h != 0u && (h & 0xFFFF0000u) != 0xFFFF0000u) ? 1 : 0;
}

static int heap_ensure_backend_unlocked(void) {
    if (s_stats.backend != S5_HEAP_BACKEND_NONE)
        return 1;

#ifdef S5_HOST_TEST
    s_stats.backend         = S5_HEAP_BACKEND_HOST_MOCK;
    s_stats.official_handle = 0u;
    heap_reset_tables_unlocked((uintptr_t)s_host_heap_mem, (uint32_t)sizeof(s_host_heap_mem));
    return 1;
#else
    /* 1. Try Panasonic's 1.75 GiB unified DRAM allocator (0x067E2E80) if initialized by uiTSK001 */
    uint32_t dram_ready = *(const volatile uint32_t *)(uintptr_t)S5_DRAM_INIT_FLAG_VA;
    if (dram_ready == 1u) {
        /* 1A. Warm-reboot leak guard: reclaim a still-live official handle saved at 0x07200000 */
        volatile S5HeapPersistRec *pr = heap_persist_ptr();
        S5HeapPersistRec snap;
        snap.magic   = pr->magic;
        snap.handle  = pr->handle;
        snap.base_va = pr->base_va;
        snap.size    = pr->size;
        snap.crc32   = pr->crc32;
        if (snap.magic == S5_HEAP_PERSIST_MAGIC &&
            snap.crc32 == heap_persist_crc(&snap) &&
            heap_is_valid_handle(snap.handle) &&
            heap_is_valid_bank0(snap.base_va, snap.size)) {
            uint32_t live_pa = s5_fw_dram_get_addr(snap.handle);
            uint32_t live_sz = s5_fw_dram_get_size(snap.handle);
            if (live_pa == snap.base_va && live_sz >= snap.size) {
                s_stats.backend         = S5_HEAP_BACKEND_OFFICIAL;
                s_stats.official_handle = snap.handle;
                s_stats.warm_reclaims++;
                heap_reset_tables_unlocked(snap.base_va, snap.size);
                s_heap_pool_msg = "[heap] reclaimed warm-reboot 16M Bank0 slab\n";
                if (S5_LOG_ENABLED()) {
                    s5_log_str(s_heap_pool_msg);
                    s_heap_init_logged = 1u;
                }
                return 1;
            }
            heap_persist_clear();
        }

        /* 1B. Fresh wholesale allocation: try 16 MiB, fallback to 8 MiB if tight */
        static const uint32_t TRY_SIZES[2] = { S5_HEAP_DEFAULT_POOL_BYTES, 8u * 1024u * 1024u };
        for (uint32_t t = 0u; t < 2u; ++t) {
            uint32_t want = TRY_SIZES[t];
            uint32_t h = s5_fw_dram_alloc(want, S5_DRAM_TAG_BANK0, 0u);
            if (!heap_is_valid_handle(h))
                continue;
            uint32_t pa = s5_fw_dram_get_addr(h);
            uint32_t sz = s5_fw_dram_get_size(h);
            if (heap_is_valid_bank0(pa, want) && sz >= want) {
                s_stats.backend         = S5_HEAP_BACKEND_OFFICIAL;
                s_stats.official_handle = h;
                heap_persist_write(h, pa, want);
                heap_reset_tables_unlocked(pa, want);
                s_heap_pool_msg = "[heap] acquired official Bank0 Cached DRAM slab\n";
                if (S5_LOG_ENABLED()) {
                    s5_log_str(s_heap_pool_msg);
                    s_heap_init_logged = 1u;
                }
                return 1;
            }
            /* Strictly reject Bank-1 Uncached or malformed addresses and return handle immediately */
            (void)s5_fw_dram_free(h);
        }
    }

    /* 2. Fallback backend: verified 4.53 MiB 07_postboot3 tail cave (QEMU / early-boot / OOM) */
    if (*(const volatile uint32_t *)(uintptr_t)S5_PB3_BASE_ADDR == S5_PB3_LOAD_MAGIC) {
        s_stats.backend         = S5_HEAP_BACKEND_PB3_CAVE;
        s_stats.official_handle = 0u;
        heap_reset_tables_unlocked(S5_PB3_FALLBACK_ADDR, S5_PB3_FALLBACK_SIZE);
        s_heap_pool_msg = "[heap] using 4.53M PB3 cave fallback pool\n";
        if (S5_LOG_ENABLED()) {
            s5_log_str(s_heap_pool_msg);
            s_heap_init_logged = 1u;
        }
        return 1;
    }

    return 0;
#endif
}

static void heap_span_return_unlocked(uintptr_t base, uint32_t size) {
    if (base == 0u || size == 0u) return;
    uintptr_t end = base + (uintptr_t)size;
    int left_idx  = -1;
    int right_idx = -1;

    for (uint32_t i = 0u; i < S5_HEAP_MAX_FREE; ++i) {
        if (!s_free_spans[i].used) continue;
        if (s_free_spans[i].base + s_free_spans[i].size == base)
            left_idx = (int)i;
        else if (end == s_free_spans[i].base)
            right_idx = (int)i;
    }

    if (left_idx >= 0 && right_idx >= 0) {
        s_free_spans[left_idx].size += size + s_free_spans[right_idx].size;
        s_free_spans[right_idx].used = 0u;
        s_free_spans[right_idx].size = 0u;
        return;
    }
    if (left_idx >= 0) {
        s_free_spans[left_idx].size += size;
        return;
    }
    if (right_idx >= 0) {
        s_free_spans[right_idx].base  = base;
        s_free_spans[right_idx].size += size;
        return;
    }

    for (uint32_t i = 0u; i < S5_HEAP_MAX_FREE; ++i) {
        if (!s_free_spans[i].used) {
            s_free_spans[i].base = base;
            s_free_spans[i].size = size;
            s_free_spans[i].used = 1u;
            return;
        }
    }
}

static uint32_t heap_normalize_align(uint32_t align) {
    if (align <= S5_HEAP_MIN_ALIGN) return S5_HEAP_MIN_ALIGN;
    if (align >= S5_HEAP_MAX_ALIGN) return S5_HEAP_MAX_ALIGN;
    uint32_t p = S5_HEAP_MIN_ALIGN;
    while (p < align) p <<= 1;
    return p;
}

static void *heap_alloc_unlocked(uint32_t size, uint32_t align, int32_t owner_slot) {
    if (size == 0u) return 0;
    if (!heap_ensure_backend_unlocked()) return 0;

    uint32_t a = heap_normalize_align(align);
    uint32_t req = (size + (S5_HEAP_MIN_ALIGN - 1u)) & ~(S5_HEAP_MIN_ALIGN - 1u);
    if (req < size) return 0; /* overflow guard */

    /* Find free alloc metadata slot first */
    int rec_idx = -1;
    for (uint32_t i = 0u; i < S5_HEAP_MAX_ALLOCS; ++i) {
        if (!s_allocs[i].used) { rec_idx = (int)i; break; }
    }
    if (rec_idx < 0) return 0;

    /* Best-fit search across coalesced free spans, respecting requested alignment `a` */
    int best_idx = -1;
    uint32_t  best_span_sz = 0xFFFFFFFFu;
    uintptr_t best_user    = 0u;
    uint32_t  best_prefix  = 0u;

    for (uint32_t i = 0u; i < S5_HEAP_MAX_FREE; ++i) {
        if (!s_free_spans[i].used) continue;
        uintptr_t sb = s_free_spans[i].base;
        uint32_t  ss = s_free_spans[i].size;
        uintptr_t aligned = (sb + (uintptr_t)(a - 1u)) & ~(uintptr_t)(a - 1u);
        if (aligned < sb) continue;
        uintptr_t prefix_u = aligned - sb;
        if (prefix_u > (uintptr_t)ss || ss - (uint32_t)prefix_u < req) continue;
        if (ss < best_span_sz) {
            best_span_sz = ss;
            best_idx     = (int)i;
            best_user    = aligned;
            best_prefix  = (uint32_t)prefix_u;
        }
    }
    if (best_idx < 0) return 0;

    S5HeapSpan *sp = &s_free_spans[best_idx];
    uintptr_t orig_base = sp->base;
    uintptr_t orig_end  = sp->base + (uintptr_t)sp->size;
    uintptr_t take_end  = best_user + (uintptr_t)req;

    /* Update chosen span: keep tail in-place (or free if empty) and return prefix if any */
    if (take_end < orig_end) {
        sp->base = take_end;
        sp->size = (uint32_t)(orig_end - take_end);
    } else {
        sp->used = 0u;
        sp->size = 0u;
    }

    uintptr_t rec_base = best_user;
    uint32_t  rec_size = req;
    if (best_prefix > 0u) {
        /* Try returning prefix as its own free span; if free table is full, fold into alloc */
        int free_slot = -1;
        for (uint32_t i = 0u; i < S5_HEAP_MAX_FREE; ++i) {
            if (!s_free_spans[i].used) { free_slot = (int)i; break; }
        }
        if (free_slot >= 0) {
            s_free_spans[free_slot].base = orig_base;
            s_free_spans[free_slot].size = best_prefix;
            s_free_spans[free_slot].used = 1u;
        } else {
            rec_base = orig_base;
            rec_size = best_prefix + req;
        }
    }

    s_allocs[rec_idx].base       = rec_base;
    s_allocs[rec_idx].size       = rec_size;
    s_allocs[rec_idx].user_ptr   = best_user;
    s_allocs[rec_idx].owner_slot = (int8_t)owner_slot;
    s_allocs[rec_idx].used       = 1u;

    heap_recalc_stats_unlocked();
    return (void *)(uintptr_t)best_user;
}

/* ========================= PUBLIC LIFECYCLE & PLUGIN API ========================= */

void s5_heap_init(void) {
    s5_mutex_init(&s_heap_lock);
    s_heap_loading_owner = -1;
    s_heap_pool_msg      = 0;
    s_heap_init_logged   = 0u;
    uint8_t *p = (uint8_t *)&s_stats;
    for (uint32_t i = 0u; i < sizeof(s_stats); ++i) p[i] = 0u;
    heap_reset_tables_unlocked(0u, 0u);
}

void s5_heap_log_init_status(void) {
    if (!S5_LOG_ENABLED()) return;
    heap_lock_acquire();
    if (!s_heap_init_logged && s_heap_pool_msg) {
        s5_log_str(s_heap_pool_msg);
        s_heap_init_logged = 1u;
    }
    heap_lock_release();
}

void s5_heap_shutdown(void) {
    heap_lock_acquire();
    uint32_t h = s_stats.official_handle;
    uint32_t backend = s_stats.backend;
    s_stats.backend         = S5_HEAP_BACKEND_NONE;
    s_stats.official_handle = 0u;
    s_heap_pool_msg         = 0;
    s_heap_init_logged      = 0u;
    heap_reset_tables_unlocked(0u, 0u);
    if (backend == S5_HEAP_BACKEND_OFFICIAL && heap_is_valid_handle(h)) {
#ifndef S5_HOST_TEST
        heap_persist_clear();
        (void)s5_fw_dram_free(h);
#endif
    }
    heap_lock_release();
}

void s5_heap_shutdown_poweroff(void) {
    int got_lock = s5_mutex_trylock_bounded(&s_heap_lock, 1024u);
    uint32_t h = s_stats.official_handle;
    uint32_t backend = s_stats.backend;
    s_stats.backend         = S5_HEAP_BACKEND_NONE;
    s_stats.official_handle = 0u;
    s_heap_pool_msg         = 0;
    s_heap_init_logged      = 0u;
    heap_reset_tables_unlocked(0u, 0u);
    if (backend == S5_HEAP_BACKEND_OFFICIAL && heap_is_valid_handle(h)) {
#ifndef S5_HOST_TEST
        heap_persist_clear();
        (void)s5_fw_dram_free(h);
#endif
    }
    if (got_lock)
        heap_lock_release();
}

void s5_heap_set_loading_owner(int32_t owner_slot) {
    heap_lock_acquire();
    s_heap_loading_owner = owner_slot;
    heap_lock_release();
}

void *s5_heap_alloc_for_owner(uint32_t size, uint32_t align, int32_t owner_slot) {
    heap_lock_acquire();
    void *ptr = heap_alloc_unlocked(size, align, owner_slot);
    heap_lock_release();
    return ptr;
}

void *s5_heap_alloc(uint32_t size, uint32_t align) {
    int32_t owner;
#ifndef S5_HOST_TEST
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1u;
    owner = s5_plugin_find_owner_by_pc(caller_pc);
    /* Core runtime code (MOD_CODE) ALWAYS owns its own allocations (-1), so concurrent
     * DevLink hot-load on the USB PTP task can never hijack Core heap ownership!
     * External/synthetic callers (e.g. QEMU harness) fall back to s_heap_loading_owner. */
    if (owner < 0) {
        if (caller_pc >= S5_MOD_LOAD_ADDR && caller_pc < S5_MOD_LOAD_ADDR + S5_MOD_MAX_SIZE)
            owner = -1;
        else
            owner = s_heap_loading_owner;
    }
#else
    owner = s_heap_loading_owner;
#endif
    return s5_heap_alloc_for_owner(size, align, owner);
}

void s5_heap_free(void *ptr) {
    if (!ptr) return;
    uintptr_t target = (uintptr_t)ptr;
    heap_lock_acquire();
    for (uint32_t i = 0u; i < S5_HEAP_MAX_ALLOCS; ++i) {
        if (s_allocs[i].used && s_allocs[i].user_ptr == target) {
            uintptr_t b = s_allocs[i].base;
            uint32_t  s = s_allocs[i].size;
            s_allocs[i].used       = 0u;
            s_allocs[i].base       = 0u;
            s_allocs[i].size       = 0u;
            s_allocs[i].user_ptr   = 0u;
            s_allocs[i].owner_slot = -1;
            heap_span_return_unlocked(b, s);
            heap_recalc_stats_unlocked();
            break;
        }
    }
    heap_lock_release();
}

uint32_t s5_heap_free_owner(int32_t owner_slot) {
    if (owner_slot < 0) return 0u;
    uint32_t freed = 0u;
    heap_lock_acquire();
    for (uint32_t i = 0u; i < S5_HEAP_MAX_ALLOCS; ++i) {
        if (s_allocs[i].used && s_allocs[i].owner_slot == (int8_t)owner_slot) {
            uintptr_t b = s_allocs[i].base;
            uint32_t  s = s_allocs[i].size;
            s_allocs[i].used       = 0u;
            s_allocs[i].base       = 0u;
            s_allocs[i].size       = 0u;
            s_allocs[i].user_ptr   = 0u;
            s_allocs[i].owner_slot = -1;
            heap_span_return_unlocked(b, s);
            freed++;
        }
    }
    if (freed > 0u)
        heap_recalc_stats_unlocked();
    heap_lock_release();
    return freed;
}

void s5_heap_get_stats(S5HeapStats *out_stats) {
    if (!out_stats) return;
    heap_lock_acquire();
    *out_stats = s_stats;
    heap_lock_release();
}
