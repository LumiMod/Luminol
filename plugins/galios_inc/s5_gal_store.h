#ifndef S5_GAL_STORE_H
#define S5_GAL_STORE_H

/* ============================================================================
 * s5_gal_store.h — Dual-Slot DCIM Catalog + DRAM LRU Thumb & EXIF Cache
 *
 * Features:
 *   - Scans A:\DCIM\* (SD1) and B:\DCIM\* (SD2) into s5_heap (up to 4,096 items
 *     per slot), merges RAW+JPG pairs, sorts chronologically ascending (newest
 *     at tail, matching natural camera order).
 *   - Globally unique obj_id: SD1 = 1..4096, SD2 = 100001..104096.
 *   - Lazily allocated DRAM LRU Thumbnail Cache (up to 96 x 24 KiB in s5_heap)
 *     so repeated grid scrolls & batch bursts hit RAM in < 0.1 ms (0 SD I/O).
 *   - Lazily allocated DRAM LRU EXIF+GPS Cache (256 entries in s5_heap) storing
 *     parsed exposure params, lens, GPS coordinates, and RW2 JpgFromRaw offsets.
 *   - Zero allocations & zero SD I/O until explicitly enabled.
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "s5_gal_proto.h"
#include "s5_gal_exif.h"

#define GAL_STORE_HEAP_CAP       4096u
#define GAL_STORE_FALLBACK_CAP   32u
#define GAL_STORE_SD2_ID_BASE    100000u
#define GAL_STORE_MAX_DIRS       64u

#define GAL_THUMB_SLOT_MAX       24576u /* 24 KiB max cached EXIF thumbnail */
#define GAL_THUMB_CACHE_SLOTS    96u    /* 96 x 24 KiB = 2.25 MiB in s5_heap */
#define GAL_THUMB_CACHE_FALLBACK 32u    /* Fallback 768 KiB if heap is tight */
#define GAL_META_CACHE_SLOTS     256u
#define GAL_IO_SCRATCH_SZ        (128u * 1024u)

typedef struct {
    uint32_t obj_id;
    uint32_t jpg_size;
    uint32_t raw_size;
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
    uint8_t  slot_idx;     /* 0=SD1(A:), 1=SD2(B:) */
    uint8_t  media_type;   /* GAL_MEDIA_* */
    uint8_t  has_jpg;
    uint8_t  has_raw;
    uint8_t  dir_idx;      /* Index into dirs[], or 0xFF for X:\DCIM root */
    uint8_t  flags;        /* GAL_ITEM_F_* */
    uint8_t  pad[3];
    char     base[16];     /* Stem e.g. "P1000001" */
} GalItem; /* 48 B */

typedef struct {
    GalItem *items;
    uint32_t item_cap;
    uint32_t item_count;
    uint32_t dir_count;
    uint32_t last_scan_ms;
    uint8_t  scanned;
    uint8_t  on_heap;
    uint8_t  pad[2];
    char     dirs[GAL_STORE_MAX_DIRS][16];
} GalSlotCache;

typedef struct {
    uint32_t obj_id;
    uint32_t len;
    uint32_t lru_seq;
} GalThumbSlotHdr;

typedef struct {
    uint32_t      obj_id;
    uint32_t      lru_seq;
    S5GalExifInfo info;
} GalMetaSlot;

typedef struct {
    const S5CoreApi *api;
    GalSlotCache     slots[2];
    GalItem          fallback_items[2][GAL_STORE_FALLBACK_CAP];
    uint8_t          scan_slot;
    uint8_t          scan_dir_idx;
    uint8_t          scan_in_prog;
    uint8_t          scan_cur_slot;
    uint32_t         scan_next_dir;

    /* Lazily allocated caches & I/O scratch (all in s5_heap; 0 B when OFF) */
    uint8_t         *io_scratch;       /* 128 KiB aligned scratch for EXIF/thumb read */
    uint8_t         *thumb_slab;       /* thumb_cap * GAL_THUMB_SLOT_MAX */
    GalThumbSlotHdr *thumb_hdrs;       /* thumb_cap entries */
    uint32_t         thumb_cap;
    uint32_t         thumb_lru_clock;
    uint32_t         thumb_hits;
    uint32_t         thumb_misses;

    GalMetaSlot     *meta_slots;       /* GAL_META_CACHE_SLOTS entries */
    uint32_t         meta_lru_clock;
    uint32_t         meta_hits;
    uint32_t         meta_misses;
} GalStore;

static inline char gal_st_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static inline int gal_st_streq_ci(const char *a, const char *b) {
    uint32_t i = 0u;
    while (a[i] && b[i]) {
        if (gal_st_upper(a[i]) != gal_st_upper(b[i])) return 0;
        i++;
    }
    return (a[i] == '\0' && b[i] == '\0') ? 1 : 0;
}

static inline int gal_st_strcmp_ci(const char *a, const char *b) {
    uint32_t i = 0u;
    while (a[i] && b[i]) {
        char ca = gal_st_upper(a[i]);
        char cb = gal_st_upper(b[i]);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        i++;
    }
    return (int)(unsigned char)gal_st_upper(a[i]) - (int)(unsigned char)gal_st_upper(b[i]);
}

