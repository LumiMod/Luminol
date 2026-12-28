/* Explicit LIST.TXT Multi-Plugin Relocatable Loader ("S5P3") & Runtime Catalog
 *
 * Rules enforced:
 *   1. Boot reads ONLY A:\MODS\LIST.TXT (fallback B:\MODS\LIST.TXT) — ZERO boot directory scan!
 *   2. Unlisted or `#`-commented .s5p files are NEVER loaded automatically at boot.
 *   3. Loads, relocates (R_ARM_ABS32), CRC32-verifies, I-Cache-syncs, and calls
 *      s5_plugin_entry() -> on_register(ctx) in the EXACT line order of LIST.TXT.
 *   4. Disabled plugin KV namespaces are preserved persistently across reboots.
 *   5. In-camera Plugin Manager lazily scans A:\MODS\*.s5p, edits canonical LIST.TXT
 *      (enabled plugins first in load order, disabled tail sorted A -> Z), and applies
 *      changes cleanly on reboot.
 *   6. 3-Segment Best-Fit Coalescing Free-Span Allocator (zero-malloc, zero middle-hole leaks).
 */
#include "s5_plugin_abi.h"
#include "s5_sched_abi.h"
#include "s5_ui_abi.h"
#include "s5_sdk.h"
#include "common/s5_bits.h"

#define S5_LEDGER_MAGIC     0x474C5053u /* "SPLG" */
#define S5_ARENA_MAX_SPANS  48u         /* >= S5_PLUGIN_MAX_COUNT + S5_PLUGIN_ARENA_SEG_COUNT */

S5PluginLedger g_plugin_ledger;

typedef struct {
    uint32_t base;
    uint32_t size;
    uint8_t  seg_idx;
    uint8_t  used;
    uint8_t  pad[2];
} S5FreeSpan;

typedef struct {
    uint32_t            load_base;
    uint32_t            alloc_size; /* 128B-aligned reserved capacity for zero-leak hot-reload reuse */
    uint8_t             seg_idx;
    uint8_t             active;
    uint8_t             reboot_only; /* latched at registration under s_plg_lock */
    uint8_t             pad;
    const S5PluginDesc *desc;
    S5PluginCtx         ctx;
} S5PluginSlotMeta;

static S5FreeSpan           s_free_spans[S5_ARENA_MAX_SPANS];
static S5PluginSlotMeta     s_slot_meta[S5_PLUGIN_MAX_COUNT];
static S5PluginCatalogEntry s_catalog[S5_PLUGIN_CATALOG_MAX];
static volatile uint32_t    s_catalog_count    = 0u;
static volatile uint32_t    s_cat_seq          = 0u; /* Seqlock for lock-free UI/EGL catalog reads */
static volatile uint8_t     s_cat_needs_reboot = 0u;
static S5TaskMutex          s_plg_lock         = S5_TASK_MUTEX_INIT;
static S5TaskMutex          s_list_io_lock     = S5_TASK_MUTEX_INIT;
static char                 s_list_io_buf[1536];
static int32_t              s_loading_slot     = -1;
#define S5_OWNER_HOTRUN     ((int32_t)S5_PLUGIN_MAX_COUNT)
static volatile uint32_t    s_hotrun_busy      = 0u;
static volatile uint8_t     s_plg_shutting_down = 0u;
static volatile uint32_t    s_hotrun_lo        = 0u;
static volatile uint32_t    s_hotrun_hi        = 0u;

static inline void plg_cat_write_begin(void) {
    s_cat_seq++;
    s5_dmb_sy();
}

static inline void plg_cat_write_end(void) {
    s5_dmb_sy();
    s_cat_seq++;
}

#ifdef S5_HOST_TEST
#define S5_HOST_ARENA_BYTES 65536u
static uint8_t s_host_arena_buf[S5_HOST_ARENA_BYTES] __attribute__((aligned(128)));
static s5_host_plugin_resolver_fn s_host_resolver = 0;
static s5_host_hotrun_resolver_fn s_host_hotrun_resolver = 0;

void s5_plugin_host_set_resolver(s5_host_plugin_resolver_fn fn) {
    s_host_resolver = fn;
}

void s5_plugin_host_set_hotrun_resolver(s5_host_hotrun_resolver_fn fn) {
    s_host_hotrun_resolver = fn;
}

static uint8_t *plg_mem_ptr(uint32_t load_base) {
    if (load_base < S5_PLUGIN_ARENA_ADDR ||
        load_base >= S5_PLUGIN_ARENA_ADDR + S5_HOST_ARENA_BYTES)
        return 0;
    return &s_host_arena_buf[load_base - S5_PLUGIN_ARENA_ADDR];
}
#else
static inline uint8_t *plg_mem_ptr(uint32_t load_base) {
    return (uint8_t *)(uintptr_t)load_base;
}
#endif

/* ============================================================================
 * 3-Segment Best-Fit Coalescing RWX Arena Allocator (1,012 KiB Total)
 *   - Arena 0: 0x07205000..0x07266FFF (392 KiB)
 *   - Arena 1: 0x07140000..0x071BFFFF (512 KiB; 0x071C0000..0x071FFFFF reserved for DevLink RX)
 *   - Arena 2: 0x070DD000..0x070F7FFF (108 KiB)
 * ============================================================================ */

static void plg_reset_arenas(void) {
    s_plg_shutting_down = 0u;
    s_hotrun_busy       = 0u;
    s_hotrun_lo         = 0u;
    s_hotrun_hi         = 0u;
    for (uint32_t i = 0u; i < S5_ARENA_MAX_SPANS; ++i) {
        s_free_spans[i].base    = 0u;
        s_free_spans[i].size    = 0u;
        s_free_spans[i].seg_idx = 0u;
        s_free_spans[i].used    = 0u;
    }

#ifdef S5_HOST_TEST
    s_free_spans[0].base    = S5_PLUGIN_ARENA_ADDR;
    s_free_spans[0].size    = S5_HOST_ARENA_BYTES;
    s_free_spans[0].seg_idx = 0u;
    s_free_spans[0].used    = 1u;
#else
    s_free_spans[0].base    = S5_PLUGIN_ARENA_ADDR;
    s_free_spans[0].size    = S5_PLUGIN_ARENA_SIZE;
    s_free_spans[0].seg_idx = 0u;
    s_free_spans[0].used    = 1u;

    s_free_spans[1].base    = S5_PLUGIN_ARENA1_ADDR;
    s_free_spans[1].size    = S5_PLUGIN_ARENA1_SIZE;
    s_free_spans[1].seg_idx = 1u;
    s_free_spans[1].used    = 1u;

    s_free_spans[2].base    = S5_PLUGIN_ARENA2_ADDR;
    s_free_spans[2].size    = S5_PLUGIN_ARENA2_SIZE;
    s_free_spans[2].seg_idx = 2u;
    s_free_spans[2].used    = 1u;
#endif
}

static int plg_arena_alloc(uint32_t req_bytes, uint32_t *out_base,
                           uint8_t *out_seg, uint32_t *out_alloc_sz) {
    uint32_t need = (req_bytes + 127u) & ~127u;
    if (need == 0u) need = 128u;

    int best_idx = -1;
    uint32_t best_size = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < S5_ARENA_MAX_SPANS; ++i) {
        if (!s_free_spans[i].used || s_free_spans[i].size < need)
            continue;
        if (s_free_spans[i].size < best_size) {
            best_size = s_free_spans[i].size;
            best_idx  = (int)i;
        }
    }
    if (best_idx < 0)
        return -1;

    S5FreeSpan *sp = &s_free_spans[best_idx];
    uint32_t base  = sp->base;
    uint8_t  seg   = sp->seg_idx;
    sp->base += need;
    sp->size -= need;
    if (sp->size == 0u)
        sp->used = 0u;

    if (out_base)     *out_base     = base;
    if (out_seg)      *out_seg      = seg;
    if (out_alloc_sz) *out_alloc_sz = need;
    return (int)seg;
}

