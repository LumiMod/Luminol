/* Clean-Slate ARMv7 Thumb-2 Chained Dynamic Hook Engine (Tail-Appended LIST.TXT Order)
 *
 * Site + Doubly-Linked Node model:
 *   Site S (at firmware address T) owns:
 *     - saved original bytes (4 or 6 bytes)
 *     - single trampoline slot (32 B, Low-VA 0x07204000 or High-VA 0x879F7900)
 *     - orig_callable_va (original BL target |1, or trampoline+8 |1 for inline)
 *     - head_node -> ... -> tail_node
 *   Appending Mod B after Mod A on site S:
 *     - Sets *modB.next_slot = S.orig_callable_va
 *     - Atomically updates *modA.next_slot = modB.replacement
 *     - Result: T -> Mod A -> Mod B -> Stock T (exact LIST.TXT startup order!)
 */
#include "s5_hook.h"
#include "s5_memmap.h"
#include "s5_plugin_abi.h"
#include "s5_sdk.h"

#define TRAMP_SLOT_BYTES   32u
#define POOL_MAX_SLOTS     128u

_Static_assert(POOL_MAX_SLOTS * TRAMP_SLOT_BYTES <= S5_LOW_TRAMP_POOL_SIZE,
               "POOL_MAX_SLOTS exceeds S5_LOW_TRAMP_POOL_SIZE");
_Static_assert(POOL_MAX_SLOTS * TRAMP_SLOT_BYTES <= S5_HIGH_TRAMP_POOL_SIZE,
               "POOL_MAX_SLOTS exceeds S5_HIGH_TRAMP_POOL_SIZE");

typedef struct {
    uint8_t  in_use;
    uint8_t  kind;            /* s5_hook_kind_t */
    uint8_t  patch_len;       /* 4 or 6 bytes */
    uint8_t  pool_domain;     /* 0=none, 1=low, 2=high */
    uint32_t  target_addr;     /* even VA */
    uint32_t  tramp_addr;      /* 4B-aligned 32B slot base */
    uintptr_t orig_callable;   /* Thumb pointer (|1) to original callee or prologue trampoline */
    int16_t  tramp_idx;       /* -1 if no trampoline */
    int16_t  head_node;       /* first node in chain (-1 if empty) */
    int16_t  tail_node;       /* last node in chain (-1 if empty) */
    uint8_t  orig_bytes[8];
    uint32_t resident_word;   /* exclusive direct branch; 0 = ordinary chain */
} S5HookSite;

typedef struct {
    uint8_t  in_use;
    int8_t   owner_slot;      /* -1 = core/system, 0..15 = plugin slot */
    int16_t  site_idx;
    int16_t  prev_node;
    int16_t  next_node;
    void    *replacement;     /* Thumb function pointer (|1) */
    void   **next_fn_slot;    /* Caller's persistent `static fn_t s_next;` slot */
} S5HookNode;

static S5HookSite s_sites[S5_HOOK_MAX_SITES];
static S5HookNode s_nodes[S5_HOOK_MAX_NODES];
static uint8_t    s_low_pool_used[POOL_MAX_SLOTS];
static uint8_t    s_high_pool_used[POOL_MAX_SLOTS];
static uint32_t   s_low_pool_cursor  = 0u;
static uint32_t   s_high_pool_cursor = 0u;
_Static_assert(S5_PLUGIN_MAX_COUNT <= 32u, "resident owner mask");
static uint32_t   s_pinned, s_retired;
static uint32_t   s_hook_stopping;
static int32_t    s_hook_loading_owner = -1;
static S5TaskMutex   s_hook_lock      = S5_TASK_MUTEX_INIT;
static S5IrqSpinlock s_patch_irq_lock = S5_IRQ_SPINLOCK_INIT;

#ifdef S5_HOST_TEST
static uint8_t s_host_low_pool[POOL_MAX_SLOTS * TRAMP_SLOT_BYTES] __attribute__((aligned(4)));
static uint8_t s_host_high_pool[POOL_MAX_SLOTS * TRAMP_SLOT_BYTES] __attribute__((aligned(4)));
#endif

static inline void mem_barrier(void) {
#ifndef S5_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
}

static void hook_lock_acquire(void) {
    s5_mutex_lock(&s_hook_lock);
}

static void hook_lock_release(void) {
    s5_mutex_unlock(&s_hook_lock);
}

static void write_next_slot(void **slot, void *val) {
    if (!slot) return;
    __atomic_store_n(slot, val, __ATOMIC_RELEASE);
    mem_barrier();
}

void s5_hook_init(void) {
    s5_mutex_init(&s_hook_lock);
    s5_irq_lock_init(&s_patch_irq_lock);
    s_hook_loading_owner = -1;
    s_pinned = s_retired = s_hook_stopping = 0u;
    s_low_pool_cursor    = 0u;
    s_high_pool_cursor   = 0u;
    for (uint32_t i = 0u; i < S5_HOOK_MAX_SITES; ++i) {
        s_sites[i].in_use = 0u;
        s_sites[i].head_node = -1;
        s_sites[i].tail_node = -1;
    }
    for (uint32_t i = 0u; i < S5_HOOK_MAX_NODES; ++i) {
        s_nodes[i].in_use = 0u;
        s_nodes[i].owner_slot = -1;
    }
    for (uint32_t i = 0u; i < POOL_MAX_SLOTS; ++i) {
        s_low_pool_used[i]  = 0u;
        s_high_pool_used[i] = 0u;
    }
}

static uint32_t owner_bit(int32_t slot) {
    return (uint32_t)slot < S5_PLUGIN_MAX_COUNT ? (1u << (uint32_t)slot) : 0u;
}

void s5_hook_pin_owner(int32_t slot) {
    hook_lock_acquire();
    s_pinned |= owner_bit(slot);
    hook_lock_release();
}

void s5_hook_set_loading_owner(int32_t owner_slot) {
    hook_lock_acquire();
    s_hook_loading_owner = owner_slot;
    hook_lock_release();
}

uint32_t s5_hook_active_count(void) {
    hook_lock_acquire();
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < S5_HOOK_MAX_NODES; ++i)
        if (s_nodes[i].in_use) n++;
    hook_lock_release();
    return n;
}

uint32_t s5_hook_site_count(void) {
    hook_lock_acquire();
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < S5_HOOK_MAX_SITES; ++i)
        if (s_sites[i].in_use) n++;
    hook_lock_release();
    return n;
}

static int find_site_exact(uint32_t target);

int s5_hook_has_site(uint32_t target_addr) {
    hook_lock_acquire();
    int found = (find_site_exact(target_addr) >= 0) ? 1 : 0;
    hook_lock_release();
    return found;
}