static void gal_store_caches_alloc(GalStore *st) {
    if (!st || !st->api || !st->api->heap_alloc) return;
    if (!st->io_scratch)
        st->io_scratch = (uint8_t *)st->api->heap_alloc(GAL_IO_SCRATCH_SZ, 64u);

    if (!st->thumb_slab) {
        uint32_t cap = GAL_THUMB_CACHE_SLOTS;
        uint8_t *slab = (uint8_t *)st->api->heap_alloc(cap * GAL_THUMB_SLOT_MAX, 64u);
        if (!slab) {
            cap = GAL_THUMB_CACHE_FALLBACK;
            slab = (uint8_t *)st->api->heap_alloc(cap * GAL_THUMB_SLOT_MAX, 64u);
        }
        if (slab) {
            GalThumbSlotHdr *hdrs = (GalThumbSlotHdr *)st->api->heap_alloc(
                cap * (uint32_t)sizeof(GalThumbSlotHdr), 64u);
            if (hdrs) {
                for (uint32_t i = 0u; i < cap; ++i) {
                    hdrs[i].obj_id = 0u;
                    hdrs[i].len = 0u;
                    hdrs[i].lru_seq = 0u;
                }
                st->thumb_slab = slab;
                st->thumb_hdrs = hdrs;
                st->thumb_cap  = cap;
            } else {
                st->api->heap_free(slab);
            }
        }
    }

    if (!st->meta_slots) {
        GalMetaSlot *ms = (GalMetaSlot *)st->api->heap_alloc(
            GAL_META_CACHE_SLOTS * (uint32_t)sizeof(GalMetaSlot), 64u);
        if (ms) {
            for (uint32_t i = 0u; i < GAL_META_CACHE_SLOTS; ++i) {
                ms[i].obj_id = 0u;
                ms[i].lru_seq = 0u;
            }
            st->meta_slots = ms;
        }
    }
}

static void gal_store_invalidate_caches(GalStore *st) {
    if (!st) return;
    if (st->thumb_hdrs) {
        for (uint32_t i = 0u; i < st->thumb_cap; ++i) {
            st->thumb_hdrs[i].obj_id  = 0u;
            st->thumb_hdrs[i].len     = 0u;
            st->thumb_hdrs[i].lru_seq = 0u;
        }
    }
    if (st->meta_slots) {
        for (uint32_t i = 0u; i < GAL_META_CACHE_SLOTS; ++i) {
            st->meta_slots[i].obj_id  = 0u;
            st->meta_slots[i].lru_seq = 0u;
        }
    }
}

static void gal_store_free_ex(GalStore *st, int call_heap_free) {
    if (!st) return;
    for (uint32_t s = 0u; s < 2u; ++s) {
        GalSlotCache *sc = &st->slots[s];
        if (call_heap_free && sc->on_heap && sc->items && st->api && st->api->heap_free)
            st->api->heap_free(sc->items);
        sc->items        = 0;
        sc->item_cap     = 0u;
        sc->item_count   = 0u;
        sc->dir_count    = 0u;
        sc->last_scan_ms = 0u;
        sc->scanned      = 0u;
        sc->on_heap      = 0u;
    }
    if (call_heap_free && st->api && st->api->heap_free) {
        if (st->io_scratch) st->api->heap_free(st->io_scratch);
        if (st->thumb_slab) st->api->heap_free(st->thumb_slab);
        if (st->thumb_hdrs) st->api->heap_free(st->thumb_hdrs);
        if (st->meta_slots) st->api->heap_free(st->meta_slots);
    }
    st->io_scratch    = 0;
    st->thumb_slab    = 0;
    st->thumb_hdrs    = 0;
    st->thumb_cap     = 0u;
    st->meta_slots    = 0;
    st->scan_in_prog  = 0u;
    st->scan_next_dir = 0u;
}

static int gal_store_ensure_slot_buf(GalStore *st, uint8_t slot) {
    slot = (slot == 1u) ? 1u : 0u;
    GalSlotCache *sc = &st->slots[slot];
    if (sc->items && sc->item_cap > 0u) return 0;
    if (st->api && st->api->heap_alloc) {
        GalItem *p = (GalItem *)st->api->heap_alloc(GAL_STORE_HEAP_CAP * (uint32_t)sizeof(GalItem), 64u);
        if (p) {
            sc->items    = p;
            sc->item_cap = GAL_STORE_HEAP_CAP;
            sc->on_heap  = 1u;
            return 0;
        }
    }
    sc->items    = st->fallback_items[slot];
    sc->item_cap = GAL_STORE_FALLBACK_CAP;
    sc->on_heap  = 0u;
    return 0;
}