static void plg_arena_free(uint32_t base, uint32_t size, uint8_t seg_idx) {
    if (base == 0u || size == 0u || seg_idx >= S5_PLUGIN_ARENA_SEG_COUNT)
        return;

    uint32_t end = base + size;
    int left_idx  = -1;
    int right_idx = -1;

    for (uint32_t i = 0u; i < S5_ARENA_MAX_SPANS; ++i) {
        if (!s_free_spans[i].used || s_free_spans[i].seg_idx != seg_idx)
            continue;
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

    for (uint32_t i = 0u; i < S5_ARENA_MAX_SPANS; ++i) {
        if (!s_free_spans[i].used) {
            s_free_spans[i].base    = base;
            s_free_spans[i].size    = size;
            s_free_spans[i].seg_idx = seg_idx;
            s_free_spans[i].used    = 1u;
            return;
        }
    }
}

static uint32_t plg_arena_free_bytes_locked(void) {
    uint32_t free_b = 0u;
    for (uint32_t i = 0u; i < S5_ARENA_MAX_SPANS; ++i) {
        if (s_free_spans[i].used)
            free_b += s_free_spans[i].size;
    }
    return free_b;
}

uint32_t s5_plugin_arena_free_bytes(void) {
    s5_mutex_lock(&s_plg_lock);
    uint32_t free_b = plg_arena_free_bytes_locked();
    s5_mutex_unlock(&s_plg_lock);
    return free_b;
}

static void plg_recalc_ledger_counts(void) {
    uint8_t loaded = 0u;
    uint8_t failed = 0u;
    for (uint32_t i = 0u; i < g_plugin_ledger.listed_count; ++i) {
        uint8_t st = g_plugin_ledger.records[i].status;
        if (st == S5_PLG_OK) loaded++;
        else if (st != S5_PLG_UNLOADED) failed++;
    }
    g_plugin_ledger.loaded_count = loaded;
    g_plugin_ledger.failed_count = failed;

    uint32_t free_b = plg_arena_free_bytes_locked();
    g_plugin_ledger.arena_used_bytes = (free_b <= S5_PLUGIN_ARENA_TOTAL_SIZE)
        ? (S5_PLUGIN_ARENA_TOTAL_SIZE - free_b) : 0u;
}

static void plg_set_all_owners(int32_t slot, const char *kv_name) {
    s_loading_slot = slot;
    s5_hook_set_loading_owner(slot);
    s5_ui_set_loading_owner(slot);
    s5_kv_set_loading_owner(kv_name);
    s5_heap_set_loading_owner(slot);
    s5_photo_set_loading_owner(slot);
    s5_key_set_loading_owner(slot);
    s5_sched_set_loading_owner(slot);
    s5_service_set_loading_owner(slot);
}

static void plg_init_ctx(S5PluginCtx *ctx, int32_t slot, const char *name) {
    ctx->abi_major          = S5_PLUGIN_ABI_MAJOR;
    ctx->abi_minor          = S5_PLUGIN_ABI_MINOR;
    ctx->plugin_slot        = slot;
    ctx->plugin_name        = name;
    ctx->query_service      = s5_service_query;
    ctx->register_service   = s5_service_register;
    ctx->unregister_service = s5_service_unregister;
}

static void plg_release_all_owners(int32_t slot, uint32_t *out_removed_hooks) {
    (void)s5_service_release_owner(slot);
    s5_service_release_consumer(slot);
    (void)s5_sched_release_owner(slot);
    s5_net_release_owner(slot);
    s5_key_release_owner(slot);
    s5_photo_release_owner(slot);
    s5_ui_rollback_owner(slot);
    uint32_t removed_hooks = s5_hook_remove_owner(slot);
    if (out_removed_hooks)
        *out_removed_hooks = removed_hooks;
}

/* The manager must pin the code BEFORE the first handler becomes visible.
 * Never infer quiescence from a counter inside dynamically loaded code. */
static void plg_latch_lifetime(uint32_t slot, const S5PluginDesc *desc) {
    if (desc->flags & S5_PLG_FLAG_REBOOT_ONLY) {
        s_slot_meta[slot].reboot_only = 1u;
        s5_hook_pin_owner((int32_t)slot);
        s5_dmb_sy();
    }
}

/* Stop publishing pointers, including partial hook registration, but retain
 * the failed slot, code, data and any published trampolines until boot.
 * Neither hot replacement nor an explicit unload may recycle this name. */
static int plg_quarantine_failed(uint32_t slot, S5PluginRecord *rec) {
    S5PluginSlotMeta *m = &s_slot_meta[slot];
    if (!m->reboot_only) return 0;
    m->desc = 0;
    s5_dmb_sy();
    plg_release_all_owners((int32_t)slot, 0);
    rec->status = S5_PLG_ERR_INIT;
    return 1;
}

static int plg_validate_desc(const S5PluginDesc *desc, uint32_t load_base, uint32_t payload_size) {
    if (!desc) return 0;
#ifdef S5_HOST_TEST
    (void)load_base;
    (void)payload_size;
    if (desc->magic != S5_PLUGIN_DESC_MAGIC || desc->abi_major != S5_PLUGIN_ABI_MAJOR || !desc->on_register)
        return 0;
    return 1;
#else
    uintptr_t base = (uintptr_t)load_base;
    uintptr_t end  = (uintptr_t)(load_base + payload_size);
    uintptr_t p    = (uintptr_t)desc;
    if (p < base || p + sizeof(S5PluginDesc) > end)
        return 0;
    if (desc->magic != S5_PLUGIN_DESC_MAGIC || desc->abi_major != S5_PLUGIN_ABI_MAJOR || !desc->on_register)
        return 0;
    if (desc->name) {
        uintptr_t np = (uintptr_t)desc->name;
        if (np < base || np >= end)
            return 0;
        uint32_t max_scan = S5_PLUGIN_NAME_MAX;
        if ((uintptr_t)(end - np) < (uintptr_t)max_scan)
            max_scan = (uint32_t)(end - np);
        int found_nul = 0;
        for (uint32_t i = 0u; i < max_scan; ++i) {
            if (desc->name[i] == '\0') {
                found_nul = 1;
                break;
            }
        }
        if (!found_nul)
            return 0;
    }
    return 1;
#endif
}

static uint32_t plg_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    return s5_crc32_update(crc, buf, len);
}

static uint32_t plg_strlen(const char *s) {
    uint32_t n = 0u;
    while (s[n]) n++;
    return n;
}

static int plg_strcmp_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        a++; b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int plg_streq_ci(const char *a, const char *b) {
    return plg_strcmp_ci(a, b) == 0;
}