/* ============================================================================
 * Thumb-2 Decoding, Encoding & PC-Relative Safety Classifier
 * ============================================================================ */

static int is_thumb32_first_hw(uint16_t hw1) {
    uint16_t top = hw1 & 0xF800u;
    return (top == 0xE800u || top == 0xF000u || top == 0xF800u);
}

static int is_thumb_bl(uint16_t hw1, uint16_t hw2) {
    return ((hw1 & 0xF800u) == 0xF000u) && ((hw2 & 0xD000u) == 0xD000u);
}

static uint32_t decode_thumb_bl(uint32_t pc, uint16_t hw1, uint16_t hw2) {
    uint32_t S     = (hw1 >> 10) & 1u;
    uint32_t imm10 = hw1 & 0x3FFu;
    uint32_t J1    = (hw2 >> 13) & 1u;
    uint32_t J2    = (hw2 >> 11) & 1u;
    uint32_t imm11 = hw2 & 0x7FFu;
    uint32_t I1    = (~(J1 ^ S)) & 1u;
    uint32_t I2    = (~(J2 ^ S)) & 1u;
    int32_t  imm25 = (int32_t)((S << 24) | (I1 << 23) | (I2 << 22) | (imm10 << 12) | (imm11 << 1));
    if (S) imm25 |= (int32_t)0xFE000000u;
    return ((uint32_t)((int32_t)(pc + 4u) + imm25)) | 1u;
}

static int encode_thumb_branch24(uint32_t pc, uint32_t target, uint16_t type_bits,
                                 uint16_t *out_hw1, uint16_t *out_hw2) {
    int32_t diff = (int32_t)((target & ~1u) - (pc + 4u));
    if (diff < -16777216 || diff > 16777214 || (diff & 1))
        return S5_HOOK_ERR_RANGE;
    uint32_t S     = ((uint32_t)diff >> 24) & 1u;
    uint32_t I1    = ((uint32_t)diff >> 23) & 1u;
    uint32_t I2    = ((uint32_t)diff >> 22) & 1u;
    uint32_t imm10 = ((uint32_t)diff >> 12) & 0x3FFu;
    uint32_t imm11 = ((uint32_t)diff >> 1)  & 0x7FFu;
    uint32_t J1    = ((~I1) ^ S) & 1u;
    uint32_t J2    = ((~I2) ^ S) & 1u;
    *out_hw1 = (uint16_t)(0xF000u | (S << 10) | imm10);
    *out_hw2 = (uint16_t)(type_bits | (J1 << 13) | (J2 << 11) | imm11);
    return S5_HOOK_OK;
}

static int thumb16_is_reloc_safe(uint16_t hw) {
    if ((hw & 0xF800u) == 0x4800u) return 0; /* LDR [PC] */
    if ((hw & 0xF800u) == 0xA000u) return 0; /* ADR */
    if ((hw & 0xFC00u) == 0x4400u) {
        if ((hw & 0xFF00u) == 0x4700u) return 0; /* BX/BLX */
        uint32_t rm = (hw >> 3) & 0xFu;
        uint32_t rd = ((hw >> 4) & 0x8u) | (hw & 0x7u);
        if (rm == 15u || rd == 15u) return 0;
    }
    if ((hw & 0xF500u) == 0xB100u) return 0; /* CBZ/CBNZ */
    if ((hw & 0xFF00u) == 0xBD00u) return 0; /* POP {..., PC} */
    if ((hw & 0xFF00u) == 0xBF00u && (hw & 0x000Fu) != 0u) return 0; /* IT block */
    if ((hw & 0xF000u) == 0xD000u) return 0; /* B<cond>/SVC */
    if ((hw & 0xF800u) == 0xE000u) return 0; /* B */
    return 1;
}

static int thumb32_is_reloc_safe(uint16_t hw1, uint16_t hw2) {
    if ((hw1 & 0xF800u) == 0xF000u && (hw2 & 0x8000u) != 0u) return 0; /* B.W/BL/BLX */
    if ((hw1 & 0xFB5Fu) == 0xF20Fu) return 0; /* ADR.W */
    if ((hw1 & 0xFFF0u) == 0xE8D0u) return 0; /* TBB/TBH */
    if ((hw1 & 0xFE1Fu) == 0xF81Fu) return 0; /* LDR/LDRB/LDRH/LDRSB/LDRSH.W [PC] */
    if ((hw1 & 0xFE5Fu) == 0xE85Fu) return 0; /* LDRD [PC] */
    if ((hw1 & 0xFF1Fu) == 0xED1Fu) return 0; /* VLDR [PC] */
    if ((hw1 & 0xFE50u) == 0xE810u && (hw1 & 0x0010u) && (hw2 & 0x8000u)) return 0; /* POP.W PC */
    if ((hw1 & 0xFE10u) == 0xF810u && (hw2 & 0xF000u) == 0xF000u) return 0; /* LDR.W pc, ... */
    /* Reject Thumb-2 data-processing with Rn=PC (15), EXCEPT unary MOV.W/MVN.W
     * (op=0b0010/0b0011, i.e. 0xEA4F / 0xEA5F / 0xEA6F / 0xEA7F) where Rn=15 is architecturally unused. */
    if ((hw1 & 0xFE0Fu) == 0xEA0Fu && (hw1 & 0xFFC0u) != 0xEA40u) return 0;
    return 1;
}

/* ============================================================================
 * Site / Node / Trampoline Pool Management
 * ============================================================================ */

static uint32_t normalize_redline_addr(uint32_t addr) {
    /* High-VA Bank-0 uncached alias (0x80000000..0xBFFFFFFF) maps to same physical DRAM as Low-VA */
    return (addr >= 0x80000000u && addr < 0xC0000000u) ? (addr - 0x80000000u) : addr;
}

/* True if `va` falls inside Luminol's volatile per-boot RAM code/trampoline regions
 * (Core, Plugin Arenas 0/1/2, Low/High Trampoline Pools), strictly EXCLUDING the
 * persistent NAND Stage-1 Loader @ 0x070FA000..0x070FBFFF and Safe-Updater Gate @ 0x070F8000.
 * Used to reject or self-heal stale orphaned BLs left in retained DRAM across hw_reboot. */
