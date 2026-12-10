/* Strictly Explicit LIST.TXT Multi-Plugin Relocatable Loader ("S5P3")
 *
 * Rules enforced:
 *   1. Reads ONLY A:\MODS\LIST.TXT (fallback B:\MODS\LIST.TXT).
 *   2. NEVER auto-scans directories: a .s5p file NOT listed in LIST.TXT is NEVER loaded!
 *   3. Loads, relocates (R_ARM_ABS32), CRC32-verifies, I-Cache-syncs, and calls
 *      s5_plugin_entry() -> on_register(ctx) in the EXACT line order of LIST.TXT.
 *   4. A corrupted/missing entry is recorded as failed and skipped without blocking valid mods.
 *   5. 3-Segment Best-Fit Coalescing Free-Span Allocator (zero-malloc, zero middle-hole leaks
 *      on DevLink hot-unload / hot-reload). Reuses Core's 16 KiB 64B-aligned DMA buffer.
 */
#include "s5_plugin_abi.h"
#include "s5_sched_abi.h"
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
    uint8_t             pad[2];
    const S5PluginDesc *desc;
    S5PluginCtx         ctx;
} S5PluginSlotMeta;

static S5FreeSpan       s_free_spans[S5_ARENA_MAX_SPANS];
static S5PluginSlotMeta s_slot_meta[S5_PLUGIN_MAX_COUNT];
static S5TaskMutex      s_plg_lock     = S5_TASK_MUTEX_INIT;
static int32_t          s_loading_slot = -1;

/* ============================================================================
 * 3-Segment Best-Fit Coalescing RWX Arena Allocator (1,012 KiB Total)
 *   - Arena 0: 0x07205000..0x07266FFF (392 KiB)
 *   - Arena 1: 0x07140000..0x071BFFFF (512 KiB; 0x071C0000..0x071FFFFF reserved for DevLink RX)
 *   - Arena 2: 0x070DD000..0x070F7FFF (108 KiB)
 * ============================================================================ */