static void gal_store_build_path(const GalStore *st, char out[56], const GalItem *it, int want_raw) {
    uint32_t p = 0u;
    uint8_t slot = (it->slot_idx == 1u) ? 1u : 0u;
    out[p++] = (slot == 1u) ? 'B' : 'A';
    out[p++] = ':'; out[p++] = '\\';
    out[p++] = 'D'; out[p++] = 'C'; out[p++] = 'I'; out[p++] = 'M';
    out[p++] = '\\';
    if (st && it->dir_idx != 0xFFu && it->dir_idx < st->slots[slot].dir_count) {
        const char *dn = st->slots[slot].dirs[it->dir_idx];
        for (uint32_t i = 0u; dn[i] && p < 30u; ++i) out[p++] = dn[i];
        out[p++] = '\\';
    }
    for (uint32_t i = 0u; it->base[i] && p < 50u; ++i) out[p++] = it->base[i];
    out[p++] = '.';
    if (it->media_type == GAL_MEDIA_MP4) {
        out[p++] = 'M'; out[p++] = 'P'; out[p++] = '4';
    } else if (it->media_type == GAL_MEDIA_MOV) {
        out[p++] = 'M'; out[p++] = 'O'; out[p++] = 'V';
    } else if (want_raw) {
        out[p++] = 'R'; out[p++] = 'W'; out[p++] = '2';
    } else if (it->flags & GAL_ITEM_F_HSP) {
        out[p++] = 'H'; out[p++] = 'S'; out[p++] = 'P';
    } else {
        out[p++] = 'J'; out[p++] = 'P'; out[p++] = 'G';
    }
    out[p] = '\0';
}

static int gal_store_file_cb(const S5DirEntry *e, void *ctx) {
    GalStore *st = (GalStore *)ctx;
    /* Skip dirs, empty files, and >4 GiB exFAT videos that cannot be represented in 32-bit wire sizes */
    if (!e || !st || (e->attr & S5_DIR_ATTR_DIR) || e->size == 0u || e->size > 0xFFFFFFFFULL) return 1;
    GalSlotCache *sc = &st->slots[st->scan_slot];
    if (!sc->items) return 0;

    uint32_t n = 0u;
    while (e->name[n]) n++;
    if (n < 5u || e->name[n - 4u] != '.') return 1;
    char c1 = gal_st_upper(e->name[n - 3u]);
    char c2 = gal_st_upper(e->name[n - 2u]);
    char c3 = gal_st_upper(e->name[n - 1u]);
    int is_jpg = (c1 == 'J' && c2 == 'P' && c3 == 'G');
    int is_hsp = (c1 == 'H' && c2 == 'S' && c3 == 'P');
    int is_rw2 = (c1 == 'R' && c2 == 'W' && c3 == '2');
    int is_mp4 = (c1 == 'M' && c2 == 'P' && c3 == '4');
    int is_mov = (c1 == 'M' && c2 == 'O' && c3 == 'V');
    if (!is_jpg && !is_hsp && !is_rw2 && !is_mp4 && !is_mov) return 1;
    int is_still = (is_jpg || is_hsp);

    char base[16];
    uint32_t bl = n - 4u;
    if (bl > 15u) bl = 15u;
    for (uint32_t i = 0u; i < bl; ++i) base[i] = e->name[i];
    base[bl] = '\0';

    if (is_still || is_rw2) {
        for (uint32_t i = sc->item_count; i > 0u; --i) {
            GalItem *it = &sc->items[i - 1u];
            if (it->dir_idx != st->scan_dir_idx) break;
            if (it->media_type == GAL_MEDIA_MP4 || it->media_type == GAL_MEDIA_MOV) continue;
            if (gal_st_streq_ci(it->base, base)) {
                if (is_still) {
                    it->has_jpg  = 1u;
                    it->jpg_size = (uint32_t)e->size;
                    if (is_hsp) it->flags |= GAL_ITEM_F_HSP;
                }
                if (is_rw2) {
                    it->has_raw  = 1u;
                    it->raw_size = (uint32_t)e->size;
                }
                if (it->year < 2000u && e->year >= 2000u && e->year <= 2099u) {
                    it->year = e->year; it->month = (uint8_t)e->month; it->day = (uint8_t)e->day;
                    it->hour = (uint8_t)e->hour; it->minute = (uint8_t)e->minute; it->second = (uint8_t)e->second;
                }
                it->media_type = (it->has_jpg && it->has_raw) ? GAL_MEDIA_RAW_JPG
                               : (it->has_raw ? GAL_MEDIA_RAW : GAL_MEDIA_JPG);
                return 1;
            }
        }
    }
    if (sc->item_count >= sc->item_cap) return 0;

    GalItem *it = &sc->items[sc->item_count++];
    it->obj_id     = ((st->scan_slot == 1u) ? GAL_STORE_SD2_ID_BASE : 0u) + sc->item_count;
    it->slot_idx   = st->scan_slot;
    it->dir_idx    = st->scan_dir_idx;
    it->has_jpg    = (uint8_t)is_still;
    it->has_raw    = (uint8_t)is_rw2;
    it->flags      = is_hsp ? GAL_ITEM_F_HSP : 0u;
    it->pad[0] = it->pad[1] = it->pad[2] = 0u;
    it->jpg_size   = (is_still || is_mp4 || is_mov) ? (uint32_t)e->size : 0u;
    it->raw_size   = is_rw2 ? (uint32_t)e->size : 0u;
    it->media_type = is_mp4 ? GAL_MEDIA_MP4
                   : is_mov ? GAL_MEDIA_MOV
                   : is_rw2 ? GAL_MEDIA_RAW
                            : GAL_MEDIA_JPG;
    it->year   = e->year;
    it->month  = (uint8_t)e->month;
    it->day    = (uint8_t)e->day;
    it->hour   = (uint8_t)e->hour;
    it->minute = (uint8_t)e->minute;
    it->second = (uint8_t)e->second;
    for (uint32_t i = 0u; i < 16u; ++i) it->base[i] = (i <= bl) ? base[i] : '\0';
    return 1;
}