int s5_hook_is_volatile_luminol_va(uint32_t va) {
    uint32_t norm = normalize_redline_addr(va) & ~1u;
    if (norm >= S5_MM_PLG_ARENA2_BASE && norm < S5_MM_PLG_ARENA2_BASE + S5_MM_PLG_ARENA2_SIZE)
        return 1;
    if (norm >= S5_MM_CORE_MOD_BASE && norm < S5_MM_CORE_MOD_BASE + S5_MM_CORE_MOD_SIZE)
        return 1;
    if (norm >= S5_MM_PLG_ARENA1_BASE && norm < S5_MM_PLG_ARENA1_BASE + S5_MM_PLG_ARENA1_SIZE)
        return 1;
    if (norm >= S5_MM_LOW_TRAMP_BASE && norm < S5_MM_PROG_CAVE_HI)
        return 1;
    if (norm >= S5_MM_HIGH_TRAMP_LOW_BASE && norm < S5_MM_HIGH_TRAMP_LOW_BASE + S5_MM_HIGH_TRAMP_SIZE)
        return 1;
    return 0;
}

static int find_site_exact(uint32_t target) {
    uint32_t norm = normalize_redline_addr(target);
    for (uint32_t i = 0u; i < S5_HOOK_MAX_SITES; ++i)
        if (s_sites[i].in_use && normalize_redline_addr(s_sites[i].target_addr) == norm) return (int)i;
    return -1;
}

static int has_partial_overlap(uint32_t target, uint32_t len) {
    uint32_t norm = normalize_redline_addr(target);
    if (norm > 0xFFFFFFFFu - len) return 1; /* Fail-closed on u32 wraparound */
    uint32_t end = norm + len;
    for (uint32_t i = 0u; i < S5_HOOK_MAX_SITES; ++i) {
        if (!s_sites[i].in_use) continue;
        uint32_t lo = normalize_redline_addr(s_sites[i].target_addr);
        if (lo == norm) continue;
        uint32_t hi = lo + s_sites[i].patch_len;
        if (norm < hi && end > lo) return 1;
    }
    return 0;
}

static int alloc_site(void) {
    for (uint32_t i = 0u; i < S5_HOOK_MAX_SITES; ++i)
        if (!s_sites[i].in_use) return (int)i;
    return -1;
}

static int alloc_node(void) {
    for (uint32_t i = 0u; i < S5_HOOK_MAX_NODES; ++i)
        if (!s_nodes[i].in_use) return (int)i;
    return -1;
}

static int alloc_tramp_slot(uint32_t near_addr, uint8_t *out_dom, int16_t *out_idx, uint32_t *out_va) {
    uint8_t dom = (near_addr >= 0x80000000u) ? 2u : 1u;
    uint8_t *used = (dom == 2u) ? s_high_pool_used : s_low_pool_used;
    uint32_t *cursor = (dom == 2u) ? &s_high_pool_cursor : &s_low_pool_cursor;
    uint32_t base = (dom == 2u) ? S5_HIGH_TRAMP_POOL_ADDR : S5_LOW_TRAMP_POOL_ADDR;
    /* Round-robin FIFO allocation avoids immediately overwriting recently freed trampoline slots */
    for (uint32_t step = 0u; step < POOL_MAX_SLOTS; ++step) {
        uint32_t i = (*cursor + step) % POOL_MAX_SLOTS;
        if (!used[i]) {
            used[i] = 1u;
            *cursor = (i + 1u) % POOL_MAX_SLOTS;
            *out_dom = dom;
            *out_idx = (int16_t)i;
            *out_va  = base + i * TRAMP_SLOT_BYTES;
            return S5_HOOK_OK;
        }
    }
    return S5_HOOK_ERR_FULL;
}

static void free_tramp_slot(uint8_t dom, int16_t idx) {
    if (idx < 0 || idx >= (int16_t)POOL_MAX_SLOTS) return;
    if (dom == 1u) s_low_pool_used[idx] = 0u;
    else if (dom == 2u) s_high_pool_used[idx] = 0u;
}

static volatile uint16_t *tramp_ptr(uint8_t dom, int16_t idx, uint32_t va) {
#ifdef S5_HOST_TEST
    (void)va;
    uint8_t *base = (dom == 2u) ? s_host_high_pool : s_host_low_pool;
    return (volatile uint16_t *)(void *)(base + (uint32_t)idx * TRAMP_SLOT_BYTES);
#else
    (void)dom; (void)idx;
    return (volatile uint16_t *)(uintptr_t)va;
#endif
}

static int8_t hook_resolve_owner(void *replacement) {
#ifdef S5_HOST_TEST
    (void)replacement;
    return (int8_t)s_hook_loading_owner;
#else
    if (replacement) {
        int32_t by_pc = s5_plugin_find_owner_by_pc((uintptr_t)replacement & ~(uintptr_t)1u);
        if (by_pc >= 0) return (int8_t)by_pc;
        /* Non-plugin (Core) code always owns its own hooks (-1), never hijacked
         * by a concurrent DevLink hot-load on another RTOS task. */
        return (int8_t)-1;
    }
    return (int8_t)s_hook_loading_owner;
#endif
}

static void emit_abs_thumb_jump(volatile uint16_t *dst, uint32_t target_va) {
    uint32_t t = target_va | 1u;
    if (((uintptr_t)dst & 3u) == 0u) {
        volatile uint32_t *w = (volatile uint32_t *)dst;
        /* Single-copy atomic 32-bit stores on Cortex-A7 (zero torn PC on live retarget) */
        w[0] = 0xF000F8DFu; /* ldr.w pc, [pc, #0] */
#ifndef S5_HOST_TEST
        __asm__ volatile("dmb sy" ::: "memory");
#endif
        w[1] = t;
    } else {
        dst[0] = 0xF8DFu; /* ldr.w pc, [pc, #0] */
        dst[1] = 0xF000u;
        dst[2] = (uint16_t)(t & 0xFFFFu);
        dst[3] = (uint16_t)(t >> 16);
    }
}

#ifndef S5_HOST_TEST
static void hook_prepare_write_va(uint32_t va, uint32_t len) {
    /* Before writing through High-VA Bank-0 uncached alias (0x80000000..0xBFFFFFFF),
     * clean+invalidate the cached Low-VA alias FIRST so no dirty Low-VA cache line can
     * later evict over our uncached write and subsequent Low-VA reads fetch fresh DRAM. */
    if (va >= 0x80000000u && va < 0xC0000000u)
        s5_dcache_clean_inv(va - 0x80000000u, len);
}

static void hook_sync_patched_va(uint32_t va, uint32_t len) {
    __asm__ volatile("dsb sy" ::: "memory");
    /* Cleans D-cache at va (no-op for uncached High-VA, cleans Low-VA) + ICIALLUIS/BPIALLIS */
    s5_icache_sync_smp(va, len);
}
#endif