static void plg_strcpy_lim(char *dst, const char *src, uint32_t max_len) {
    uint32_t i = 0u;
    while (i + 1u < max_len && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int plg_is_valid_s5p_83(const char *name) {
    if (!name || !name[0]) return 0;
    uint32_t stem = 0u;
    uint32_t i = 0u;
    while (name[i] && name[i] != '.') {
        char c = name[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return 0;
        stem++;
        if (stem > 8u) return 0;
        i++;
    }
    if (stem == 0u || name[i] != '.') return 0;
    i++;
    char e0 = name[i];
    char e1 = (e0 != '\0') ? name[i + 1u] : '\0';
    char e2 = (e1 != '\0') ? name[i + 2u] : '\0';
    char e3 = (e2 != '\0') ? name[i + 3u] : '\0';
    if (!((e0 == 's' || e0 == 'S') && e1 == '5' && (e2 == 'p' || e2 == 'P') && e3 == '\0'))
        return 0;
    return 1;
}

static void plg_build_mod_path(uint8_t drive_idx, const char *name, char *out, uint32_t cap) {
    if (!out || cap < 10u) return;
    out[0] = (drive_idx == 1u) ? 'B' : 'A';
    out[1] = ':'; out[2] = '\\';
    out[3] = 'M'; out[4] = 'O'; out[5] = 'D'; out[6] = 'S'; out[7] = '\\';
    plg_strcpy_lim(out + 8u, name ? name : "", cap - 8u);
}

static int plg_catalog_find_locked(const char *name) {
    if (!name || !name[0]) return -1;
    for (uint32_t i = 0u; i < s_catalog_count; ++i) {
        if (plg_streq_ci(s_catalog[i].name, name))
            return (int)i;
    }
    return -1;
}

/* Enforce canonical catalog order inside an active seqlock write transaction:
 *   1. Enabled plugins first, strictly preserving their current load/relative order.
 *   2. Disabled plugins after enabled plugins, sorted alphabetically (A -> Z, case-insensitive).
 * Caller MUST hold s_plg_lock AND have called plg_cat_write_begin(). */
static void plg_catalog_normalize_in_seq_locked(void) {
    uint32_t cnt = s_catalog_count;
    if (cnt <= 1u) return;

    /* Stable partition: pack all enabled entries to [0..en_cnt-1] preserving load order */
    uint32_t en_cnt = 0u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (s_catalog[i].enabled) {
            if (i != en_cnt) {
                S5PluginCatalogEntry tmp = s_catalog[i];
                for (uint32_t j = i; j > en_cnt; --j)
                    s_catalog[j] = s_catalog[j - 1u];
                s_catalog[en_cnt] = tmp;
            }
            en_cnt++;
        }
    }
    /* Alphabetical insertion sort on disabled tail [en_cnt..cnt-1] */
    for (uint32_t i = en_cnt + 1u; i < cnt; ++i) {
        S5PluginCatalogEntry key = s_catalog[i];
        uint32_t j = i;
        while (j > en_cnt && plg_strcmp_ci(s_catalog[j - 1u].name, key.name) > 0) {
            s_catalog[j] = s_catalog[j - 1u];
            j--;
        }
        s_catalog[j] = key;
    }
}

static void plg_catalog_normalize_locked(void) {
    if (s_catalog_count <= 1u) return;
    plg_cat_write_begin();
    plg_catalog_normalize_in_seq_locked();
    plg_cat_write_end();
}

static int plg_catalog_upsert_ex_locked(const char *name, int enabled, int in_list_txt,
                                        int32_t ledger_slot, int normalize) {
    if (!name || !name[0]) return -1;
    int idx = plg_catalog_find_locked(name);
    if (idx >= 0) {
        plg_cat_write_begin();
        int was_en = s_catalog[idx].enabled ? 1 : 0;
        if (enabled >= 0) s_catalog[idx].enabled = enabled ? 1u : 0u;
        if (in_list_txt > 0) s_catalog[idx].in_list_txt = 1u;
        if (ledger_slot >= 0) s_catalog[idx].ledger_slot = (int8_t)ledger_slot;
        else if (ledger_slot == -2) s_catalog[idx].ledger_slot = -1;
        /* If promoted from disabled -> enabled, append to end so load order is preserved */
        if (!was_en && enabled > 0 && (uint32_t)idx + 1u < s_catalog_count) {
            S5PluginCatalogEntry moved = s_catalog[idx];
            for (uint32_t j = (uint32_t)idx; j + 1u < s_catalog_count; ++j)
                s_catalog[j] = s_catalog[j + 1u];
            idx = (int)(s_catalog_count - 1u);
            s_catalog[idx] = moved;
        }
        if (normalize) {
            plg_catalog_normalize_in_seq_locked();
            idx = plg_catalog_find_locked(name);
        }
        plg_cat_write_end();
        return idx;
    }
    if (s_catalog_count >= S5_PLUGIN_CATALOG_MAX) {
        /* Active/enabled plugins (max 24 <= 32) MUST NEVER be dropped by disabled entries!
         * Evict a disabled slot (prefer SD-scan-only, then tail disabled entry) to make room. */
        if (enabled <= 0)
            return -1;
        int victim = -1;
        for (int pass = 0; pass < 3 && victim < 0; ++pass) {
            for (int32_t j = (int32_t)s_catalog_count - 1; j >= 0; --j) {
                if (s_catalog[j].enabled != 0u) continue;
                if (pass == 0 && (s_catalog[j].in_list_txt != 0u || s_catalog[j].ledger_slot >= 0)) continue;
                if (pass == 1 && s_catalog[j].ledger_slot >= 0) continue;
                victim = (int)j;
                break;
            }
        }
        if (victim < 0)
            return -1;
        plg_cat_write_begin();
        for (uint32_t j = (uint32_t)victim; j + 1u < s_catalog_count; ++j)
            s_catalog[j] = s_catalog[j + 1u];
        uint32_t ni = s_catalog_count - 1u;
        plg_strcpy_lim(s_catalog[ni].name, name, S5_PLUGIN_NAME_MAX);
        s_catalog[ni].enabled     = 1u;
        s_catalog[ni].in_list_txt = (in_list_txt > 0) ? 1u : 0u;
        s_catalog[ni].ledger_slot = (ledger_slot >= 0) ? (int8_t)ledger_slot : (int8_t)-1;
        s_catalog[ni].reserved    = 0u;
        int ret_idx = (int)ni;
        if (normalize) {
            plg_catalog_normalize_in_seq_locked();
            ret_idx = plg_catalog_find_locked(name);
        }
        plg_cat_write_end();
        return ret_idx;
    }
    plg_cat_write_begin();
    uint32_t ni = s_catalog_count;
    plg_strcpy_lim(s_catalog[ni].name, name, S5_PLUGIN_NAME_MAX);
    s_catalog[ni].enabled     = (enabled > 0) ? 1u : 0u;
    s_catalog[ni].in_list_txt = (in_list_txt > 0) ? 1u : 0u;
    s_catalog[ni].ledger_slot = (ledger_slot >= 0) ? (int8_t)ledger_slot : (int8_t)-1;
    s_catalog[ni].reserved    = 0u;
    s_catalog_count = ni + 1u;
    int ret_idx = (int)ni;
    if (normalize) {
        plg_catalog_normalize_in_seq_locked();
        ret_idx = plg_catalog_find_locked(name);
    }
    plg_cat_write_end();
    return ret_idx;
}

static int plg_catalog_upsert_locked(const char *name, int enabled, int in_list_txt,
                                     int32_t ledger_slot) {
    return plg_catalog_upsert_ex_locked(name, enabled, in_list_txt, ledger_slot, 0);
}

static void plg_catalog_detach_slot_locked(int32_t slot) {
    if (slot < 0) return;
    plg_cat_write_begin();
    for (uint32_t i = 0u; i < s_catalog_count; ++i) {
        if ((int32_t)s_catalog[i].ledger_slot == slot)
            s_catalog[i].ledger_slot = -1;
    }
    plg_cat_write_end();
}

void s5_plugin_trace_clear(void) {
    g_plugin_ledger.trace_len = 0u;
    for (uint32_t i = 0u; i < S5_PLUGIN_TRACE_MAX; ++i)
        g_plugin_ledger.trace_buf[i] = '\0';
}

void s5_plugin_trace_push(char tag) {
    if (g_plugin_ledger.trace_len + 1u < S5_PLUGIN_TRACE_MAX) {
        g_plugin_ledger.trace_buf[g_plugin_ledger.trace_len++] = tag;
        g_plugin_ledger.trace_buf[g_plugin_ledger.trace_len] = '\0';
    }
}

void s5_plugin_mgr_init(void) {
    s5_mutex_init(&s_plg_lock);
    s5_mutex_init(&s_list_io_lock);
    s_loading_slot     = -1;
    s_catalog_count    = 0u;
    s_cat_seq          = 0u;
    s_cat_needs_reboot = 0u;
    uint8_t *p = (uint8_t *)&g_plugin_ledger;
    for (uint32_t i = 0u; i < sizeof(g_plugin_ledger); ++i) p[i] = 0u;
    uint8_t *m = (uint8_t *)s_slot_meta;
    for (uint32_t i = 0u; i < sizeof(s_slot_meta); ++i) m[i] = 0u;
    uint8_t *c = (uint8_t *)s_catalog;
    for (uint32_t i = 0u; i < sizeof(s_catalog); ++i) c[i] = 0u;
    plg_reset_arenas();
    g_plugin_ledger.magic = S5_LEDGER_MAGIC;
}

static uint32_t plg_fs_read_exact(uint32_t fd, uint8_t *dst, uint32_t len) {
    return s5_file_stream_read(fd, dst, len);
}

static const S5PluginDesc *plg_invoke_entry(const char *name, uint32_t load_base, uint32_t entry_off) {
#ifdef S5_HOST_TEST
    (void)entry_off;
    return s_host_resolver ? s_host_resolver(name, load_base) : 0;
#else
    (void)name;
    s5_plugin_entry_fn entry_fn = (s5_plugin_entry_fn)(uintptr_t)(load_base + entry_off);
    return entry_fn();
#endif
}

static int plg_load_one(uint8_t drive_idx, uint8_t slot_idx, const char *name,
                        S5PluginRecord *rec) {
    uint32_t t0 = s5_sys_tick_ms();
    plg_strcpy_lim(rec->name, name, S5_PLUGIN_NAME_MAX);
    rec->status = S5_PLG_ERR_OPEN;

    /* Build path "A:\MODS\<name>" or "B:\MODS\<name>" */
    char path[64];
    plg_build_mod_path(drive_idx, name, path, (uint32_t)sizeof(path));

    uint32_t fd = 0u;
    if (s5_file_open(path, S5_FOPEN_READ, &fd) != S5_OK) {
        return -1;
    }

    S5PluginHeader hdr;
    if (plg_fs_read_exact(fd, (uint8_t *)&hdr, (uint32_t)sizeof(hdr)) != sizeof(hdr)) {
        s5_file_stream_close(fd);
        rec->status = S5_PLG_ERR_HDR;
        return -1;
    }

    if (hdr.magic != S5_PLUGIN_HDR_MAGIC ||
        hdr.abi_major != S5_PLUGIN_ABI_MAJOR ||
        (hdr.flags & S5_PLG_HDR_FLAG_HOTRUN) != 0u ||
        hdr.payload_size == 0u ||
        (hdr.payload_size & 3u) != 0u ||
        hdr.entry_off >= hdr.payload_size ||
        !(hdr.entry_off & 1u) ||
        hdr.reloc_count > 4096u) {
        s5_file_stream_close(fd);
        rec->status = S5_PLG_ERR_HDR;
        return -1;
    }

    if (hdr.payload_size > S5_PLUGIN_ARENA_TOTAL_SIZE ||
        hdr.bss_size > S5_PLUGIN_ARENA_TOTAL_SIZE - hdr.payload_size) {
        s5_file_stream_close(fd);
        rec->status = S5_PLG_ERR_OOM;
        return -1;
    }

    uint32_t reloc_bytes = hdr.reloc_count * 4u;
    uint32_t image_bytes = hdr.payload_size + hdr.bss_size;
    /* Need space for max(image_bytes, payload_size + reloc_bytes) inside chosen arena segment */
    uint32_t peak_bytes = (hdr.payload_size + reloc_bytes > image_bytes)
                            ? (hdr.payload_size + reloc_bytes) : image_bytes;
    uint32_t load_base  = 0u;
    uint32_t alloc_size = 0u;
    uint8_t  seg_idx    = 0u;
    if (plg_arena_alloc(peak_bytes, &load_base, &seg_idx, &alloc_size) < 0) {
        s5_file_stream_close(fd);
        rec->status = S5_PLG_ERR_OOM;
        return -1;
    }

    uint8_t *dst = plg_mem_ptr(load_base);
    if (!dst) {
        s5_file_stream_close(fd);
        plg_arena_free(load_base, alloc_size, seg_idx);
        rec->status = S5_PLG_ERR_OOM;
        return -1;
    }
    /* Coalesce [payload || relocs] into a single sequential direct-DMA read into 128B-aligned arena */
    uint32_t body_bytes = hdr.payload_size + reloc_bytes;
    if (plg_fs_read_exact(fd, dst, body_bytes) != body_bytes) {
        s5_file_stream_close(fd);
        plg_arena_free(load_base, alloc_size, seg_idx);
        rec->status = S5_PLG_ERR_HDR;
        return -1;
    }
    s5_file_stream_close(fd);

    /* Verify IEEE CRC32 over [payload || relocs] BEFORE mutating words! */
    uint32_t crc = ~plg_crc32_update(0xFFFFFFFFu, dst, body_bytes);
    if (crc != hdr.crc32) {
        plg_arena_free(load_base, alloc_size, seg_idx);
        rec->status = S5_PLG_ERR_CRC;
        return -1;
    }

    /* Validate & apply R_ARM_ABS32 relocations (all offsets must be 4B-aligned within payload) */
    for (uint32_t i = 0u; i < hdr.reloc_count; ++i) {
        uint32_t r_off = 0u;
        __builtin_memcpy(&r_off, dst + hdr.payload_size + i * 4u, 4u);
        if ((r_off & 3u) != 0u || r_off > hdr.payload_size - 4u) {
            plg_arena_free(load_base, alloc_size, seg_idx);
            rec->status = S5_PLG_ERR_RELOC;
            return -1;
        }
        uint32_t w = 0u;
        __builtin_memcpy(&w, dst + r_off, 4u);
        w += load_base;
        __builtin_memcpy(dst + r_off, &w, 4u);
    }

    /* Zero .bss (also wipes the temporary reloc table!) */
    uint32_t clear_tail = (hdr.bss_size > reloc_bytes) ? hdr.bss_size : reloc_bytes;
    if (clear_tail > 0u)
        __builtin_memset(dst + hdr.payload_size, 0, clear_tail);

    s5_icache_sync_smp(load_base, image_bytes);
    uint32_t ms_io = s5_sys_tick_ms() - t0;

    rec->load_base    = load_base;
    rec->payload_size = hdr.payload_size;
    rec->bss_size     = hdr.bss_size;
    rec->crc32        = crc;

    s_slot_meta[slot_idx].load_base  = load_base;
    s_slot_meta[slot_idx].alloc_size = alloc_size;
    s_slot_meta[slot_idx].seg_idx    = seg_idx;
    s_slot_meta[slot_idx].desc       = 0;
    s_slot_meta[slot_idx].reboot_only = 0u;
    s5_dmb_sy();
    s_slot_meta[slot_idx].active     = 1u;
    s5_dmb_sy();
    plg_init_ctx(&s_slot_meta[slot_idx].ctx, (int32_t)slot_idx, rec->name);

    const S5PluginDesc *desc = plg_invoke_entry(rec->name, load_base, hdr.entry_off);
    int rc = -1;
    uint32_t ms_init = 0u;
    if (plg_validate_desc(desc, load_base, hdr.payload_size)) {
        plg_latch_lifetime(slot_idx, desc);
        s_slot_meta[slot_idx].desc = desc;
        plg_set_all_owners((int32_t)slot_idx, name);
        uint32_t t_init0 = s5_sys_tick_ms();
        rc = desc->on_register(&s_slot_meta[slot_idx].ctx);
        ms_init = s5_sys_tick_ms() - t_init0;
        plg_set_all_owners(-1, 0);
    }
    rec->init_rc = rc;
    S5_LOG_BLOCK({
        char pl[88];
        uint32_t p = 0u;
        s5_fmt_str(pl, &p, sizeof(pl), "[prof] ");
        s5_fmt_str(pl, &p, sizeof(pl), name);
        s5_fmt_str(pl, &p, sizeof(pl), " io=");
        s5_fmt_u32(pl, &p, sizeof(pl), ms_io);
        s5_fmt_str(pl, &p, sizeof(pl), " init=");
        s5_fmt_u32(pl, &p, sizeof(pl), ms_init);
        s5_fmt_str(pl, &p, sizeof(pl), (rc == 0) ? " ok\n" : " err\n");
        s5_log_str(pl);
    });
    if (rc != 0) {
        if (plg_quarantine_failed(slot_idx, rec)) return -1;
        uint32_t removed_hooks = 0u;
        plg_release_all_owners((int32_t)slot_idx, &removed_hooks);
        if (removed_hooks > 0u)
            s5_yield_ms(40u);
        (void)s5_heap_free_owner((int32_t)slot_idx);
        s_slot_meta[slot_idx].active     = 0u;
        s_slot_meta[slot_idx].desc       = 0;
        s5_dmb_sy();
        __builtin_memset(dst, 0, alloc_size);
        s5_icache_sync_smp(load_base, alloc_size);
        plg_arena_free(load_base, alloc_size, seg_idx);
        s_slot_meta[slot_idx].load_base  = 0u;
        s_slot_meta[slot_idx].alloc_size = 0u;
        rec->status = S5_PLG_ERR_INIT;
        return -1;
    }
    rec->status = S5_PLG_OK;
    return 0;
}

static void plg_parse_list_line_locked(const char *line, uint32_t line_len) {
    uint32_t ls = 0u, le = line_len;
    while (ls < le && (line[ls] == ' ' || line[ls] == '\t')) ls++;
    if (ls >= le) return;

    if (line[ls] == '#') {
        /* Disabled plugin line? e.g. "# wfm.s5p" or "# netssh.s5p  # comment" */
        uint32_t p = ls + 1u;
        while (p < le && (line[p] == ' ' || line[p] == '\t')) p++;
        uint32_t ts = p;
        while (p < le && line[p] != ' ' && line[p] != '\t' && line[p] != '#') p++;
        uint32_t tlen = p - ts;
        if (tlen > 0u && tlen < S5_PLUGIN_NAME_MAX) {
            char tok[S5_PLUGIN_NAME_MAX];
            for (uint32_t k = 0u; k < tlen; ++k) tok[k] = line[ts + k];
            tok[tlen] = '\0';
            if (plg_is_valid_s5p_83(tok) && plg_catalog_find_locked(tok) < 0) {
                (void)plg_catalog_upsert_locked(tok, 0, 1, -1);
            }
        }
        return;
    }

    /* Strip optional inline "# ..." comment and trailing whitespace */
    for (uint32_t p = ls; p < le; ++p) {
        if (line[p] == '#') {
            le = p;
            break;
        }
    }
    while (le > ls && (line[le - 1u] == ' ' || line[le - 1u] == '\t')) le--;
    uint32_t nlen = le - ls;
    if (nlen == 0u || nlen >= S5_PLUGIN_NAME_MAX) return;
    if (g_plugin_ledger.listed_count >= S5_PLUGIN_MAX_COUNT) return;

    char fname[S5_PLUGIN_NAME_MAX];
    int bad = 0;
    for (uint32_t k = 0u; k < nlen; ++k) {
        char c = line[ls + k];
        if (c == '/' || c == '\\' || c == ':') bad = 1;
        if (c == '.' && k + 1u < nlen && line[ls + k + 1u] == '.') bad = 1;
        fname[k] = c;
    }
    fname[nlen] = '\0';
    if (bad || plg_strlen(fname) == 0u) return;

    for (uint32_t k = 0u; k < g_plugin_ledger.listed_count; ++k) {
        if (plg_streq_ci(g_plugin_ledger.records[k].name, fname))
            return;
    }
    uint8_t idx = g_plugin_ledger.listed_count++;
    plg_strcpy_lim(g_plugin_ledger.records[idx].name, fname, S5_PLUGIN_NAME_MAX);
    (void)plg_catalog_upsert_locked(fname, 1, 1, (int32_t)idx);
}

int s5_plugin_mgr_load_list(void) {
    s5_mutex_lock(&s_plg_lock);

    /* This path resets all arenas and is a boot operation, never an update. */
    for (uint32_t i = 0; i < S5_PLUGIN_MAX_COUNT; ++i) {
        if (s_slot_meta[i].reboot_only) {
            s5_mutex_unlock(&s_plg_lock);
            return S5_ERR_BUSY;
        }
    }
    static const char *const LIST_PATHS[2] = { "A:\\MODS\\LIST.TXT", "B:\\MODS\\LIST.TXT" };
    uint32_t list_fd = 0u;
    int found_drv = -1;

    s_catalog_count    = 0u;
    s_cat_needs_reboot = 0u;

    uint32_t t_list0 = s5_sys_tick_ms();
    for (int d = 0; d < 2; ++d) {
        if (s5_file_open(LIST_PATHS[d], S5_FOPEN_READ, &list_fd) == S5_OK) {
            found_drv = d;
            break;
        }
    }

    /* STRICT EXPLICIT-ONLY: No LIST.TXT -> load 0 plugins; disabled KV namespaces are preserved! */
    if (found_drv < 0) {
        g_plugin_ledger.list_found = 0u;
        s5_mutex_unlock(&s_plg_lock);
        return 0;
    }

    /* Stream LIST.TXT through a tiny 256 B stack buffer (0 B .bss, 0 B s5_heap, unlimited file size!) */
    g_plugin_ledger.list_found = 1u;
    g_plugin_ledger.list_drive = (uint8_t)found_drv;

    char line[128];
    uint32_t line_len = 0u;
    int first_chunk = 1;
    uint8_t chunk[256];

    for (;;) {
        uint32_t got = s5_file_stream_read(list_fd, chunk, (uint32_t)sizeof(chunk));
        uint32_t i = 0u;
        if (first_chunk) {
            first_chunk = 0;
            /* Skip optional UTF-8 BOM (EF BB BF) */
            if (got >= 3u && chunk[0] == 0xEFu && chunk[1] == 0xBBu && chunk[2] == 0xBFu)
                i = 3u;
        }
        for (; i <= got; ++i) {
            int is_eol = (i == got) ? (got == 0u) : (chunk[i] == '\n' || chunk[i] == '\r');
            if (is_eol) {
                if (line_len > 0u)
                    plg_parse_list_line_locked(line, line_len);
                line_len = 0u;
            } else if (i < got) {
                if (line_len < sizeof(line) - 1u)
                    line[line_len++] = (char)chunk[i];
            }
        }
        if (got == 0u)
            break;
    }
    s5_file_stream_close(list_fd);
    uint32_t ms_list_rd = s5_sys_tick_ms() - t_list0;

    S5_LOG_BLOCK({
        char ll[72];
        uint32_t p = 0u;
        s5_fmt_str(ll, &p, sizeof(ll), "[prof] list rd=");
        s5_fmt_u32(ll, &p, sizeof(ll), ms_list_rd);
        s5_fmt_str(ll, &p, sizeof(ll), " cat=");
        s5_fmt_u32(ll, &p, sizeof(ll), s_catalog_count);
        s5_fmt_str(ll, &p, sizeof(ll), " n=");
        s5_fmt_u32(ll, &p, sizeof(ll), g_plugin_ledger.listed_count);
        s5_fmt_str(ll, &p, sizeof(ll), "\n");
        s5_log_str(ll);
    });

    /* Pass 2: Load, relocate, verify, and initialize each listed plugin in exact LIST.TXT order */
    plg_reset_arenas();
    for (uint8_t idx = 0u; idx < g_plugin_ledger.listed_count; ++idx) {
        (void)plg_load_one((uint8_t)found_drv, idx, g_plugin_ledger.records[idx].name,
                           &g_plugin_ledger.records[idx]);
        int ci = plg_catalog_find_locked(g_plugin_ledger.records[idx].name);
        if (ci >= 0) {
            plg_cat_write_begin();
            s_catalog[ci].ledger_slot = (int8_t)idx;
            plg_cat_write_end();
        }
    }
    plg_catalog_normalize_locked();

    plg_recalc_ledger_counts();
    int loaded = (int)g_plugin_ledger.loaded_count;
    s5_mutex_unlock(&s_plg_lock);
    return loaded;
}

/* ============================================================================
 * Hot-Unload, Power-Off Deinit & RAM Hot-Reload (Luminol DevLink)
 * ============================================================================ */

static int plg_find_slot_by_name(const char *name) {
    if (!name || !name[0]) return -1;
    for (uint32_t i = 0u; i < g_plugin_ledger.listed_count; ++i) {
        if (plg_streq_ci(g_plugin_ledger.records[i].name, name))
            return (int)i;
    }
    return -1;
}

int32_t s5_plugin_find_owner_by_pc(uintptr_t pc) {
    uint32_t addr = (uint32_t)pc;
    for (uint32_t i = 0u; i < S5_PLUGIN_MAX_COUNT; ++i) {
        if (!s_slot_meta[i].active) continue;
        uint32_t lo = g_plugin_ledger.records[i].load_base;
        uint32_t sz = g_plugin_ledger.records[i].payload_size;
        if (lo != 0u && sz != 0u && addr >= lo && addr < lo + sz)
            return (int32_t)i;
    }
    uint32_t hr_lo = s_hotrun_lo;
    uint32_t hr_hi = s_hotrun_hi;
    if (hr_lo != 0u && addr >= hr_lo && addr < hr_hi)
        return S5_OWNER_HOTRUN;
    return -1;
}

const char *s5_plugin_find_name_by_pc(uintptr_t pc) {
    int32_t slot = s5_plugin_find_owner_by_pc(pc);
    if (slot == S5_OWNER_HOTRUN)
        return "hotrun";
    if (slot < 0 || (uint32_t)slot >= S5_PLUGIN_MAX_COUNT)
        return 0;
    return g_plugin_ledger.records[slot].name[0] ? g_plugin_ledger.records[slot].name : 0;
}

void s5_plugin_notify_config_ready(void) {
    for (uint32_t i = 0u; i < g_plugin_ledger.listed_count && i < S5_PLUGIN_MAX_COUNT; ++i) {
        S5PluginSlotMeta *m = &s_slot_meta[i];
        if (m->active && m->desc && m->desc->on_config_ready) {
            plg_set_all_owners((int32_t)i, g_plugin_ledger.records[i].name);
            m->desc->on_config_ready(&m->ctx);
            plg_set_all_owners(-1, 0);
        }
    }
}

void s5_plugin_deinit_all(s5_deinit_reason_t reason) {
    /* Reverse-order deinit during power-off/core_shutdown (pure RAM, idempotent) */
    __atomic_store_n(&s_plg_shutting_down, 1u, __ATOMIC_RELEASE);
    s5_dmb_sy();
    for (int32_t i = (int32_t)S5_PLUGIN_MAX_COUNT - 1; i >= 0; --i) {
        S5PluginSlotMeta *m = &s_slot_meta[i];
        if (m->active && m->desc && m->desc->on_deinit) {
            const S5PluginDesc *d = m->desc;
            m->desc = 0;
            d->on_deinit(&m->ctx, reason);
        }
    }
}

static int plg_unload_slot_internal(uint32_t slot, int keep_mem_reservation,
                                    int mark_catalog_disabled) {
    if (slot >= S5_PLUGIN_MAX_COUNT) return S5_ERR_INVAL;
    S5PluginSlotMeta *m = &s_slot_meta[slot];
    S5PluginRecord *rec = &g_plugin_ledger.records[slot];

    if (m->active) {
        /* Shared by direct unload and in-place replacement. Do not release
         * services or detach a single callback for a reboot-only slot.
         * Power-off uses deinit_all(), which can clear desc but not this latch. */
        if (m->reboot_only)
            return S5_ERR_BUSY;
        if (rec->status != S5_PLG_QUIESCING) {
            /* 0. Atomically verify no other live plugin borrows our services & detach them
             *    under ONE s_svc_lock acquisition (zero TOCTOU vs concurrent query_service). */
            if (s5_service_try_release_owner((int32_t)slot) != S5_OK)
                return S5_ERR_BUSY;

            /* 1. Detach Sched/Net/BT/Key/Photo/UI/Hooks FIRST so no new callbacks can enter */
            (void)s5_sched_release_owner((int32_t)slot);
            s5_net_release_owner((int32_t)slot);
            s5_key_release_owner((int32_t)slot);
            s5_photo_release_owner((int32_t)slot);
            s5_ui_rollback_owner((int32_t)slot);
            (void)s5_hook_remove_owner((int32_t)slot);

            /* 2. Wait for any in-flight UI render pass, UI callback, translation reader, or s5_sched callback to finish */
            for (uint32_t wait_ms = 0u;
                 (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_ui_is_tr_active() || s5_sched_is_busy()) && wait_ms < 2000u;
                 wait_ms += 2u) {
                s5_yield_ms(2u);
            }
            s5_yield_ms(40u);

            /* 3. Invoke optional plugin on_deinit(UNLOAD) to abort/drain workers & restore firmware tables */
            int ran_deinit = 0;
            if (m->desc && m->desc->on_deinit) {
                const S5PluginDesc *d = m->desc;
                m->desc = 0;
                d->on_deinit(&m->ctx, S5_DEINIT_UNLOAD);
                ran_deinit = 1;
            }

            /* 3A0. Sweep any remaining hooks / services / sched / net / BT / key callbacks left over */
            uint32_t late_hooks = 0u;
            plg_release_all_owners((int32_t)slot, &late_hooks);
            if (ran_deinit || late_hooks > 0u)
                s5_yield_ms(40u);
        }

        /* 3A. Final quiescence barrier: never reclaim/zero/reuse code if a UI/translation or sched callback is still live! */
        for (uint32_t wait_ms = 0u;
             (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_ui_is_tr_active() || s5_sched_is_busy()) && wait_ms < 500u;
             wait_ms += 2u) {
            s5_yield_ms(2u);
        }
        if (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_ui_is_tr_active() || s5_sched_is_busy()) {
            /* Keep m->active=1 and arena intact (QUIESCING) so late callbacks NEVER execute
             * zeroed or overwritten memory. Caller receives S5_ERR_BUSY and may retry later. */
            rec->status = S5_PLG_QUIESCING;
            s5_dmb_sy();
            plg_recalc_ledger_counts();
            s5_ui_invalidate();
            return S5_ERR_BUSY;
        }

        /* 3B. Auto-reclaim any remaining managed DRAM heap blocks owned by this plugin */
        (void)s5_heap_free_owner((int32_t)slot);

        /* 4. Clear active flag before zeroing old code + .bss and syncing 4-core I-cache */
        m->active = 0u;
        s5_dmb_sy();
        if (m->load_base != 0u && m->alloc_size > 0u) {
            uint8_t *zptr = plg_mem_ptr(m->load_base);
            if (zptr) __builtin_memset(zptr, 0, m->alloc_size);
            s5_icache_sync_smp(m->load_base, m->alloc_size);
        }
    }

    /* Return & coalesce arena span unconditionally when caller does not reuse it in-place */
    if (!keep_mem_reservation && m->load_base != 0u && m->alloc_size > 0u) {
        plg_arena_free(m->load_base, m->alloc_size, m->seg_idx);
        m->load_base  = 0u;
        m->alloc_size = 0u;
    }

    rec->status = S5_PLG_UNLOADED;
    if (mark_catalog_disabled) {
        int ci = plg_catalog_find_locked(rec->name);
        if (ci >= 0) {
            plg_cat_write_begin();
            s_catalog[ci].enabled = 0u;
            plg_catalog_normalize_in_seq_locked();
            plg_cat_write_end();
        }
    }
    plg_recalc_ledger_counts();
    return S5_OK;
}

int s5_plugin_unload(const char *name) {
    s5_mutex_lock(&s_plg_lock);
    int slot = plg_find_slot_by_name(name);
    int rc = (slot < 0) ? S5_ERR_INVAL : plg_unload_slot_internal((uint32_t)slot, 0, 1);
    s5_mutex_unlock(&s_plg_lock);
    if (rc == S5_OK || rc == S5_ERR_BUSY) {
        s5_ui_request_system_refresh();
        s5_ui_invalidate();
    }
    return rc;
}

static int plg_hot_load_locked(const char *name, const uint8_t *s5p_buf, uint32_t s5p_len,
                               uint32_t *out_slot, uint32_t *out_load_base, int32_t *out_init_rc) {
    if (out_slot) *out_slot = 0xFFFFFFFFu;
    if (out_load_base) *out_load_base = 0u;
    if (out_init_rc) *out_init_rc = 0;

    if (!name || !name[0] || !s5p_buf || s5p_len < (uint32_t)sizeof(S5PluginHeader))
        return (int)S5_PLG_ERR_HDR;

    /* Reject path separators / overly long names */
    uint32_t nlen = plg_strlen(name);
    if (nlen == 0u || nlen >= S5_PLUGIN_NAME_MAX)
        return (int)S5_PLG_ERR_HDR;
    for (uint32_t i = 0u; i < nlen; ++i) {
        char c = name[i];
        if (c == '/' || c == '\\' || c == ':') return (int)S5_PLG_ERR_HDR;
    }

    if (__atomic_load_n(&s_plg_shutting_down, __ATOMIC_ACQUIRE)) return S5_ERR_BUSY;
    /* Step 1: Parse & verify entire S5P3 header + CRC32 BEFORE unloading any live plugin! */
    S5PluginHeader hdr;
    __builtin_memcpy(&hdr, s5p_buf, sizeof(hdr));
    if (hdr.magic != S5_PLUGIN_HDR_MAGIC ||
        hdr.abi_major != S5_PLUGIN_ABI_MAJOR ||
        (hdr.flags & S5_PLG_HDR_FLAG_HOTRUN) != 0u ||
        hdr.payload_size == 0u ||
        (hdr.payload_size & 3u) != 0u ||
        hdr.entry_off >= hdr.payload_size ||
        !(hdr.entry_off & 1u) ||
        hdr.reloc_count > 4096u) {
        return (int)S5_PLG_ERR_HDR;
    }

    uint32_t reloc_bytes = hdr.reloc_count * 4u;
    if (hdr.payload_size > S5_PLUGIN_ARENA_TOTAL_SIZE ||
        hdr.bss_size > S5_PLUGIN_ARENA_TOTAL_SIZE - hdr.payload_size ||
        s5p_len < (uint32_t)sizeof(S5PluginHeader) + hdr.payload_size + reloc_bytes) {
        return (int)S5_PLG_ERR_HDR;
    }

    const uint8_t *src_payload = s5p_buf + sizeof(S5PluginHeader);
    const uint8_t *src_relocs  = src_payload + hdr.payload_size;
    uint32_t crc = 0xFFFFFFFFu;
    crc = plg_crc32_update(crc, src_payload, hdr.payload_size);
    if (reloc_bytes > 0u)
        crc = plg_crc32_update(crc, src_relocs, reloc_bytes);
    crc = ~crc;
    if (crc != hdr.crc32)
        return (int)S5_PLG_ERR_CRC;

    /* Pre-validate all relocation offsets before touching any active plugin */
    for (uint32_t i = 0u; i < hdr.reloc_count; ++i) {
        uint32_t r_off = 0u;
        __builtin_memcpy(&r_off, src_relocs + i * 4u, 4u);
        if ((r_off & 3u) != 0u || r_off > hdr.payload_size - 4u)
            return (int)S5_PLG_ERR_RELOC;
    }

    uint32_t image_bytes = hdr.payload_size + hdr.bss_size;
    uint32_t need_bytes  = (image_bytes + 127u) & ~127u;

    /* Step 2: Find existing slot (hot-reload!) or allocate a new ledger slot */
    int existing_slot = plg_find_slot_by_name(name);
    uint32_t slot = 0u;
    if (existing_slot >= 0) {
        slot = (uint32_t)existing_slot;
    } else {
        /* Prefer reusing an UNLOADED slot if ledger is full, else append */
        int free_slot = -1;
        if (g_plugin_ledger.listed_count < S5_PLUGIN_MAX_COUNT) {
            free_slot = (int)g_plugin_ledger.listed_count++;
            g_plugin_ledger.records[free_slot].status = S5_PLG_ERR_OOM;
        } else {
            for (uint32_t i = 0u; i < S5_PLUGIN_MAX_COUNT; ++i) {
                if (g_plugin_ledger.records[i].status == S5_PLG_UNLOADED && !s_slot_meta[i].active) {
                    free_slot = (int)i;
                    break;
                }
            }
        }
        if (free_slot < 0)
            return (int)S5_PLG_ERR_OOM;
        plg_catalog_detach_slot_locked(free_slot);
        slot = (uint32_t)free_slot;
    }

    /* Step 3: Cleanly unload old instance (preserving its RAM slot ONLY after complete
     * quiescence if large enough, else returning & coalescing the old span with zero leak!) */
    int can_reuse = (s_slot_meta[slot].load_base != 0u &&
                     s_slot_meta[slot].alloc_size >= need_bytes &&
                     (s_slot_meta[slot].active || g_plugin_ledger.records[slot].status == S5_PLG_UNLOADED));
    if (s_slot_meta[slot].active || existing_slot >= 0) {
        int urc = plg_unload_slot_internal(slot, can_reuse, 0);
        if (urc != S5_OK)
            return urc;
    }
    if (s_slot_meta[slot].active || g_plugin_ledger.records[slot].status == S5_PLG_QUIESCING)
        return S5_ERR_BUSY;
    if (can_reuse && (s_slot_meta[slot].load_base == 0u || s_slot_meta[slot].alloc_size < need_bytes))
        can_reuse = 0;

    uint32_t load_base  = 0u;
    uint32_t alloc_size = need_bytes;
    uint8_t  seg_idx    = 0u;
    if (can_reuse) {
        load_base  = s_slot_meta[slot].load_base;
        alloc_size = s_slot_meta[slot].alloc_size;
        seg_idx    = s_slot_meta[slot].seg_idx;
    } else {
        if (plg_arena_alloc(need_bytes, &load_base, &seg_idx, &alloc_size) < 0) {
            plg_strcpy_lim(g_plugin_ledger.records[slot].name, name, S5_PLUGIN_NAME_MAX);
            g_plugin_ledger.records[slot].status = S5_PLG_ERR_OOM;
            int ci = plg_catalog_find_locked(name);
            if (ci >= 0) {
                plg_cat_write_begin();
                s_catalog[ci].ledger_slot = (int8_t)slot;
                plg_cat_write_end();
            }
            plg_recalc_ledger_counts();
            return (int)S5_PLG_ERR_OOM;
        }
    }

    /* Step 4: Copy payload, apply R_ARM_ABS32 relocs, zero .bss, sync 4-core I-Cache */
    uint8_t *dst = plg_mem_ptr(load_base);
    if (!dst) {
        if (!can_reuse) plg_arena_free(load_base, alloc_size, seg_idx);
        plg_strcpy_lim(g_plugin_ledger.records[slot].name, name, S5_PLUGIN_NAME_MAX);
        g_plugin_ledger.records[slot].status = S5_PLG_ERR_OOM;
        plg_recalc_ledger_counts();
        return (int)S5_PLG_ERR_OOM;
    }
    __builtin_memcpy(dst, src_payload, hdr.payload_size);
    for (uint32_t i = 0u; i < hdr.reloc_count; ++i) {
        uint32_t r_off = 0u;
        __builtin_memcpy(&r_off, src_relocs + i * 4u, 4u);
        uint32_t w = 0u;
        __builtin_memcpy(&w, dst + r_off, 4u);
        w += load_base;
        __builtin_memcpy(dst + r_off, &w, 4u);
    }
    if (hdr.bss_size > 0u)
        __builtin_memset(dst + hdr.payload_size, 0, hdr.bss_size);
    s5_icache_sync_smp(load_base, image_bytes);

    S5PluginRecord *rec = &g_plugin_ledger.records[slot];
    plg_strcpy_lim(rec->name, name, S5_PLUGIN_NAME_MAX);
    rec->load_base    = load_base;
    rec->payload_size = hdr.payload_size;
    rec->bss_size     = hdr.bss_size;
    rec->crc32        = crc;

    s_slot_meta[slot].load_base  = load_base;
    s_slot_meta[slot].alloc_size = alloc_size;
    s_slot_meta[slot].seg_idx    = seg_idx;
    s_slot_meta[slot].desc       = 0;
    s_slot_meta[slot].reboot_only = 0u;
    s5_dmb_sy();
    s_slot_meta[slot].active     = 1u;
    s5_dmb_sy();
    plg_init_ctx(&s_slot_meta[slot].ctx, (int32_t)slot, rec->name);

    /* Step 5: Execute ABI v3 s5_plugin_entry() -> on_register() with full owner tracking */
    const S5PluginDesc *desc = plg_invoke_entry(rec->name, load_base, hdr.entry_off);
    int rc = -1;
    if (plg_validate_desc(desc, load_base, hdr.payload_size)) {
        plg_latch_lifetime(slot, desc);
        s_slot_meta[slot].desc = desc;
        plg_set_all_owners((int32_t)slot, rec->name);
        rc = desc->on_register(&s_slot_meta[slot].ctx);
        plg_set_all_owners(-1, 0);
    }

    rec->init_rc = rc;
    if (out_slot) *out_slot = slot;
    if (out_load_base) *out_load_base = load_base;
    if (out_init_rc) *out_init_rc = rc;

    if (rc != 0) {
        if (plg_quarantine_failed(slot, rec)) {
            int ci = plg_catalog_find_locked(name);
            if (ci >= 0) {
                plg_cat_write_begin();
                s_catalog[ci].ledger_slot = (int8_t)slot;
                plg_cat_write_end();
            }
            plg_recalc_ledger_counts();
            return (int)S5_PLG_ERR_INIT;
        }
        uint32_t removed_hooks = 0u;
        plg_release_all_owners((int32_t)slot, &removed_hooks);
        /* Wait for any concurrent EGL render, UI callback, translation table reader, or sched task
         * that may have observed plugin UI/translation pointers during partial on_register()! */
        for (uint32_t wait_ms = 0u;
             (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_ui_is_tr_active() || s5_sched_is_busy()) && wait_ms < 500u;
             wait_ms += 2u) {
            s5_yield_ms(2u);
        }
        if (removed_hooks > 0u)
            s5_yield_ms(40u);
        if (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_ui_is_tr_active() || s5_sched_is_busy()) {
            /* Keep arena intact (QUIESCING) so concurrent readers never hit zeroed .rodata/code,
             * but clear desc so s5_plugin_deinit_all() never calls on_deinit() on a failed-init plugin. */
            s_slot_meta[slot].desc = 0;
            rec->status = S5_PLG_QUIESCING;
            s5_dmb_sy();
            int ci = plg_catalog_find_locked(name);
            if (ci >= 0) {
                plg_cat_write_begin();
                s_catalog[ci].ledger_slot = (int8_t)slot;
                plg_cat_write_end();
            }
            plg_recalc_ledger_counts();
            return (int)S5_PLG_ERR_INIT;
        }
        (void)s5_heap_free_owner((int32_t)slot);
        s_slot_meta[slot].active     = 0u;
        s_slot_meta[slot].desc       = 0;
        s5_dmb_sy();
        __builtin_memset(dst, 0, alloc_size);
        s5_icache_sync_smp(load_base, alloc_size);
        plg_arena_free(load_base, alloc_size, seg_idx);
        s_slot_meta[slot].load_base  = 0u;
        s_slot_meta[slot].alloc_size = 0u;
        rec->status = S5_PLG_ERR_INIT;
        int ci = plg_catalog_find_locked(name);
        if (ci >= 0) {
            plg_cat_write_begin();
            s_catalog[ci].ledger_slot = (int8_t)slot;
            plg_cat_write_end();
        }
        plg_recalc_ledger_counts();
        return (int)S5_PLG_ERR_INIT;
    }

    rec->status = S5_PLG_OK;
    (void)plg_catalog_upsert_ex_locked(rec->name, 1, 0, (int32_t)slot, 1);
    plg_recalc_ledger_counts();
    /* Replay persisted KV UI settings & key bindings, then fire on_config_ready() */
    (void)s5_ui_cfg_load_owner((int32_t)slot);
    if (s_slot_meta[slot].desc && s_slot_meta[slot].desc->on_config_ready) {
        plg_set_all_owners((int32_t)slot, rec->name);
        s_slot_meta[slot].desc->on_config_ready(&s_slot_meta[slot].ctx);
        plg_set_all_owners(-1, 0);
    }
    return (int)S5_PLG_OK;
}

int s5_plugin_hot_load(const char *name, const uint8_t *s5p_buf, uint32_t s5p_len,
                       uint32_t *out_slot, uint32_t *out_load_base, int32_t *out_init_rc) {
    s5_mutex_lock(&s_plg_lock);
    int rc = plg_hot_load_locked(name, s5p_buf, s5p_len, out_slot, out_load_base, out_init_rc);
    s5_mutex_unlock(&s_plg_lock);
    s5_ui_request_system_refresh();
    s5_ui_invalidate();
    return rc;
}

const S5PluginLedger *s5_plugin_get_ledger(void) {
    return &g_plugin_ledger;
}

static void hotrun_out_str(S5HotRunCtx *ctx, const char *s) {
    if (!ctx || !s || !ctx->out_buf || ctx->out_cap <= 1u)
        return;
    uint32_t lim = ctx->out_cap - 1u;
    if (ctx->out_len > lim)
        ctx->out_len = lim;
    while (*s && ctx->out_len < lim)
        ctx->out_buf[ctx->out_len++] = *s++;
    ctx->out_buf[ctx->out_len] = '\0';
}

static void hotrun_out_u32(S5HotRunCtx *ctx, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u && n < 10u) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
        for (uint32_t i = 0u; i < n / 2u; ++i) {
            char t = tmp[i];
            tmp[i] = tmp[n - 1u - i];
            tmp[n - 1u - i] = t;
        }
    }
    tmp[n] = '\0';
    hotrun_out_str(ctx, tmp);
}