static void plg_reset_arenas(void) {
    for (uint32_t i = 0u; i < S5_ARENA_MAX_SPANS; ++i) {
        s_free_spans[i].base    = 0u;
        s_free_spans[i].size    = 0u;
        s_free_spans[i].seg_idx = 0u;
        s_free_spans[i].used    = 0u;
    }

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

uint32_t s5_plugin_arena_free_bytes(void) {
    uint32_t free_b = 0u;
    for (uint32_t i = 0u; i < S5_ARENA_MAX_SPANS; ++i) {
        if (s_free_spans[i].used)
            free_b += s_free_spans[i].size;
    }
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

    uint32_t free_b = s5_plugin_arena_free_bytes();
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

static int plg_validate_desc(const S5PluginDesc *desc, uint32_t load_base, uint32_t payload_size) {
    if (!desc) return 0;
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
}

static uint32_t plg_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    return s5_crc32_update(crc, buf, len);
}

static uint32_t plg_strlen(const char *s) {
    uint32_t n = 0u;
    while (s[n]) n++;
    return n;
}

static int plg_streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'a' && *a <= 'z') ? (char)(*a - 32) : *a;
        char cb = (*b >= 'a' && *b <= 'z') ? (char)(*b - 32) : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static void plg_strcpy_lim(char *dst, const char *src, uint32_t max_len) {
    uint32_t i = 0u;
    while (i + 1u < max_len && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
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
    s_loading_slot = -1;
    uint8_t *p = (uint8_t *)&g_plugin_ledger;
    for (uint32_t i = 0u; i < sizeof(g_plugin_ledger); ++i) p[i] = 0u;
    uint8_t *m = (uint8_t *)s_slot_meta;
    for (uint32_t i = 0u; i < sizeof(s_slot_meta); ++i) m[i] = 0u;
    plg_reset_arenas();
    g_plugin_ledger.magic = S5_LEDGER_MAGIC;
}

static uint32_t plg_fs_read_exact(uint32_t fd, uint8_t *dst, uint32_t len) {
    return s5_file_stream_read(fd, dst, len);
}

static int plg_load_one(uint8_t drive_idx, uint8_t slot_idx, const char *name,
                        S5PluginRecord *rec) {
    uint32_t t0 = s5_sys_tick_ms();
    plg_strcpy_lim(rec->name, name, S5_PLUGIN_NAME_MAX);
    rec->status = S5_PLG_ERR_OPEN;

    /* Build path "A:\MODS\<name>" or "B:\MODS\<name>" */
    char path[64];
    path[0] = (drive_idx == 0u) ? 'A' : 'B';
    path[1] = ':'; path[2] = '\\'; path[3] = 'M'; path[4] = 'O'; path[5] = 'D'; path[6] = 'S'; path[7] = '\\';
    plg_strcpy_lim(path + 8, name, sizeof(path) - 8u);

    uint32_t drv = 0u, fd = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    if (s5_fw_fs_parse_path(path, &drv, &rel, &flag) != 0u ||
        s5_fw_fs_open(drv, &fd, rel, S5_FS_MODE_READ) != 0u) {
        return -1;
    }

    S5PluginHeader hdr;
    if (plg_fs_read_exact(fd, (uint8_t *)&hdr, (uint32_t)sizeof(hdr)) != sizeof(hdr)) {
        s5_fw_fs_close(fd, 0u);
        rec->status = S5_PLG_ERR_HDR;
        return -1;
    }

    if (hdr.magic != S5_PLUGIN_HDR_MAGIC ||
        hdr.abi_major != S5_PLUGIN_ABI_MAJOR ||
        hdr.payload_size == 0u ||
        (hdr.payload_size & 3u) != 0u ||
        hdr.entry_off >= hdr.payload_size ||
        !(hdr.entry_off & 1u) ||
        hdr.reloc_count > 4096u) {
        s5_fw_fs_close(fd, 0u);
        rec->status = S5_PLG_ERR_HDR;
        return -1;
    }

    if (hdr.payload_size > S5_PLUGIN_ARENA_TOTAL_SIZE ||
        hdr.bss_size > S5_PLUGIN_ARENA_TOTAL_SIZE - hdr.payload_size) {
        s5_fw_fs_close(fd, 0u);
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
        s5_fw_fs_close(fd, 0u);
        rec->status = S5_PLG_ERR_OOM;
        return -1;
    }

    uint8_t *dst = (uint8_t *)(uintptr_t)load_base;
    /* Coalesce [payload || relocs] into a single sequential direct-DMA read into 128B-aligned arena */
    uint32_t body_bytes = hdr.payload_size + reloc_bytes;
    if (plg_fs_read_exact(fd, dst, body_bytes) != body_bytes) {
        s5_fw_fs_close(fd, 0u);
        plg_arena_free(load_base, alloc_size, seg_idx);
        rec->status = S5_PLG_ERR_HDR;
        return -1;
    }
    s5_fw_fs_close(fd, 0u);

    uint32_t *relocs = (uint32_t *)(uintptr_t)(load_base + hdr.payload_size);
    /* Verify IEEE CRC32 over [payload || relocs] BEFORE mutating words! */
    uint32_t crc = ~plg_crc32_update(0xFFFFFFFFu, dst, body_bytes);
    if (crc != hdr.crc32) {
        plg_arena_free(load_base, alloc_size, seg_idx);
        rec->status = S5_PLG_ERR_CRC;
        return -1;
    }

    /* Validate & apply R_ARM_ABS32 relocations (all offsets must be 4B-aligned within payload) */
    for (uint32_t i = 0u; i < hdr.reloc_count; ++i) {
        uint32_t r_off = relocs[i];
        if ((r_off & 3u) != 0u || r_off + 4u > hdr.payload_size) {
            plg_arena_free(load_base, alloc_size, seg_idx);
            rec->status = S5_PLG_ERR_RELOC;
            return -1;
        }
        uint32_t *word = (uint32_t *)(uintptr_t)(load_base + r_off);
        *word += load_base;
    }

    /* Zero .bss (also wipes the temporary reloc table!) */
    uint32_t clear_tail = (hdr.bss_size > reloc_bytes) ? hdr.bss_size : reloc_bytes;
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
    s5_dmb_sy();
    s_slot_meta[slot_idx].active     = 1u;
    s5_dmb_sy();
    plg_init_ctx(&s_slot_meta[slot_idx].ctx, (int32_t)slot_idx, rec->name);

    s5_plugin_entry_fn entry_fn = (s5_plugin_entry_fn)(uintptr_t)(load_base + hdr.entry_off);
    const S5PluginDesc *desc = entry_fn();
    int rc = -1;
    uint32_t ms_init = 0u;
    if (plg_validate_desc(desc, load_base, hdr.payload_size)) {
        s_slot_meta[slot_idx].desc = desc;
        plg_set_all_owners((int32_t)slot_idx, name);
        uint32_t t_init0 = s5_sys_tick_ms();
        rc = desc->on_register(&s_slot_meta[slot_idx].ctx);
        ms_init = s5_sys_tick_ms() - t_init0;
        plg_set_all_owners(-1, 0);
    }
    rec->init_rc = rc;
    {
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
    }
    if (rc != 0) {
        uint32_t removed_hooks = 0u;
        plg_release_all_owners((int32_t)slot_idx, &removed_hooks);
        if (removed_hooks > 0u)
            s5_yield_ms(40u);
        (void)s5_heap_free_owner((int32_t)slot_idx);
        s_slot_meta[slot_idx].active     = 0u;
        s_slot_meta[slot_idx].desc       = 0;
        s5_dmb_sy();
        __builtin_memset((void *)(uintptr_t)load_base, 0, alloc_size);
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

int s5_plugin_mgr_load_list(void) {
    s5_mutex_lock(&s_plg_lock);

    static const char *const LIST_PATHS[2] = { "A:\\MODS\\LIST.TXT", "B:\\MODS\\LIST.TXT" };
    uint32_t list_fd = 0u;
    int found_drv = -1;

    uint32_t t_list0 = s5_sys_tick_ms();
    for (int d = 0; d < 2; ++d) {
        if (s5_file_open(LIST_PATHS[d], S5_FOPEN_READ, &list_fd) == S5_OK) {
            found_drv = d;
            break;
        }
    }

    /* STRICT EXPLICIT-ONLY: No LIST.TXT -> load 0 plugins & prune all non-system mod data!
     * (Also preserves lazy s5_heap NONE state when no LIST.TXT is present.) */
    if (found_drv < 0) {
        g_plugin_ledger.list_found = 0u;
        (void)s5_kv_prune_disabled(0, 0u);
        s5_mutex_unlock(&s_plg_lock);
        return 0;
    }

    /* Stream LIST.TXT through a tiny 256 B stack buffer (0 B .bss, 0 B s5_heap, unlimited file size!) */
    g_plugin_ledger.list_found = 1u;
    g_plugin_ledger.list_drive = (uint8_t)found_drv;

    const char *enabled_ptrs[S5_PLUGIN_MAX_COUNT];
    char line[S5_PLUGIN_NAME_MAX + 4u];
    uint32_t line_len = 0u;
    int line_overflow = 0;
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
                if (!line_overflow && line_len > 0u &&
                    g_plugin_ledger.listed_count < S5_PLUGIN_MAX_COUNT) {
                    uint32_t ls = 0u, le = line_len;
                    while (ls < le && (line[ls] == ' ' || line[ls] == '\t')) ls++;
                    while (le > ls && (line[le - 1u] == ' ' || line[le - 1u] == '\t')) le--;
                    uint32_t nlen = le - ls;
                    if (nlen > 0u && nlen < S5_PLUGIN_NAME_MAX && line[ls] != '#') {
                        char fname[S5_PLUGIN_NAME_MAX];
                        int bad = 0;
                        for (uint32_t k = 0u; k < nlen; ++k) {
                            char c = line[ls + k];
                            if (c == '/' || c == '\\' || c == ':') bad = 1;
                            if (c == '.' && k + 1u < nlen && line[ls + k + 1u] == '.') bad = 1;
                            fname[k] = c;
                        }
                        fname[nlen] = '\0';
                        if (!bad && plg_strlen(fname) > 0u) {
                            int dup = 0;
                            for (uint32_t k = 0u; k < g_plugin_ledger.listed_count; ++k) {
                                if (plg_streq_ci(g_plugin_ledger.records[k].name, fname)) { dup = 1; break; }
                            }
                            if (!dup) {
                                uint8_t idx = g_plugin_ledger.listed_count++;
                                plg_strcpy_lim(g_plugin_ledger.records[idx].name, fname, S5_PLUGIN_NAME_MAX);
                                enabled_ptrs[idx] = g_plugin_ledger.records[idx].name;
                            }
                        }
                    }
                }
                line_len = 0u;
                line_overflow = 0;
            } else if (i < got) {
                if (line_len < sizeof(line) - 1u)
                    line[line_len++] = (char)chunk[i];
                else
                    line_overflow = 1;
            }
        }
        if (got == 0u)
            break;
    }
    s5_file_stream_close(list_fd);
    uint32_t ms_list_rd = s5_sys_tick_ms() - t_list0;

    /* Strategy A: Immediately delete all saved user data for mods NOT listed in LIST.TXT
     * (and atomically scrub both A/B slots on SD) BEFORE plugins run on_register()! */
    uint32_t t_pr0 = s5_sys_tick_ms();
    (void)s5_kv_prune_disabled(enabled_ptrs, g_plugin_ledger.listed_count);
    uint32_t ms_prune = s5_sys_tick_ms() - t_pr0;
    {
        char ll[72];
        uint32_t p = 0u;
        s5_fmt_str(ll, &p, sizeof(ll), "[prof] list rd=");
        s5_fmt_u32(ll, &p, sizeof(ll), ms_list_rd);
        s5_fmt_str(ll, &p, sizeof(ll), " prune=");
        s5_fmt_u32(ll, &p, sizeof(ll), ms_prune);
        s5_fmt_str(ll, &p, sizeof(ll), " n=");
        s5_fmt_u32(ll, &p, sizeof(ll), g_plugin_ledger.listed_count);
        s5_fmt_str(ll, &p, sizeof(ll), "\n");
        s5_log_str(ll);
    }

    /* Pass 2: Load, relocate, verify, and initialize each listed plugin in exact LIST.TXT order */
    plg_reset_arenas();
    for (uint8_t idx = 0u; idx < g_plugin_ledger.listed_count; ++idx) {
        (void)plg_load_one((uint8_t)found_drv, idx, g_plugin_ledger.records[idx].name,
                           &g_plugin_ledger.records[idx]);
    }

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
    return -1;
}