static int gal_store_dcim_dir_cb(const S5DirEntry *e, void *ctx) {
    GalStore *st = (GalStore *)ctx;
    if (!e || !st || e->name[0] == '.') return 1;
    GalSlotCache *sc = &st->slots[st->scan_slot];
    if (e->attr & S5_DIR_ATTR_DIR) {
        if (sc->dir_count >= GAL_STORE_MAX_DIRS) return 1;
        uint32_t i = 0u;
        while (e->name[i] && i < 15u) { sc->dirs[sc->dir_count][i] = e->name[i]; i++; }
        sc->dirs[sc->dir_count][i] = '\0';
        sc->dir_count++;
        return 1;
    }
    st->scan_dir_idx = 0xFFu;
    (void)gal_store_file_cb(e, st);
    return 1;
}

static inline uint32_t gal_item_date_key(const GalItem *it) {
    return ((uint32_t)it->year << 9) | ((uint32_t)it->month << 5) | (uint32_t)it->day;
}

static inline uint32_t gal_item_time_key(const GalItem *it) {
    return ((uint32_t)it->hour << 12) | ((uint32_t)it->minute << 6) | (uint32_t)it->second;
}

static int gal_item_cmp_desc(const GalItem *a, const GalItem *b) {
    /* Sort newest FIRST so index 0 is the most recent shot! */
    uint32_t da = gal_item_date_key(a), db = gal_item_date_key(b);
    if (da != db) return (da > db) ? -1 : 1;
    uint32_t ta = gal_item_time_key(a), tb = gal_item_time_key(b);
    if (ta != tb) return (ta > tb) ? -1 : 1;
    if (a->dir_idx != b->dir_idx) return (a->dir_idx > b->dir_idx) ? -1 : 1;
    return gal_st_strcmp_ci(b->base, a->base);
}

static void gal_store_sort_slot(GalSlotCache *sc, uint8_t slot) {
    uint32_t id_base = (slot == 1u) ? GAL_STORE_SD2_ID_BASE : 0u;
    if (!sc || !sc->items) return;
    uint32_t n = sc->item_count;
    static const uint16_t k_gaps[8] = { 701u, 301u, 132u, 57u, 23u, 10u, 4u, 1u };
    for (uint32_t gi = 0u; gi < 8u; ++gi) {
        uint32_t gap = k_gaps[gi];
        if (gap >= n) continue;
        for (uint32_t i = gap; i < n; ++i) {
            GalItem tmp = sc->items[i];
            uint32_t j = i;
            while (j >= gap && gal_item_cmp_desc(&sc->items[j - gap], &tmp) > 0) {
                sc->items[j] = sc->items[j - gap];
                j -= gap;
            }
            sc->items[j] = tmp;
        }
    }
    for (uint32_t i = 0u; i < n; ++i)
        sc->items[i].obj_id = id_base + i + 1u;
}

/* Begin a sliced DCIM scan for `slot` (0=SD1, 1=SD2).
 * Returns 1 if incremental directory steps remain (call gal_store_scan_step), 0 if already done. */
static int gal_store_scan_begin(GalStore *st, uint8_t slot, int force) {
    if (!st || !st->api || !st->api->dir_list) return 0;
    slot = (slot == 1u) ? 1u : 0u;
    GalSlotCache *sc = &st->slots[slot];
    if (!force && sc->scanned && sc->items) return 0;
    if (gal_store_ensure_slot_buf(st, slot) != 0) return 0;

    if (force) gal_store_invalidate_caches(st);
    sc->item_count    = 0u;
    sc->dir_count     = 0u;
    sc->scanned       = 0u;
    st->scan_slot     = slot;
    st->scan_cur_slot = slot;
    st->scan_next_dir = 0u;
    st->scan_in_prog  = 1u;

    char root[12];
    root[0] = (slot == 1u) ? 'B' : 'A';
    root[1] = ':'; root[2] = '\\';
    root[3] = 'D'; root[4] = 'C'; root[5] = 'I'; root[6] = 'M';
    root[7] = '\0';

    (void)st->api->dir_list(root, gal_store_dcim_dir_cb, st);

    /* Sort subdirectories ascending */
    for (uint32_t i = 1u; i < sc->dir_count; ++i) {
        char key[16];
        for (uint32_t k = 0u; k < 16u; ++k) key[k] = sc->dirs[i][k];
        uint32_t j = i;
        while (j > 0u && gal_st_strcmp_ci(sc->dirs[j - 1u], key) > 0) {
            for (uint32_t k = 0u; k < 16u; ++k) sc->dirs[j][k] = sc->dirs[j - 1u][k];
            j--;
        }
        for (uint32_t k = 0u; k < 16u; ++k) sc->dirs[j][k] = key[k];
    }

    if (sc->dir_count == 0u || sc->item_count >= sc->item_cap) {
        gal_store_sort_slot(sc, slot);
        sc->scanned      = 1u;
        sc->last_scan_ms = (st->api && st->api->tick_ms) ? st->api->tick_ms() : 1u;
        st->scan_in_prog = 0u;
        return 0;
    }
    return 1;
}