static uint32_t original_word(const S5HookSite *s) {
    uint32_t word;
    __builtin_memcpy(&word, s->orig_bytes, sizeof(word));
    return word;
}

/* Only publish over this exact stock instruction and only restore our own
 * branch. The PB1 loader is external to the hook lock. Never rewrite an
 * unknown instruction, even during rollback or power-off. */
static int resident_exchange(uint32_t target, uint32_t from, uint32_t to) {
#ifndef S5_HOST_TEST
    hook_prepare_write_va(target, 4u);
    if (!__atomic_compare_exchange_n((uint32_t *)(uintptr_t)target, &from, to,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return S5_HOOK_ERR_CONFLICT;
    hook_sync_patched_va(target, 4u);
#else
    (void)target; (void)from; (void)to;
#endif
    return S5_HOOK_OK;
}

static int resident_publish(S5HookSite *s) {
    uint32_t target = s->target_addr, orig = original_word(s), word = s->resident_word;
    if (__atomic_load_n(&s_hook_stopping, __ATOMIC_ACQUIRE)) return S5_HOOK_ERR_CONFLICT;
    int rc = resident_exchange(target, orig, word);
    if (rc == S5_HOOK_OK && __atomic_load_n(&s_hook_stopping, __ATOMIC_ACQUIRE))
        (void)resident_exchange(target, word, orig);
    return rc;
}

/* Redirect site S's entry patch (or far-jump relay) to `head_fn`.
 * Always uses the trampoline's Entry A (slot+0) relay for far targets (> +-16 MiB)
 * or direct 4-byte BL/B.W when within +-16 MiB. */
static int site_retarget_head(S5HookSite *s, void *head_fn) {
    if (s->resident_word) return resident_publish(s);
#ifdef S5_HOST_TEST
    (void)s; (void)head_fn;
    return S5_HOOK_OK;
#else
    uint32_t target_va = s->target_addr;
    uint32_t head_va = (uint32_t)(uintptr_t)head_fn;
    uint16_t type_bits = (s->kind == S5_HOOK_KIND_BL) ? 0xD000u : 0x9000u;
    uint16_t hw1 = 0u, hw2 = 0u;

    if (encode_thumb_branch24(target_va, head_va, type_bits, &hw1, &hw2) != S5_HOOK_OK) {
        /* Far jump via trampoline Entry A (slot + 0) */
        if (s->tramp_addr == 0u) {
            int arc = alloc_tramp_slot(target_va, &s->pool_domain, &s->tramp_idx, &s->tramp_addr);
            if (arc != S5_HOOK_OK) return arc;
        }
        if (encode_thumb_branch24(target_va, s->tramp_addr, type_bits, &hw1, &hw2) != S5_HOOK_OK)
            return S5_HOOK_ERR_RANGE;
        volatile uint16_t *tp = tramp_ptr(s->pool_domain, s->tramp_idx, s->tramp_addr);
        hook_prepare_write_va(s->tramp_addr, 8u);
        emit_abs_thumb_jump(&tp[0], head_va);
        hook_sync_patched_va(s->tramp_addr, 8u);
    }

    hook_prepare_write_va(target_va, s->patch_len);
    if (s->patch_len == 4u && (target_va & 3u) == 0u) {
        /* Single-copy atomic 32-bit aligned Thumb-2 branch write on Cortex-A7 (zero torn halfwords) */
        *(volatile uint32_t *)(uintptr_t)target_va = ((uint32_t)hw2 << 16) | (uint32_t)hw1;
    } else {
        uint32_t irq_flags = s5_irq_lock_acquire(&s_patch_irq_lock);
        volatile uint16_t *dst = (volatile uint16_t *)(uintptr_t)target_va;
        dst[0] = hw1;
        dst[1] = hw2;
        if (s->kind == S5_HOOK_KIND_INLINE && s->patch_len == 6u)
            dst[2] = 0xBF00u;
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        s5_irq_lock_release(&s_patch_irq_lock, irq_flags);
    }
    hook_sync_patched_va(target_va, s->patch_len);
    return S5_HOOK_OK;
#endif
}

/* Append a new node to an existing active site S (TAIL-APPEND -> preserves LIST.TXT order!). */
static int append_node_to_site(int site_idx, void *replacement, S5HookId *out_id, void **next_fn_slot) {
    S5HookSite *s = &s_sites[site_idx];

    if (s->resident_word) return S5_HOOK_ERR_CONFLICT;
    /* Guard against duplicate replacement or shared next_fn_slot on the same site:
     * prevents self-referential next_fn_slot infinite recursion under concurrent callers. */
    uint32_t steps = 0u;
    for (int16_t cur = s->head_node; cur >= 0 && steps < S5_HOOK_MAX_NODES; cur = s_nodes[cur].next_node, ++steps) {
        if (s_nodes[cur].replacement == replacement ||
            s_nodes[cur].next_fn_slot == next_fn_slot) {
            return S5_HOOK_ERR_CONFLICT;
        }
    }

    int nidx = alloc_node();
    if (nidx < 0) return S5_HOOK_ERR_FULL;

    S5HookNode *n = &s_nodes[nidx];
    int16_t old_tail = s->tail_node;

    n->in_use       = 1u;
    n->owner_slot   = hook_resolve_owner(replacement);
    n->site_idx     = (int16_t)site_idx;
    n->prev_node    = old_tail;
    n->next_node    = -1;
    n->replacement  = replacement;
    n->next_fn_slot = next_fn_slot;

    /* 1. New tail always calls the original stock function / trampoline! */
    write_next_slot(next_fn_slot, (void *)(uintptr_t)s->orig_callable);

    /* 2. Atomically link previous tail's next_fn_slot -> this new node's replacement! */
    if (old_tail >= 0) {
        s_nodes[old_tail].next_node = (int16_t)nidx;
        write_next_slot(s_nodes[old_tail].next_fn_slot, replacement);
    } else {
        s->head_node = (int16_t)nidx;
    }
    s->tail_node = (int16_t)nidx;

#ifndef S5_HOST_TEST
    /* Self-heal: if a postboot module reload reverted live RAM bytes back to stock
     * orig_bytes while another plugin stayed attached to this site, re-emit the head jump! */
    if (s->head_node >= 0) {
        s5_dcache_clean_inv(s->target_addr, s->patch_len);
        const volatile uint8_t *live = (const volatile uint8_t *)(uintptr_t)s->target_addr;
        int reverted = 1;
        for (uint32_t i = 0u; i < s->patch_len; ++i) {
            if (live[i] != s->orig_bytes[i]) { reverted = 0; break; }
        }
        if (reverted) (void)site_retarget_head(s, s_nodes[s->head_node].replacement);
    }
#endif

    *out_id = (S5HookId)nidx;
    return S5_HOOK_OK;
}

/* ============================================================================
 * Public API: s5_hook_bl() & s5_hook_inline() (Chained in LIST.TXT order!)
 * ============================================================================ */

static int hook_bl_unlocked(uint32_t callsite_addr, void *replacement, S5HookId *out_id, void **next_fn_slot,
                           uint32_t stock, uint32_t linked) {
    if (!replacement || !out_id || !next_fn_slot || (callsite_addr & 1u))
        return S5_HOOK_ERR_INVAL;
    if (s5_addr_is_protected(callsite_addr, 4u))
        return S5_HOOK_ERR_PROTECTED;
    if (has_partial_overlap(callsite_addr, 4u))
        return S5_HOOK_ERR_CONFLICT;

    /* If site already exists, verify kind matches BL and tail-append to chain! */
    int existing = find_site_exact(callsite_addr);
    if (existing >= 0) {
        if (s_sites[existing].kind != S5_HOOK_KIND_BL)
            return S5_HOOK_ERR_CONFLICT;
        return append_node_to_site(existing, replacement, out_id, next_fn_slot);
    }

    int sidx = alloc_site();
    int nidx = alloc_node();
    if (sidx < 0 || nidx < 0)
        return S5_HOOK_ERR_FULL;

    S5HookSite *s = &s_sites[sidx];
    s->resident_word = linked;
#ifdef S5_HOST_TEST
    __builtin_memcpy(s->orig_bytes, &stock, sizeof(stock));
    uint16_t hw1 = 0u, hw2 = 0u;
    if (encode_thumb_branch24(callsite_addr, 0x07100101u, 0xD000u, &hw1, &hw2) != S5_HOOK_OK)
        return S5_HOOK_ERR_RANGE;
    if (!is_thumb_bl(hw1, hw2) || decode_thumb_bl(callsite_addr, hw1, hw2) != 0x07100101u)
        return S5_HOOK_ERR_INVAL;
    s->kind = S5_HOOK_KIND_BL; s->patch_len = 4u;
    s->pool_domain = 0u; s->tramp_idx = -1; s->tramp_addr = 0u;
    s->target_addr = callsite_addr;
    s->orig_callable = (uintptr_t)(*next_fn_slot); /* Host test can pre-seed mock orig */
    s->head_node = (int16_t)nidx; s->tail_node = (int16_t)nidx;
    mem_barrier();
    s->in_use = 1u;
#else
    volatile uint16_t *p = (volatile uint16_t *)(uintptr_t)callsite_addr;
    uint16_t orig1 = p[0], orig2 = p[1];
    if (linked && ((uint32_t)orig1 | ((uint32_t)orig2 << 16)) != stock)
        return S5_HOOK_ERR_CONFLICT;
    if (!is_thumb_bl(orig1, orig2))
        return S5_HOOK_ERR_NOT_BL;
    uint32_t decoded = decode_thumb_bl(callsite_addr, orig1, orig2);
    /* Refuse to chain onto a stale orphaned Luminol BL left in retained DRAM from a
     * prior boot (e.g. after firmware update / hw_reboot where dram_sleep did not run). */
    if (s5_hook_is_volatile_luminol_va(decoded))
        return S5_HOOK_ERR_CONFLICT;

    s->kind          = S5_HOOK_KIND_BL;
    s->patch_len     = 4u;
    s->pool_domain   = 0u;
    s->tramp_idx     = -1;
    s->tramp_addr    = 0u;
    s->target_addr   = callsite_addr;
    s->orig_callable = decoded;
    s->head_node     = (int16_t)nidx;
    s->tail_node     = (int16_t)nidx;
    s->orig_bytes[0] = (uint8_t)(orig1 & 0xFFu);
    s->orig_bytes[1] = (uint8_t)(orig1 >> 8);
    s->orig_bytes[2] = (uint8_t)(orig2 & 0xFFu);
    s->orig_bytes[3] = (uint8_t)(orig2 >> 8);
    mem_barrier();
    s->in_use        = 1u;
#endif

    S5HookNode *n = &s_nodes[nidx];
    n->in_use       = 1u;
    n->owner_slot   = hook_resolve_owner(replacement);
    n->site_idx     = (int16_t)sidx;
    n->prev_node    = -1;
    n->next_node    = -1;
    n->replacement  = replacement;
    n->next_fn_slot = next_fn_slot;
    write_next_slot(next_fn_slot, (void *)(uintptr_t)s->orig_callable);

    int rc = site_retarget_head(s, replacement);
    if (rc != S5_HOOK_OK) {
        free_tramp_slot(s->pool_domain, s->tramp_idx);
        s->in_use = 0u;
        n->in_use = 0u;
        return rc;
    }

    *out_id = (S5HookId)nidx;
    return S5_HOOK_OK;
}

int s5_hook_bl(uint32_t callsite_addr, void *replacement, S5HookId *out_id, void **next_fn_slot) {
    hook_lock_acquire();
    int rc = (s_pinned & owner_bit(hook_resolve_owner(replacement))) ? S5_HOOK_ERR_CONFLICT :
             hook_bl_unlocked(callsite_addr, replacement, out_id, next_fn_slot, 0u, 0u);
    hook_lock_release();
    return rc;
}

int s5_hook_heal_stale_bl(uint32_t callsite_addr, uint32_t stock_word) {
#ifdef S5_HOST_TEST
    (void)callsite_addr; (void)stock_word;
    return 0;
#else
    uint16_t s1 = (uint16_t)(stock_word & 0xFFFFu);
    uint16_t s2 = (uint16_t)(stock_word >> 16);
    if (callsite_addr == 0u || (callsite_addr & 1u) != 0u ||
        !is_thumb_bl(s1, s2) || s5_addr_is_protected(callsite_addr, 4u))
        return 0;
    hook_lock_acquire();
    int healed = 0;
    if (find_site_exact(callsite_addr) < 0 && !has_partial_overlap(callsite_addr, 4u)) {
        hook_prepare_write_va(callsite_addr, 4u);
        s5_dcache_clean_inv(callsite_addr, 4u);
        volatile uint16_t *p = (volatile uint16_t *)(uintptr_t)callsite_addr;
        uint16_t hw1 = p[0], hw2 = p[1];
        uint32_t cur = (uint32_t)hw1 | ((uint32_t)hw2 << 16);
        if (cur != stock_word && is_thumb_bl(hw1, hw2) &&
            s5_hook_is_volatile_luminol_va(decode_thumb_bl(callsite_addr, hw1, hw2))) {
            hook_prepare_write_va(callsite_addr, 4u);
            if ((callsite_addr & 3u) == 0u) {
                *(volatile uint32_t *)(uintptr_t)callsite_addr = stock_word;
            } else {
                uint32_t irq_flags = s5_irq_lock_acquire(&s_patch_irq_lock);
                p[0] = s1;
                p[1] = s2;
                __asm__ volatile("dsb sy\n\tisb" ::: "memory");
                s5_irq_lock_release(&s_patch_irq_lock, irq_flags);
            }
            hook_sync_patched_va(callsite_addr, 4u);
            healed = 1;
        }
    }
    hook_lock_release();
    return healed;
#endif
}

static int hook_inline_unlocked(uint32_t func_addr, void *replacement, S5HookId *out_id, void **next_fn_slot,
                           uint32_t stock, uint32_t linked) {
    uint32_t target = func_addr & ~1u;
    if (!replacement || !out_id || !next_fn_slot || target == 0u)
        return S5_HOOK_ERR_INVAL;
    if (s5_addr_is_protected(target, 8u))
        return S5_HOOK_ERR_PROTECTED;
    if (has_partial_overlap(target, 6u))
        return S5_HOOK_ERR_CONFLICT;

    /* If site already hooked inline, tail-append directly (ZERO re-patching of target)! */
    int existing = find_site_exact(target);
    if (existing >= 0) {
        if (s_sites[existing].kind != S5_HOOK_KIND_INLINE)
            return S5_HOOK_ERR_CONFLICT;
        return append_node_to_site(existing, replacement, out_id, next_fn_slot);
    }

    int sidx = alloc_site();
    int nidx = alloc_node();
    if (sidx < 0 || nidx < 0)
        return S5_HOOK_ERR_FULL;

    S5HookSite *s = &s_sites[sidx];
    s->resident_word = linked;
#ifdef S5_HOST_TEST
    __builtin_memcpy(s->orig_bytes, &stock, sizeof(stock));
    uint8_t dom = 0u;
    int16_t tidx = -1;
    uint32_t tva = 0u;
    int arc = alloc_tramp_slot(target, &dom, &tidx, &tva);
    if (arc != S5_HOOK_OK) return arc;
    if (!is_thumb32_first_hw(0xE92Du)) return S5_HOOK_ERR_INVAL;
    emit_abs_thumb_jump(tramp_ptr(dom, tidx, tva), target + 4u);
    s->kind = S5_HOOK_KIND_INLINE; s->patch_len = 4u;
    s->pool_domain = dom; s->tramp_idx = tidx; s->tramp_addr = tva;
    s->target_addr = target;
    s->orig_callable = (uintptr_t)(*next_fn_slot); /* Host test can pre-seed real C fn */
    s->head_node = (int16_t)nidx; s->tail_node = (int16_t)nidx;
    mem_barrier();
    s->in_use = 1u;
#else
    volatile uint16_t *src = (volatile uint16_t *)(uintptr_t)target;
    uint16_t copied_hw[4];
    uint32_t hw_count = 0u;
    uint32_t copied_bytes = 0u;

    while (copied_bytes < 4u) {
        uint16_t hw1 = src[hw_count];
        if (is_thumb32_first_hw(hw1)) {
            uint16_t hw2 = src[hw_count + 1u];
            if (!thumb32_is_reloc_safe(hw1, hw2))
                return S5_HOOK_ERR_UNSAFE_PROLOGUE;
            copied_hw[hw_count++] = hw1;
            copied_hw[hw_count++] = hw2;
            copied_bytes += 4u;
        } else {
            if (!thumb16_is_reloc_safe(hw1))
                return S5_HOOK_ERR_UNSAFE_PROLOGUE;
            copied_hw[hw_count++] = hw1;
            copied_bytes += 2u;
        }
    }
    if (linked && (copied_bytes != 4u ||
                   ((uint32_t)copied_hw[0] | ((uint32_t)copied_hw[1] << 16)) != stock))
        return S5_HOOK_ERR_CONFLICT;
    if (copied_bytes > 6u)
        return S5_HOOK_ERR_UNSAFE_PROLOGUE;

    uint8_t dom = 0u;
    int16_t tidx = -1;
    uint32_t tva = 0u;
    int arc = alloc_tramp_slot(target, &dom, &tidx, &tva);
    if (arc != S5_HOOK_OK)
        return arc;

    /* Build callable original-prologue trampoline at Entry B (slot + 8) */
    volatile uint16_t *tp = tramp_ptr(dom, tidx, tva);
    hook_prepare_write_va(tva, TRAMP_SLOT_BYTES);
    tp[0] = 0xBF00u; tp[1] = 0xBF00u; tp[2] = 0xBF00u; tp[3] = 0xBF00u;
    uint32_t out_hw = 4u;
    for (uint32_t i = 0u; i < hw_count; ++i)
        tp[out_hw++] = copied_hw[i];
    if (out_hw & 1u)
        tp[out_hw++] = 0xBF00u;
    emit_abs_thumb_jump(&tp[out_hw], target + copied_bytes);
    hook_sync_patched_va(tva, TRAMP_SLOT_BYTES);

    s->kind          = S5_HOOK_KIND_INLINE;
    s->patch_len     = (uint8_t)copied_bytes;
    s->pool_domain   = dom;
    s->tramp_idx     = tidx;
    s->tramp_addr    = tva;
    s->target_addr   = target;
    s->orig_callable = (tva + 8u) | 1u;
    s->head_node     = (int16_t)nidx;
    s->tail_node     = (int16_t)nidx;
    for (uint32_t i = 0u; i < hw_count; ++i) {
        s->orig_bytes[i * 2u]      = (uint8_t)(copied_hw[i] & 0xFFu);
        s->orig_bytes[i * 2u + 1u] = (uint8_t)(copied_hw[i] >> 8);
    }
    mem_barrier();
    s->in_use        = 1u;
#endif

    S5HookNode *n = &s_nodes[nidx];
    n->in_use       = 1u;
    n->owner_slot   = hook_resolve_owner(replacement);
    n->site_idx     = (int16_t)sidx;
    n->prev_node    = -1;
    n->next_node    = -1;
    n->replacement  = replacement;
    n->next_fn_slot = next_fn_slot;
    write_next_slot(next_fn_slot, (void *)(uintptr_t)s->orig_callable);

    int rc = site_retarget_head(s, replacement);
    if (rc != S5_HOOK_OK) {
        free_tramp_slot(s->pool_domain, s->tramp_idx);
        s->in_use = 0u;
        n->in_use = 0u;
        return rc;
    }

    *out_id = (S5HookId)nidx;
    return S5_HOOK_OK;
}

int s5_hook_inline(uint32_t func_addr, void *replacement, S5HookId *out_id, void **next_fn_slot) {
    hook_lock_acquire();
    int rc = (s_pinned & owner_bit(hook_resolve_owner(replacement))) ? S5_HOOK_ERR_CONFLICT :
             hook_inline_unlocked(func_addr, replacement, out_id, next_fn_slot, 0u, 0u);
    hook_lock_release();
    return rc;
}

static int bind_resident_locked(const S5ResidentHook *b, int32_t owner) {
    if (!(s_pinned & owner_bit(owner)) || (__atomic_load_n(&s_retired, __ATOMIC_ACQUIRE) & owner_bit(owner)) ||
        __atomic_load_n(&s_hook_stopping, __ATOMIC_ACQUIRE))
        return S5_HOOK_ERR_CONFLICT;
    int site = find_site_exact(b->target);
    S5HookId id = *b->id;
    if (id != S5_HOOK_INVALID_ID) {
        if (site < 0 || (uint32_t)id >= S5_HOOK_MAX_NODES) return S5_HOOK_ERR_CONFLICT;
        S5HookSite *s = &s_sites[site];
        S5HookNode *n = &s_nodes[id];
        if (!n->in_use || n->site_idx != site || n->owner_slot != owner ||
            n->replacement != b->replacement || n->next_fn_slot != b->next_slot ||
            s->kind != b->kind || s->head_node != id || s->tail_node != id ||
            !s->resident_word || s->resident_word != *b->word ||
            original_word(s) != b->stock ||
            (uintptr_t)__atomic_load_n(b->next_slot, __ATOMIC_ACQUIRE) != s->orig_callable)
            return S5_HOOK_ERR_CONFLICT;
#ifndef S5_HOST_TEST
        if (__atomic_load_n((uint32_t *)(uintptr_t)b->target, __ATOMIC_ACQUIRE) == s->resident_word)
            return S5_HOOK_OK;
#endif
        return resident_publish(s);
    }
    if (site >= 0 || *b->word) return S5_HOOK_ERR_CONFLICT;
    /* A resident owner may not alias a continuation from another site. */
    for (uint32_t i = 0; i < S5_HOOK_MAX_NODES; ++i)
        if (s_nodes[i].in_use && s_nodes[i].next_fn_slot == b->next_slot)
            return S5_HOOK_ERR_CONFLICT;
#ifdef S5_HOST_TEST
    uint32_t dest = 0x07100101u;
#else
    uint32_t dest = (uint32_t)(uintptr_t)b->replacement;
    if (!(dest & 1u)) return S5_HOOK_ERR_INVAL;
#endif
    uint16_t h1, h2;
    int bl = b->kind == S5_HOOK_KIND_BL;
    int rc = encode_thumb_branch24(b->target, dest, bl ? 0xd000u : 0x9000u, &h1, &h2);
    if (rc != S5_HOOK_OK) return rc;
    uint32_t linked = ((uint32_t)h2 << 16) | h1;
    if (linked == b->stock) return S5_HOOK_ERR_CONFLICT;
    void *prior = __atomic_load_n(b->next_slot, __ATOMIC_ACQUIRE);
    rc = bl ? hook_bl_unlocked(b->target, b->replacement, b->id, b->next_slot, b->stock, linked)
            : hook_inline_unlocked(b->target, b->replacement, b->id, b->next_slot, b->stock, linked);
    if (rc == S5_HOOK_OK) __atomic_store_n(b->word, linked, __ATOMIC_RELEASE);
    else write_next_slot(b->next_slot, prior);
    return rc;
}

#ifndef S5_HOST_TEST
/* Continuations and IDs must survive a return from the registration call.
 * The pinned slot keeps the same base and extent until reset. */
static int resident_output(const S5PluginRecord *r, const void *p) {
    uint32_t addr = (uint32_t)(uintptr_t)p;
    uint32_t bytes = r->payload_size + r->bss_size;
    return !(addr & 3u) && addr >= r->load_base && bytes >= 4u &&
           addr - r->load_base <= bytes - 4u;
}
#endif

int s5_hook_bind_resident(const S5ResidentHook *b) {
    if (!b || !b->target || (b->target & 3u) || !b->stock || !b->replacement ||
        !b->next_slot || !b->id || !b->word ||
        (b->kind != S5_HOOK_KIND_BL && b->kind != S5_HOOK_KIND_INLINE))
        return S5_HOOK_ERR_INVAL;
    if ((void *)b->word == (void *)b->id || (void *)b->next_slot == (void *)b->word ||
        (void *)b->next_slot == (void *)b->id)
        return S5_HOOK_ERR_INVAL;
    int32_t owner = hook_resolve_owner(b->replacement);
    if (!owner_bit(owner)) return S5_HOOK_ERR_CONFLICT;
#ifndef S5_HOST_TEST
    if (owner != s5_plugin_find_owner_by_pc((uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1u))
        return S5_HOOK_ERR_CONFLICT;
    const S5PluginRecord *r = &s5_plugin_get_ledger()->records[owner];
    if (!resident_output(r, b->next_slot) || !resident_output(r, b->id) ||
        !resident_output(r, b->word)) return S5_HOOK_ERR_INVAL;
#endif
    if (!s5_mutex_trylock_bounded(&s_hook_lock, 0u)) return S5_HOOK_ERR_BUSY;
    int rc = bind_resident_locked(b, owner);
    hook_lock_release();
    return rc;
}

static int hook_remove_unlocked(S5HookId id) {
    if (id < 0 || id >= (S5HookId)S5_HOOK_MAX_NODES || !s_nodes[id].in_use)
        return S5_HOOK_ERR_INVAL;

    S5HookNode *n = &s_nodes[id];
    S5HookSite *s = &s_sites[n->site_idx];
    if (s->resident_word) return S5_HOOK_ERR_CONFLICT;
    int16_t prev = n->prev_node;
    int16_t next = n->next_node;
    void *after_target = (next >= 0) ? s_nodes[next].replacement : (void *)(uintptr_t)s->orig_callable;

    /* Unlink from doubly-linked chain */
    if (prev >= 0) {
        s_nodes[prev].next_node = next;
        write_next_slot(s_nodes[prev].next_fn_slot, after_target);
    } else {
        /* Removing HEAD node! Retarget site BEFORE mutating head so a failed
         * trampoline/range update leaves the old head node intact and callable. */
        if (next >= 0) {
            int rrc = site_retarget_head(s, s_nodes[next].replacement);
            if (rrc != S5_HOOK_OK)
                return rrc;
        }
        s->head_node = next;
    }

    if (next >= 0) {
        s_nodes[next].prev_node = prev;
    } else {
        s->tail_node = prev;
    }

    n->in_use = 0u;

    /* If chain is now completely empty, atomically restore original stock bytes & free trampoline! */
    if (s->head_node < 0) {
#ifndef S5_HOST_TEST
        hook_prepare_write_va(s->target_addr, s->patch_len);
        if (s->patch_len == 4u && (s->target_addr & 3u) == 0u) {
            /* Single-copy atomic 32-bit aligned restore on Cortex-A7 (zero torn halfwords) */
            uint32_t orig_w = (uint32_t)s->orig_bytes[0]
                            | ((uint32_t)s->orig_bytes[1] << 8)
                            | ((uint32_t)s->orig_bytes[2] << 16)
                            | ((uint32_t)s->orig_bytes[3] << 24);
            *(volatile uint32_t *)(uintptr_t)s->target_addr = orig_w;
        } else {
            uint32_t irq_flags = s5_irq_lock_acquire(&s_patch_irq_lock);
            volatile uint16_t *dst = (volatile uint16_t *)(uintptr_t)s->target_addr;
            uint32_t hw_n = (uint32_t)s->patch_len / 2u;
            for (uint32_t i = 0u; i < hw_n; ++i)
                dst[i] = (uint16_t)s->orig_bytes[i * 2u] | ((uint16_t)s->orig_bytes[i * 2u + 1u] << 8);
            __asm__ volatile("dsb sy\n\tisb" ::: "memory");
            s5_irq_lock_release(&s_patch_irq_lock, irq_flags);
        }
        hook_sync_patched_va(s->target_addr, s->patch_len);
#endif
        free_tramp_slot(s->pool_domain, s->tramp_idx);
        s->in_use = 0u;
    }
    return S5_HOOK_OK;
}

/* Atomically restore a site's stock bytes, retain resident trampolines and clear
 * all attached nodes without ever calling site_retarget_head() on torn-down handlers. */
static void restore_site_stock_unlocked(S5HookSite *s) {
    if (!s || !s->in_use) return;
    if (s->target_addr == 0u || (s->patch_len != 4u && s->patch_len != 6u)) {
        s->in_use = 0u;
        return;
    }
#ifndef S5_HOST_TEST
    if (s->resident_word) {
        (void)resident_exchange(s->target_addr, s->resident_word, original_word(s));
    } else if (s->patch_len == 4u && (s->target_addr & 3u) == 0u) {
        hook_prepare_write_va(s->target_addr, 4u);
        *(volatile uint32_t *)(uintptr_t)s->target_addr = original_word(s);
        hook_sync_patched_va(s->target_addr, 4u);
    } else {
        hook_prepare_write_va(s->target_addr, s->patch_len);
        uint32_t irq_flags = s5_irq_lock_acquire(&s_patch_irq_lock);
        volatile uint16_t *dst = (volatile uint16_t *)(uintptr_t)s->target_addr;
        uint32_t hw_n = (uint32_t)s->patch_len / 2u;
        for (uint32_t i = 0u; i < hw_n; ++i)
            dst[i] = (uint16_t)s->orig_bytes[i * 2u] | ((uint16_t)s->orig_bytes[i * 2u + 1u] << 8);
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        s5_irq_lock_release(&s_patch_irq_lock, irq_flags);
        hook_sync_patched_va(s->target_addr, s->patch_len);
    }
#endif
    uint32_t steps = 0u;
    for (int16_t cur = s->head_node; cur >= 0 && steps < S5_HOOK_MAX_NODES; ++steps) {
        int16_t nxt = s_nodes[cur].next_node;
        s_nodes[cur].in_use = 0u;
        s_nodes[cur].next_node = -1;
        s_nodes[cur].prev_node = -1;
        cur = nxt;
    }
    /* A CPU may still have a PC or LR in the inline trampoline. */
    if (!s->resident_word) free_tramp_slot(s->pool_domain, s->tramp_idx);
    s->head_node = -1;
    s->tail_node = -1;
    s->in_use    = 0u;
}

static void remove_all_sites_unlocked(void) {
    __atomic_fetch_or(&s_retired, s_pinned, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < S5_HOOK_MAX_SITES; ++i)
        if (s_sites[i].in_use) restore_site_stock_unlocked(&s_sites[i]);
    for (uint32_t i = 0u; i < S5_HOOK_MAX_NODES; ++i)
        s_nodes[i].in_use = 0u;
}

int s5_hook_remove(S5HookId id) {
    hook_lock_acquire();
    int rc = hook_remove_unlocked(id);
    hook_lock_release();
    return rc;
}

void s5_hook_remove_all(void) {
    hook_lock_acquire();
    remove_all_sites_unlocked();
    hook_lock_release();
}

void s5_hook_remove_all_poweroff(void) {
    __atomic_store_n(&s_hook_stopping, 1u, __ATOMIC_RELEASE);
    int got_lock = s5_mutex_trylock_bounded(&s_hook_lock, 1024u);
    /* Direct site-level stock restore: never calls site_retarget_head() on already-deinited
     * plugin handlers and guarantees 0x0644F9BE (dram_sleep) is restored even if pools are full. */
    remove_all_sites_unlocked();
    if (got_lock)
        hook_lock_release();
}

uint32_t s5_hook_remove_owner(int32_t owner_slot) {
    if (owner_slot < 0) return 0u;
    hook_lock_acquire();
    uint32_t removed = 0u;
    __atomic_fetch_or(&s_retired, s_pinned & owner_bit(owner_slot), __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < S5_HOOK_MAX_NODES; ++i) {
        if (s_nodes[i].in_use && s_nodes[i].owner_slot == (int8_t)owner_slot) {
            S5HookSite *s = &s_sites[s_nodes[i].site_idx];
            if (s->resident_word) {
                restore_site_stock_unlocked(s);
                ++removed;
            } else if (hook_remove_unlocked((S5HookId)i) == S5_HOOK_OK)
                removed++;
        }
    }
    hook_lock_release();
    return removed;
}

#ifdef S5_HOST_TEST
int s5_hook_test_thumb16_safe(uint16_t hw) { return thumb16_is_reloc_safe(hw); }
int s5_hook_test_thumb32_safe(uint16_t hw1, uint16_t hw2) { return thumb32_is_reloc_safe(hw1, hw2); }
#endif