static void hotrun_out_hex(S5HotRunCtx *ctx, uint32_t v) {
    static const char kHex[] = "0123456789ABCDEF";
    char tmp[11];
    tmp[0] = '0';
    tmp[1] = 'x';
    for (uint32_t i = 0u; i < 8u; ++i)
        tmp[2u + i] = kHex[(v >> (28u - i * 4u)) & 0xFu];
    tmp[10] = '\0';
    hotrun_out_str(ctx, tmp);
}

static int32_t plg_invoke_hotrun(S5HotRunCtx *ctx, uint32_t load_base, uint32_t entry_off) {
#ifdef S5_HOST_TEST
    (void)entry_off;
    return s_host_hotrun_resolver ? s_host_hotrun_resolver(ctx, load_base) : 0;
#else
    s5_hotrun_entry_fn entry_fn = (s5_hotrun_entry_fn)(uintptr_t)(load_base + entry_off);
    return entry_fn(ctx);
#endif
}

int s5_plugin_hot_run(const uint8_t *s5p_buf, uint32_t s5p_len, const char *arg,
                      char *out_buf, uint32_t out_cap, int32_t *out_rc) {
    if (out_rc) *out_rc = 0;
    if (out_buf && out_cap > 0u) out_buf[0] = '\0';

    if (!s5p_buf || s5p_len < (uint32_t)sizeof(S5PluginHeader))
        return (int)S5_PLG_ERR_HDR;

    S5PluginHeader hdr;
    __builtin_memcpy(&hdr, s5p_buf, sizeof(hdr));
    if (hdr.magic != S5_PLUGIN_HDR_MAGIC ||
        hdr.abi_major != S5_PLUGIN_ABI_MAJOR ||
        hdr.flags != S5_PLG_HDR_FLAG_HOTRUN ||
        hdr.payload_size == 0u ||
        (hdr.payload_size & 3u) != 0u ||
        hdr.entry_off >= hdr.payload_size ||
        !(hdr.entry_off & 1u) ||
        hdr.reloc_count > 4096u) {
        return (int)S5_PLG_ERR_HDR;
    }

    uint32_t reloc_bytes = hdr.reloc_count * 4u;
    if (hdr.payload_size > S5_PLUGIN_ARENA_TOTAL_SIZE ||
        hdr.bss_size > S5_PLUGIN_ARENA_TOTAL_SIZE - hdr.payload_size ||
        s5p_len - (uint32_t)sizeof(S5PluginHeader) < hdr.payload_size + reloc_bytes) {
        return (int)S5_PLG_ERR_HDR;
    }

    const uint8_t *src_payload = s5p_buf + sizeof(S5PluginHeader);
    const uint8_t *src_relocs  = src_payload + hdr.payload_size;
    uint32_t crc = 0xFFFFFFFFu;
    crc = plg_crc32_update(crc, src_payload, hdr.payload_size);
    if (reloc_bytes > 0u)
        crc = plg_crc32_update(crc, src_relocs, reloc_bytes);
    crc = ~crc;
    if (crc != hdr.crc32)
        return (int)S5_PLG_ERR_CRC;

    for (uint32_t i = 0u; i < hdr.reloc_count; ++i) {
        uint32_t r_off = 0u;
        __builtin_memcpy(&r_off, src_relocs + i * 4u, 4u);
        if ((r_off & 3u) != 0u || r_off > hdr.payload_size - 4u)
            return (int)S5_PLG_ERR_RELOC;
    }

    if (__atomic_load_n(&s_plg_shutting_down, __ATOMIC_ACQUIRE) != 0u)
        return S5_ERR_BUSY;
    if (__sync_lock_test_and_set(&s_hotrun_busy, 1u) != 0u)
        return S5_ERR_BUSY;
    if (__atomic_load_n(&s_plg_shutting_down, __ATOMIC_ACQUIRE) != 0u) {
        __sync_lock_release(&s_hotrun_busy);
        return S5_ERR_BUSY;
    }

    uint32_t image_bytes = hdr.payload_size + hdr.bss_size;
    uint32_t need_bytes  = (image_bytes + 127u) & ~127u;
    uint32_t load_base   = 0u;
    uint32_t alloc_size  = 0u;
    uint8_t  seg_idx     = 0u;

    s5_mutex_lock(&s_plg_lock);
    int alloc_rc = plg_arena_alloc(need_bytes, &load_base, &seg_idx, &alloc_size);
    if (alloc_rc >= 0)
        plg_recalc_ledger_counts();
    s5_mutex_unlock(&s_plg_lock);
    if (alloc_rc < 0) {
        __sync_lock_release(&s_hotrun_busy);
        return (int)S5_PLG_ERR_OOM;
    }

    uint8_t *dst = plg_mem_ptr(load_base);
    if (!dst) {
        s5_mutex_lock(&s_plg_lock);
        plg_arena_free(load_base, alloc_size, seg_idx);
        plg_recalc_ledger_counts();
        s5_mutex_unlock(&s_plg_lock);
        __sync_lock_release(&s_hotrun_busy);
        return (int)S5_PLG_ERR_OOM;
    }

    __builtin_memcpy(dst, src_payload, hdr.payload_size);
    for (uint32_t i = 0u; i < hdr.reloc_count; ++i) {
        uint32_t r_off = 0u;
        __builtin_memcpy(&r_off, src_relocs + i * 4u, 4u);
        uint32_t w = 0u;
        __builtin_memcpy(&w, dst + r_off, 4u);
        w += load_base;
        __builtin_memcpy(dst + r_off, &w, 4u);
    }
    if (hdr.bss_size > 0u)
        __builtin_memset(dst + hdr.payload_size, 0, hdr.bss_size);
    s5_icache_sync_smp(load_base, image_bytes);

    S5HotRunCtx hctx;
    hctx.abi_major     = S5_PLUGIN_ABI_MAJOR;
    hctx.arg           = arg ? arg : "";
    hctx.out_buf       = out_buf;
    hctx.out_cap       = out_cap;
    hctx.out_len       = 0u;
    hctx.query_service = s5_service_query;
    hctx.out_str       = hotrun_out_str;
    hctx.out_u32       = hotrun_out_u32;
    hctx.out_hex       = hotrun_out_hex;

    s_hotrun_lo = load_base;
    s_hotrun_hi = load_base + hdr.payload_size;
    s5_dmb_sy();
#ifdef S5_HOST_TEST
    /* On host mock tests, snippets execute via host callback outside [s_hotrun_lo, s_hotrun_hi).
     * On real ARM hardware, PC-based ownership resolves S5_OWNER_HOTRUN / "hotrun" cleanly without
     * mutating global *_loading_owner outside s_plg_lock (preventing races with hot-load & Core UI). */
    plg_set_all_owners(S5_OWNER_HOTRUN, "hotrun");
#endif
    int32_t rc = plg_invoke_hotrun(&hctx, load_base, hdr.entry_off);
#ifdef S5_HOST_TEST
    plg_set_all_owners(-1, 0);
#endif

    if (out_buf && out_cap > 0u)
        out_buf[out_cap - 1u] = '\0';

    /* Automatically detach any leaked hooks/timers/services/UI/net/heap and quiesce before zeroing RWX code */
    uint32_t removed_hooks = 0u;
    plg_release_all_owners(S5_OWNER_HOTRUN, &removed_hooks);
    if (removed_hooks > 0u)
        s5_yield_ms(40u);
    uint32_t q_waited = 0u;
    while ((s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_ui_is_tr_active() || s5_sched_is_busy()) &&
           q_waited < 500u) {
        s5_yield_ms(2u);
        q_waited += 2u;
    }
    int safe_reclaim = !(s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_ui_is_tr_active() ||
                         s5_sched_is_busy()) &&
                       (__atomic_load_n(&s_plg_shutting_down, __ATOMIC_ACQUIRE) == 0u);
    if (safe_reclaim) {
        s_hotrun_lo = 0u;
        s_hotrun_hi = 0u;
        s5_dmb_sy();
        (void)s5_heap_free_owner(S5_OWNER_HOTRUN);

        __builtin_memset(dst, 0, alloc_size);
        s5_icache_sync_smp(load_base, alloc_size);

        s5_mutex_lock(&s_plg_lock);
        plg_arena_free(load_base, alloc_size, seg_idx);
        plg_recalc_ledger_counts();
        s5_mutex_unlock(&s_plg_lock);
    } else {
        /* Fail-safe: leave span pinned rather than freeing/zeroing active code/rodata under concurrent reader */
        s_hotrun_lo = 0u;
        s_hotrun_hi = 0u;
        s5_dmb_sy();
    }
    __sync_lock_release(&s_hotrun_busy);

    if (out_rc) *out_rc = rc;
    return (int)S5_PLG_OK;
}