/* Execute ONE subdirectory step of an in-progress DCIM scan (keeps s5_sched <= 4 ms budget).
 * Returns 1 while more subdirs remain, 0 once the slot scan is sorted and complete. */
static int gal_store_scan_step(GalStore *st) {
    if (!st || !st->scan_in_prog || !st->api || !st->api->dir_list) return 0;
    uint8_t slot = st->scan_cur_slot;
    GalSlotCache *sc = &st->slots[slot];
    if (!sc->items) {
        st->scan_in_prog = 0u;
        return 0;
    }

    if (st->scan_next_dir < sc->dir_count && sc->item_count < sc->item_cap) {
        uint32_t d = st->scan_next_dir++;
        st->scan_slot    = slot;
        st->scan_dir_idx = (uint8_t)d;
        char sub[32];
        uint32_t p = 0u;
        sub[p++] = (slot == 1u) ? 'B' : 'A';
        sub[p++] = ':'; sub[p++] = '\\';
        sub[p++] = 'D'; sub[p++] = 'C'; sub[p++] = 'I'; sub[p++] = 'M';
        sub[p++] = '\\';
        for (uint32_t k = 0u; sc->dirs[d][k] && p + 1u < sizeof(sub); ++k) sub[p++] = sc->dirs[d][k];
        sub[p] = '\0';
        (void)st->api->dir_list(sub, gal_store_file_cb, st);
    }

    if (st->scan_next_dir < sc->dir_count && sc->item_count < sc->item_cap)
        return 1;

    gal_store_sort_slot(sc, slot);
    sc->scanned      = 1u;
    sc->last_scan_ms = (st->api && st->api->tick_ms) ? st->api->tick_ms() : 1u;
    st->scan_in_prog = 0u;
    return 0;
}

static void gal_store_scan_slot(GalStore *st, uint8_t slot, int force) {
    if (gal_store_scan_begin(st, slot, force)) {
        while (gal_store_scan_step(st)) {}
    }
}

static GalItem *gal_store_find(GalStore *st, uint32_t obj_id) {
    if (!st || obj_id == 0u) return 0;
    uint8_t slot = (obj_id > GAL_STORE_SD2_ID_BASE) ? 1u : 0u;
    uint32_t local = (slot == 1u) ? (obj_id - GAL_STORE_SD2_ID_BASE) : obj_id;
    GalSlotCache *sc = &st->slots[slot];
    if (!sc->scanned || !sc->items) gal_store_scan_slot(st, slot, 0);
    if (!sc->items || local == 0u || local > sc->item_count) return 0;
    return &sc->items[local - 1u];
}

static void gal_store_encode_item(const GalStore *st, uint8_t dst[GAL_LIST_ENTRY_WIRE_SZ], const GalItem *it) {
    for (uint32_t i = 0u; i < GAL_LIST_ENTRY_WIRE_SZ; ++i) dst[i] = 0u;
    gal_wr_u32le(dst + 0u,  it->obj_id);
    gal_wr_u32le(dst + 4u,  it->jpg_size);
    gal_wr_u32le(dst + 8u,  it->raw_size);
    gal_wr_u16le(dst + 12u, it->year);
    dst[14] = it->month;
    dst[15] = it->day;
    dst[16] = it->hour;
    dst[17] = it->minute;
    dst[18] = it->second;
    dst[19] = it->slot_idx;
    dst[20] = it->media_type;
    dst[21] = it->flags;
    /* +22..23 reserved */
    for (uint32_t i = 0u; i < 16u && it->base[i]; ++i) dst[24u + i] = (uint8_t)it->base[i];
    if (st && it->dir_idx != 0xFFu && it->dir_idx < st->slots[it->slot_idx & 1u].dir_count) {
        const char *dn = st->slots[it->slot_idx & 1u].dirs[it->dir_idx];
        for (uint32_t i = 0u; i < 8u && dn[i]; ++i) dst[40u + i] = (uint8_t)dn[i];
    }
}

/* Measure a complete JPEG stream (handling nested APP1 thumbnails safely) */
static uint32_t gal_store_measure_jpeg(const uint8_t *buf, uint32_t n) {
    if (!buf || n < 64u || buf[0] != 0xFFu || buf[1] != 0xD8u) return 0u;
    uint32_t pos = 2u;
    while (pos + 2u <= n) {
        if (buf[pos] != 0xFFu) return 0u;
        while (pos + 1u < n && buf[pos + 1u] == 0xFFu) pos++;
        if (pos + 2u > n) return 0u;
        uint8_t mk = buf[pos + 1u];
        if (mk == 0xD9u) return pos + 2u;
        if (mk == 0xDAu) {
            if (pos + 4u > n) return 0u;
            uint32_t sl = ((uint32_t)buf[pos + 2u] << 8) | buf[pos + 3u];
            if (sl < 2u || sl > n - pos - 2u) return 0u;
            pos += 2u + sl;
            while (pos + 1u < n) {
                if (buf[pos] == 0xFFu) {
                    uint8_t nx = buf[pos + 1u];
                    if (nx == 0xD9u) return pos + 2u;
                    if (nx == 0x00u || (nx >= 0xD0u && nx <= 0xD7u)) { pos += 2u; continue; }
                }
                pos++;
            }
            return 0u;
        }
        if (mk == 0x01u || (mk >= 0xD0u && mk <= 0xD8u)) { pos += 2u; continue; }
        if (pos + 4u > n) return 0u;
        uint32_t seglen = ((uint32_t)buf[pos + 2u] << 8) | buf[pos + 3u];
        if (seglen < 2u || seglen > n - pos - 2u) return 0u;
        pos += 2u + seglen;
    }
    return 0u;
}