const char *s5_plugin_find_name_by_pc(uintptr_t pc) {
    int32_t slot = s5_plugin_find_owner_by_pc(pc);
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
    for (int32_t i = (int32_t)S5_PLUGIN_MAX_COUNT - 1; i >= 0; --i) {
        S5PluginSlotMeta *m = &s_slot_meta[i];
        if (m->active && m->desc && m->desc->on_deinit) {
            const S5PluginDesc *d = m->desc;
            m->desc = 0;
            d->on_deinit(&m->ctx, reason);
        }
    }
}

static int plg_unload_slot_internal(uint32_t slot, int keep_mem_reservation) {
    if (slot >= S5_PLUGIN_MAX_COUNT) return S5_ERR_INVAL;
    S5PluginSlotMeta *m = &s_slot_meta[slot];
    S5PluginRecord *rec = &g_plugin_ledger.records[slot];

    if (m->active) {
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

            /* 2. Wait for any in-flight UI render pass, UI callback, or s5_sched callback to finish */
            for (uint32_t wait_ms = 0u;
                 (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_sched_is_busy()) && wait_ms < 2000u;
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

        /* 3A. Final quiescence barrier: never reclaim/zero/reuse code if a UI or sched callback is still live! */
        for (uint32_t wait_ms = 0u;
             (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_sched_is_busy()) && wait_ms < 500u;
             wait_ms += 2u) {
            s5_yield_ms(2u);
        }
        if (s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_sched_is_busy()) {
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
            __builtin_memset((void *)(uintptr_t)m->load_base, 0, m->alloc_size);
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
    plg_recalc_ledger_counts();
    s5_ui_refresh_system_pages();
    s5_ui_invalidate();
    return S5_OK;
}

int s5_plugin_unload(const char *name) {
    s5_mutex_lock(&s_plg_lock);
    int slot = plg_find_slot_by_name(name);
    int rc = (slot < 0) ? S5_ERR_INVAL : plg_unload_slot_internal((uint32_t)slot, 0);
    s5_mutex_unlock(&s_plg_lock);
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

    /* Step 1: Parse & verify entire S5P3 header + CRC32 BEFORE unloading any live plugin! */
    S5PluginHeader hdr;
    __builtin_memcpy(&hdr, s5p_buf, sizeof(hdr));
    if (hdr.magic != S5_PLUGIN_HDR_MAGIC ||
        hdr.abi_major != S5_PLUGIN_ABI_MAJOR ||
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
        if ((r_off & 3u) != 0u || r_off + 4u > hdr.payload_size)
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
        slot = (uint32_t)free_slot;
    }

    /* Step 3: Cleanly unload old instance (preserving its RAM slot ONLY after complete
     * quiescence if large enough, else returning & coalescing the old span with zero leak!) */
    int can_reuse = (s_slot_meta[slot].load_base != 0u &&
                     s_slot_meta[slot].alloc_size >= need_bytes &&
                     (s_slot_meta[slot].active || g_plugin_ledger.records[slot].status == S5_PLG_UNLOADED));
    if (s_slot_meta[slot].active || existing_slot >= 0) {
        int urc = plg_unload_slot_internal(slot, can_reuse);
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
            plg_recalc_ledger_counts();
            return (int)S5_PLG_ERR_OOM;
        }
    }

    /* Step 4: Copy payload, apply R_ARM_ABS32 relocs, zero .bss, sync 4-core I-Cache */
    uint8_t *dst = (uint8_t *)(uintptr_t)load_base;
    __builtin_memcpy(dst, src_payload, hdr.payload_size);
    for (uint32_t i = 0u; i < hdr.reloc_count; ++i) {
        uint32_t r_off = 0u;
        __builtin_memcpy(&r_off, src_relocs + i * 4u, 4u);
        uint32_t *word = (uint32_t *)(uintptr_t)(load_base + r_off);
        *word += load_base;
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
    s5_dmb_sy();
    s_slot_meta[slot].active     = 1u;
    s5_dmb_sy();
    plg_init_ctx(&s_slot_meta[slot].ctx, (int32_t)slot, rec->name);

    /* Step 5: Execute ABI v3 s5_plugin_entry() -> on_register() with full owner tracking */
    s5_plugin_entry_fn entry_fn = (s5_plugin_entry_fn)(uintptr_t)(load_base + hdr.entry_off);
    const S5PluginDesc *desc = entry_fn();
    int rc = -1;
    if (plg_validate_desc(desc, load_base, hdr.payload_size)) {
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
        uint32_t removed_hooks = 0u;
        plg_release_all_owners((int32_t)slot, &removed_hooks);
        if (removed_hooks > 0u)
            s5_yield_ms(40u);
        (void)s5_heap_free_owner((int32_t)slot);
        s_slot_meta[slot].active     = 0u;
        s_slot_meta[slot].desc       = 0;
        s5_dmb_sy();
        __builtin_memset((void *)(uintptr_t)load_base, 0, alloc_size);
        s5_icache_sync_smp(load_base, alloc_size);
        plg_arena_free(load_base, alloc_size, seg_idx);
        s_slot_meta[slot].load_base  = 0u;
        s_slot_meta[slot].alloc_size = 0u;
        rec->status = S5_PLG_ERR_INIT;
        plg_recalc_ledger_counts();
        s5_ui_refresh_system_pages();
        return (int)S5_PLG_ERR_INIT;
    }

    rec->status = S5_PLG_OK;
    plg_recalc_ledger_counts();
    /* Replay persisted KV UI settings & key bindings, then fire on_config_ready() */
    (void)s5_ui_cfg_load_owner((int32_t)slot);
    if (s_slot_meta[slot].desc && s_slot_meta[slot].desc->on_config_ready) {
        plg_set_all_owners((int32_t)slot, rec->name);
        s_slot_meta[slot].desc->on_config_ready(&s_slot_meta[slot].ctx);
        plg_set_all_owners(-1, 0);
    }
    s5_ui_refresh_system_pages();
    s5_ui_invalidate();
    return (int)S5_PLG_OK;
}

int s5_plugin_hot_load(const char *name, const uint8_t *s5p_buf, uint32_t s5p_len,
                       uint32_t *out_slot, uint32_t *out_load_base, int32_t *out_init_rc) {
    s5_mutex_lock(&s_plg_lock);
    int rc = plg_hot_load_locked(name, s5p_buf, s5p_len, out_slot, out_load_base, out_init_rc);
    s5_mutex_unlock(&s_plg_lock);
    return rc;
}