/* ============================================================================
 * Runtime Catalog, Lazy SD Scan & Reboot-to-Apply LIST.TXT Persistence
 *
 * Lock-free Seqlock readers guarantee ZERO self-deadlock with s_plg_lock and
 * ZERO AB-BA deadlock with the EGL render thread (s_render_busy).
 * Non-render callers use s5_plugin_catalog_snapshot() for atomic full snapshots.
 * ============================================================================ */

uint32_t s5_plugin_catalog_count(void) {
    s5_dmb_sy();
    uint32_t cnt = s_catalog_count;
    return (cnt <= S5_PLUGIN_CATALOG_MAX) ? cnt : S5_PLUGIN_CATALOG_MAX;
}

uint32_t s5_plugin_catalog_snapshot(S5PluginCatalogEntry *out_buf, uint32_t max_entries) {
    if (!out_buf || max_entries == 0u) return 0u;
    s5_mutex_lock(&s_plg_lock);
    uint32_t cnt = s_catalog_count;
    if (cnt > S5_PLUGIN_CATALOG_MAX) cnt = S5_PLUGIN_CATALOG_MAX;
    if (cnt > max_entries) cnt = max_entries;
    for (uint32_t i = 0u; i < cnt; ++i)
        out_buf[i] = s_catalog[i];
    s5_mutex_unlock(&s_plg_lock);
    return cnt;
}