static void gal_store_cache_put_thumb(GalStore *st, uint32_t obj_id, const uint8_t *data, uint32_t len) {
    if (!st || !st->thumb_slab || !st->thumb_hdrs || st->thumb_cap == 0u) return;
    if (len == 0u || len > GAL_THUMB_SLOT_MAX) return;
    uint32_t victim = 0u;
    uint32_t oldest = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < st->thumb_cap; ++i) {
        if (st->thumb_hdrs[i].obj_id == obj_id) { victim = i; break; }
        if (st->thumb_hdrs[i].obj_id == 0u)     { victim = i; break; }
        if (st->thumb_hdrs[i].lru_seq < oldest) { oldest = st->thumb_hdrs[i].lru_seq; victim = i; }
    }
    uint8_t *dst = st->thumb_slab + victim * GAL_THUMB_SLOT_MAX;
    for (uint32_t i = 0u; i < len; ++i) dst[i] = data[i];
    st->thumb_hdrs[victim].obj_id  = obj_id;
    st->thumb_hdrs[victim].len     = len;
    st->thumb_hdrs[victim].lru_seq = ++st->thumb_lru_clock;
}

static uint32_t gal_store_cache_get_thumb(GalStore *st, uint32_t obj_id, uint8_t *dst, uint32_t cap) {
    if (!st || !st->thumb_slab || !st->thumb_hdrs || st->thumb_cap == 0u) return 0u;
    for (uint32_t i = 0u; i < st->thumb_cap; ++i) {
        if (st->thumb_hdrs[i].obj_id == obj_id && st->thumb_hdrs[i].len > 0u) {
            uint32_t len = st->thumb_hdrs[i].len;
            if (len > cap) return 0u;
            const uint8_t *src = st->thumb_slab + i * GAL_THUMB_SLOT_MAX;
            for (uint32_t k = 0u; k < len; ++k) dst[k] = src[k];
            st->thumb_hdrs[i].lru_seq = ++st->thumb_lru_clock;
            st->thumb_hits++;
            return len;
        }
    }
    st->thumb_misses++;
    return 0u;
}

static void gal_store_cache_put_meta(GalStore *st, const S5GalExifInfo *info) {
    if (!st || !st->meta_slots || !info || info->obj_id == 0u) return;
    uint32_t victim = 0u;
    uint32_t oldest = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < GAL_META_CACHE_SLOTS; ++i) {
        if (st->meta_slots[i].obj_id == info->obj_id) { victim = i; break; }
        if (st->meta_slots[i].obj_id == 0u)           { victim = i; break; }
        if (st->meta_slots[i].lru_seq < oldest)       { oldest = st->meta_slots[i].lru_seq; victim = i; }
    }
    st->meta_slots[victim].obj_id  = info->obj_id;
    st->meta_slots[victim].lru_seq = ++st->meta_lru_clock;
    st->meta_slots[victim].info    = *info;
}

static int gal_store_cache_get_meta(GalStore *st, uint32_t obj_id, S5GalExifInfo *out) {
    if (!st || !st->meta_slots || !out || obj_id == 0u) return 0;
    for (uint32_t i = 0u; i < GAL_META_CACHE_SLOTS; ++i) {
        if (st->meta_slots[i].obj_id == obj_id) {
            st->meta_slots[i].lru_seq = ++st->meta_lru_clock;
            *out = st->meta_slots[i].info;
            st->meta_hits++;
            return 1;
        }
    }
    st->meta_misses++;
    return 0;
}

static inline uint32_t gal_rd_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

/* Single-pass extraction of EXIF + GPS + RW2 preview offset + optional thumbnail!
 * Reading once populates BOTH the metadata cache and thumbnail cache for zero redundant SD reads. */