int s5_plugin_catalog_get(uint32_t idx, S5PluginCatalogEntry *out_entry) {
    if (!out_entry || idx >= S5_PLUGIN_CATALOG_MAX) return S5_ERR_INVAL;
    for (uint32_t tries = 0u; tries < 64u; ++tries) {
        uint32_t seq0 = s_cat_seq;
        s5_dmb_sy();
        if (seq0 & 1u) {
#ifndef S5_HOST_TEST
            __asm__ volatile("yield" ::: "memory");
#endif
            continue;
        }
        uint32_t cnt = s_catalog_count;
        if (idx >= cnt || cnt > S5_PLUGIN_CATALOG_MAX) {
            s5_dmb_sy();
            if (s_cat_seq == seq0)
                return S5_ERR_INVAL;
            continue;
        }
        S5PluginCatalogEntry snap = s_catalog[idx];
        s5_dmb_sy();
        if (s_cat_seq == seq0) {
            *out_entry = snap;
            return S5_OK;
        }
    }
    return S5_ERR_BUSY;
}

int s5_plugin_catalog_find(const char *name) {
    if (!name || !name[0]) return -1;
    uint32_t cnt = s5_plugin_catalog_count();
    for (uint32_t i = 0u; i < cnt; ++i) {
        S5PluginCatalogEntry ent;
        if (s5_plugin_catalog_get(i, &ent) == S5_OK && plg_streq_ci(ent.name, name))
            return (int)i;
    }
    return -1;
}

typedef struct {
    int added;
} PlgScanCtx;

static int plg_scan_sd_cb(const S5DirEntry *ent, void *ctx) {
    PlgScanCtx *sc = (PlgScanCtx *)ctx;
    if (!ent || !sc || (ent->attr & S5_DIR_ATTR_DIR) != 0u) return 1;
    if (!plg_is_valid_s5p_83(ent->name)) return 1;

    s5_mutex_lock(&s_plg_lock);
    if (plg_catalog_find_locked(ent->name) < 0 && s_catalog_count < S5_PLUGIN_CATALOG_MAX) {
        int slot = plg_find_slot_by_name(ent->name);
        int is_en = (slot >= 0 && s_slot_meta[slot].active &&
                     g_plugin_ledger.records[slot].status == S5_PLG_OK) ? 1 : 0;
        if (plg_catalog_upsert_locked(ent->name, is_en, 0, slot) >= 0)
            sc->added++;
    }
    s5_mutex_unlock(&s_plg_lock);
    return 1;
}

int s5_plugin_catalog_scan_sd(void) {
    PlgScanCtx sc = { 0 };
    s5_mutex_lock(&s_plg_lock);
    uint8_t drv = (g_plugin_ledger.list_drive == 1u) ? 1u : 0u;
    int had_list = g_plugin_ledger.list_found ? 1 : 0;
    s5_mutex_unlock(&s_plg_lock);

    const char *dir0 = (drv == 1u) ? "B:\\MODS" : "A:\\MODS";
    int rc = s5_dir_list(dir0, plg_scan_sd_cb, &sc);
    if (!had_list && (rc < 0 || (sc.added == 0 && s5_plugin_catalog_count() == 0u))) {
        uint8_t alt = (drv == 0u) ? 1u : 0u;
        const char *dir1 = (alt == 1u) ? "B:\\MODS" : "A:\\MODS";
        int rc1 = s5_dir_list(dir1, plg_scan_sd_cb, &sc);
        if (rc1 >= 0 && (rc < 0 || sc.added > 0)) {
            s5_mutex_lock(&s_plg_lock);
            g_plugin_ledger.list_drive = alt;
            s5_mutex_unlock(&s_plg_lock);
            rc = rc1;
        }
    }
    if (rc < 0)
        return rc;
    if (sc.added > 0) {
        s5_mutex_lock(&s_plg_lock);
        plg_catalog_normalize_locked();
        s5_mutex_unlock(&s_plg_lock);
    }
    return sc.added;
}