static uint32_t gal_store_probe_and_thumb_ex(GalStore *st, uint32_t obj_id,
                                             S5GalExifInfo *out_meta,
                                             uint8_t *out_thumb, uint32_t thumb_cap,
                                             int check_thumb_cache) {
    if (!st || !st->api || !st->api->file_open) return 0u;
    GalItem *it = gal_store_find(st, obj_id);
    if (!it) return 0u;

    /* Fast path: check caches first */
    if (!out_thumb && out_meta) {
        if (gal_store_cache_get_meta(st, obj_id, out_meta)) return 1u;
    }
    if (check_thumb_cache && out_thumb && !out_meta) {
        uint32_t hit = gal_store_cache_get_thumb(st, obj_id, out_thumb, thumb_cap);
        if (hit > 0u) return hit;
    }

    uint8_t *scratch = st->io_scratch;
    uint32_t scap = GAL_IO_SCRATCH_SZ;
    if (!scratch) return 0u;

    S5GalExifInfo meta;
    uint8_t *mp = (uint8_t *)&meta;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(meta); ++i) mp[i] = 0u;
    meta.obj_id = obj_id;
    meta.orientation = 1u;

    int is_vid   = (it->media_type == GAL_MEDIA_MP4 || it->media_type == GAL_MEDIA_MOV);
    int open_raw = (!is_vid && !it->has_jpg && it->has_raw) ? 1 : 0;

    char path[56];
    gal_store_build_path(st, path, it, open_raw);
    uint32_t fd = 0u;
    if (st->api->file_open(path, S5_FOPEN_READ, &fd) != 0) return 0u;

    uint32_t thumb_len_out = 0u;

    if (is_vid) {
        /* Video (.MP4/.MOV): walk top-level boxes to locate moov -> udta/PANA JPEG */
        uint32_t moov_off = 0u, moov_sz = 0u;
        uint64_t fpos = 0u;
        uint32_t fsize = it->jpg_size;
        for (uint32_t bi = 0u; bi < 16u && fpos + 8u <= (uint64_t)fsize; ++bi) {
            if (bi > 0u) {
                if (!st->api->file_seek || fpos > 0x7FFFFFFFu) break;
                if (st->api->file_seek(fd, (int32_t)fpos, S5_SEEK_SET) != 0) break;
            }
            uint8_t bh[16];
            int32_t hn = (int32_t)st->api->file_read(fd, bh, sizeof(bh));
            if (hn < 8) break;
            uint32_t sz32 = gal_rd_u32be(bh);
            uint64_t bsz = (uint64_t)sz32;
            if (sz32 == 1u && hn >= 16)
                bsz = ((uint64_t)gal_rd_u32be(bh + 8u) << 32) | (uint64_t)gal_rd_u32be(bh + 12u);
            else if (sz32 == 0u)
                bsz = (uint64_t)fsize - fpos;
            if (bsz < 8u) break;
            if (bh[4] == 'm' && bh[5] == 'o' && bh[6] == 'o' && bh[7] == 'v') {
                moov_off = (uint32_t)fpos;
                moov_sz  = (bsz > 0x7FFFFFFFu) ? 0x7FFFFFFFu : (uint32_t)bsz;
                break;
            }
            if (bsz > (uint64_t)fsize - fpos) break;
            fpos += bsz;
        }
        uint32_t rcap = (moov_sz > 0u && moov_sz < scap) ? moov_sz : scap;
        uint32_t seek_off = (moov_sz > 0u && moov_sz <= 0xFFFFFFFFu - moov_off && moov_sz >= rcap)
                          ? (moov_off + (moov_sz - rcap)) : 0u;
        if (seek_off < 0x80000000u &&
            (!st->api->file_seek || st->api->file_seek(fd, (int32_t)seek_off, S5_SEEK_SET) == 0)) {
            uint32_t nr = st->api->file_read(fd, scratch, rcap);
            uint32_t scan_from = 0u;
            for (uint32_t i = 0u; i + 4u < nr; ++i) {
                if (scratch[i] == 'P' && scratch[i+1] == 'A' && scratch[i+2] == 'N' && scratch[i+3] == 'A') {
                    scan_from = i + 4u;
                    break;
                }
            }
            for (uint32_t i = scan_from; i + 64u < nr; ++i) {
                if (scratch[i] == 0xFFu && scratch[i+1] == 0xD8u && scratch[i+2] == 0xFFu) {
                    uint32_t toff = 0u, tlen = 0u;
                    (void)gal_ex_parse_jpeg(scratch + i, nr - i, &meta, &toff, &tlen);
                    if (toff > 0u && tlen >= 64u && toff <= nr - i && tlen <= (nr - i) - toff) {
                        gal_store_cache_put_thumb(st, obj_id, scratch + i + toff, tlen);
                        if (out_thumb && tlen <= thumb_cap) {
                            for (uint32_t k = 0u; k < tlen; ++k) out_thumb[k] = scratch[i + toff + k];
                            thumb_len_out = tlen;
                        }
                        break;
                    }
                    uint32_t jlen = gal_store_measure_jpeg(scratch + i, nr - i);
                    if (jlen >= 64u && jlen <= GAL_THUMB_SLOT_MAX) {
                        gal_store_cache_put_thumb(st, obj_id, scratch + i, jlen);
                        if (out_thumb && jlen <= thumb_cap) {
                            for (uint32_t k = 0u; k < jlen; ++k) out_thumb[k] = scratch[i + k];
                            thumb_len_out = jlen;
                        }
                        break;
                    }
                }
            }
        }
        st->api->file_close(fd);
    } else if (open_raw) {
        /* RAW-only (.RW2): parse RW2 TIFF 0x0055 header + JpgFromRaw (0x002E) preview JPEG */
        uint32_t nr = st->api->file_read(fd, scratch, scap);
        uint32_t jfr_off = 0u, jfr_len = 0u;
        uint32_t toff = 0u, tlen = 0u;
        if (nr >= 32u) {
            (void)gal_ex_parse_tiff(scratch, nr, 0u, &meta, &toff, &tlen, &jfr_off, &jfr_len);
        }
        if (jfr_off == 0u && nr >= 80u) {
            for (uint32_t i = 16u; i + 64u < nr; ++i) {
                if (scratch[i] == 0xFFu && scratch[i+1] == 0xD8u && scratch[i+2] == 0xFFu &&
                    (scratch[i+3] == 0xDBu || scratch[i+3] == 0xE0u || scratch[i+3] == 0xE1u)) {
                    jfr_off = i;
                    break;
                }
            }
        }
        if (jfr_off > 0u && jfr_off < it->raw_size) {
            if (jfr_len > it->raw_size - jfr_off) jfr_len = 0u;
            meta.preview_off = jfr_off;
            meta.preview_len = jfr_len;
            if (jfr_len >= 1024u) meta.flags |= GAL_EXIF_F_HAS_PREVIEW;

            const uint8_t *jptr = 0;
            uint32_t javail = 0u;
            uint32_t jbase  = jfr_off;
            int need_seek = (jfr_off > nr) || ((nr - jfr_off) < 65536u && nr == scap);
            if (!need_seek && jfr_off <= nr && nr - jfr_off >= 64u) {
                jptr   = scratch + jfr_off;
                javail = nr - jfr_off;
            } else if (jfr_off <= 0x7FFFFFFFu && st->api->file_seek &&
                       st->api->file_seek(fd, (int32_t)jfr_off, S5_SEEK_SET) == 0) {
                uint32_t jn = st->api->file_read(fd, scratch, scap);
                if (jn >= 64u) { jptr = scratch; javail = jn; jbase = jfr_off; }
            }
            if (jptr && javail >= 64u) {
                uint32_t jtoff = 0u, jtlen = 0u;
                (void)gal_ex_parse_jpeg(jptr, javail, &meta, &jtoff, &jtlen);
                if (jtoff > 0u && jtlen >= 64u) {
                    if (jtoff <= javail && jtlen <= javail - jtoff) {
                        if (jptr[jtoff] == 0xFFu && jptr[jtoff + 1u] == 0xD8u) {
                            gal_store_cache_put_thumb(st, obj_id, jptr + jtoff, jtlen);
                            if (out_thumb && jtlen <= thumb_cap) {
                                for (uint32_t k = 0u; k < jtlen; ++k) out_thumb[k] = jptr[jtoff + k];
                                thumb_len_out = jtlen;
                            }
                        }
                    } else if (jbase <= 0x7FFFFFFFu && jtoff <= 0x7FFFFFFFu - jbase &&
                               jtlen <= scap && st->api->file_seek &&
                               st->api->file_seek(fd, (int32_t)(jbase + jtoff), S5_SEEK_SET) == 0) {
                        uint32_t tn = st->api->file_read(fd, scratch, jtlen);
                        if (tn == jtlen && scratch[0] == 0xFFu && scratch[1] == 0xD8u) {
                            gal_store_cache_put_thumb(st, obj_id, scratch, tn);
                            if (out_thumb && tn <= thumb_cap) {
                                for (uint32_t k = 0u; k < tn; ++k) out_thumb[k] = scratch[k];
                                thumb_len_out = tn;
                            }
                        }
                    }
                }
            }
        }
        st->api->file_close(fd);
    } else {
        /* Regular .JPG / .HSP: read 64 KiB first (covers entire APP1 EXIF + GPS + IFD1 + SOF) */
        uint32_t first_cap = (scap > 65536u) ? 65536u : scap;
        uint32_t nr = st->api->file_read(fd, scratch, first_cap);
        uint32_t toff = 0u, tlen = 0u;
        if (nr >= 32u) {
            (void)gal_ex_parse_jpeg(scratch, nr, &meta, &toff, &tlen);
        }
        if (toff > 0u && tlen >= 64u) {
            if (toff <= nr && tlen <= nr - toff) {
                if (scratch[toff] == 0xFFu && scratch[toff + 1u] == 0xD8u) {
                    gal_store_cache_put_thumb(st, obj_id, scratch + toff, tlen);
                    if (out_thumb && tlen <= thumb_cap) {
                        for (uint32_t k = 0u; k < tlen; ++k) out_thumb[k] = scratch[toff + k];
                        thumb_len_out = tlen;
                    }
                }
            } else if (toff <= 0x7FFFFFFFu && tlen <= scap && st->api->file_seek &&
                       st->api->file_seek(fd, (int32_t)toff, S5_SEEK_SET) == 0) {
                uint32_t tn = st->api->file_read(fd, scratch, tlen);
                if (tn == tlen && scratch[0] == 0xFFu && scratch[1] == 0xD8u) {
                    gal_store_cache_put_thumb(st, obj_id, scratch, tn);
                    if (out_thumb && tn <= thumb_cap) {
                        for (uint32_t k = 0u; k < tn; ++k) out_thumb[k] = scratch[k];
                        thumb_len_out = tn;
                    }
                }
            }
        }
        meta.preview_off = 0u;
        meta.preview_len = it->jpg_size;
        st->api->file_close(fd);
    }

    if (meta.flags & GAL_EXIF_F_HAS_GPS)
        it->flags |= GAL_ITEM_F_HAS_GPS;
    gal_store_cache_put_meta(st, &meta);
    if (out_meta) *out_meta = meta;
    return out_thumb ? thumb_len_out : 1u;
}

static uint32_t gal_store_probe_and_thumb(GalStore *st, uint32_t obj_id,
                                          S5GalExifInfo *out_meta,
                                          uint8_t *out_thumb, uint32_t thumb_cap) {
    return gal_store_probe_and_thumb_ex(st, obj_id, out_meta, out_thumb, thumb_cap, 1);
}

#endif /* S5_GAL_STORE_H */