void s5_plugin_list_wait_idle(void) {
    s5_mutex_lock(&s_list_io_lock);
    s5_mutex_unlock(&s_list_io_lock);
}

int s5_plugin_list_save(void) {
    s5_mutex_lock(&s_list_io_lock);

    /* Snapshot & format the ENTIRE LIST.TXT atomically under s_plg_lock (zero mid-write tearing!) */
    s5_mutex_lock(&s_plg_lock);
    plg_catalog_normalize_locked();
    uint8_t drv = (g_plugin_ledger.list_drive == 1u) ? 1u : 0u;
    int had_list = g_plugin_ledger.list_found ? 1 : 0;
    uint32_t cnt = s_catalog_count;
    if (cnt > S5_PLUGIN_CATALOG_MAX) cnt = S5_PLUGIN_CATALOG_MAX;

    static const char HEADER[] =
        "# Lumix DC-S5 Explicit Mod Startup & Chained Hook Order (FAT32 8.3)\n"
        "# Managed by Luminol Plugin Manager (top -> bottom = 1st -> last)\n";
    uint32_t pos = 0u;
    uint32_t hlen = (uint32_t)(sizeof(HEADER) - 1u);
    if (hlen < sizeof(s_list_io_buf)) {
        __builtin_memcpy(s_list_io_buf, HEADER, hlen);
        pos = hlen;
    }
    for (uint32_t i = 0u; i < cnt; ++i) {
        const S5PluginCatalogEntry *ent = &s_catalog[i];
        uint32_t need = (ent->enabled ? 0u : 2u) + plg_strlen(ent->name) + 1u;
        if (pos + need > (uint32_t)sizeof(s_list_io_buf))
            break;
        if (!ent->enabled) {
            s_list_io_buf[pos++] = '#';
            s_list_io_buf[pos++] = ' ';
        }
        for (uint32_t k = 0u; ent->name[k]; ++k)
            s_list_io_buf[pos++] = ent->name[k];
        s_list_io_buf[pos++] = '\n';
    }
    s5_mutex_unlock(&s_plg_lock);

    const char *path = (drv == 1u) ? "B:\\MODS\\LIST.TXT" : "A:\\MODS\\LIST.TXT";
    uint32_t fd = 0u;
    int rc = s5_file_open(path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &fd);
    if (rc != S5_OK && !had_list) {
        uint8_t alt = (drv == 0u) ? 1u : 0u;
        const char *alt_path = (alt == 1u) ? "B:\\MODS\\LIST.TXT" : "A:\\MODS\\LIST.TXT";
        rc = s5_file_open(alt_path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &fd);
        if (rc == S5_OK)
            drv = alt;
    }
    if (rc != S5_OK) {
        s5_mutex_unlock(&s_list_io_lock);
        return rc;
    }

    rc = s5_file_stream_write(fd, s_list_io_buf, pos);
    s5_file_stream_close(fd);
    if (rc != S5_OK) {
        s5_mutex_unlock(&s_list_io_lock);
        return rc;
    }

    s5_mutex_lock(&s_plg_lock);
    g_plugin_ledger.list_found = 1u;
    g_plugin_ledger.list_drive = drv;
    plg_cat_write_begin();
    for (uint32_t i = 0u; i < s_catalog_count && i < cnt; ++i)
        s_catalog[i].in_list_txt = 1u;
    plg_cat_write_end();
    s5_mutex_unlock(&s_plg_lock);

    s5_mutex_unlock(&s_list_io_lock);
    return S5_OK;
}

int s5_plugin_catalog_set_enabled(const char *name, int enable) {
    if (!name || !name[0]) return S5_ERR_INVAL;

    s5_mutex_lock(&s_plg_lock);
    int ci = plg_catalog_find_locked(name);
    if (ci < 0) {
        s5_mutex_unlock(&s_plg_lock);
        return S5_ERR_INVAL;
    }

    uint8_t want = enable ? 1u : 0u;
    if (s_catalog[ci].enabled == want) {
        s5_mutex_unlock(&s_plg_lock);
        return ci;
    }

    if (want) {
        uint32_t en_cnt = 0u;
        for (uint32_t i = 0u; i < s_catalog_count; ++i) {
            if (s_catalog[i].enabled) en_cnt++;
        }
        if (en_cnt >= S5_PLUGIN_MAX_COUNT) {
            s5_mutex_unlock(&s_plg_lock);
            return S5_ERR_BUSY;
        }
    }

    /* Mutate enabled flag AND re-normalize inside ONE seqlock transaction (zero intermediate state!) */
    plg_cat_write_begin();
    s_catalog[ci].enabled = want;
    plg_catalog_normalize_in_seq_locked();
    plg_cat_write_end();

    s_cat_needs_reboot = 1u;
    int new_idx = plg_catalog_find_locked(name);
    s5_mutex_unlock(&s_plg_lock);
    return new_idx;
}

int s5_plugin_catalog_move(const char *name, int delta) {
    if (!name || !name[0] || (delta != -1 && delta != 1))
        return S5_ERR_INVAL;

    s5_mutex_lock(&s_plg_lock);
    int ci = plg_catalog_find_locked(name);
    if (ci < 0 || (uint32_t)ci >= s_catalog_count) {
        s5_mutex_unlock(&s_plg_lock);
        return S5_ERR_INVAL;
    }
    uint32_t idx = (uint32_t)ci;
    if ((delta < 0 && idx == 0u) || (delta > 0 && idx + 1u >= s_catalog_count)) {
        s5_mutex_unlock(&s_plg_lock);
        return S5_ERR_INVAL;
    }
    uint32_t dst = (delta < 0) ? (idx - 1u) : (idx + 1u);

    /* Only enabled plugins may be reordered (disabled tail stays sorted alphabetically A -> Z) */
    if (!s_catalog[idx].enabled || !s_catalog[dst].enabled) {
        s5_mutex_unlock(&s_plg_lock);
        return S5_ERR_INVAL;
    }

    plg_cat_write_begin();
    S5PluginCatalogEntry tmp = s_catalog[idx];
    s_catalog[idx] = s_catalog[dst];
    s_catalog[dst] = tmp;
    plg_cat_write_end();

    s_cat_needs_reboot = 1u;
    s5_mutex_unlock(&s_plg_lock);
    return (int)dst;
}

int s5_plugin_catalog_needs_reboot(void) {
    s5_dmb_sy();
    return s_cat_needs_reboot ? 1 : 0;
}
