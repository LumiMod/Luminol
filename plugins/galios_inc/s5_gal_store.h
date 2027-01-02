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
#include <stddef.h>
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
    uint32_t live_count;     /* O(1) non-tombstoned count */
    uint32_t dir_count;
    uint32_t last_scan_ms;
    uint8_t  scanned;
    uint8_t  on_heap;
    uint8_t  quick_sig_valid;
    uint8_t  quick_root_valid;
    uint32_t quick_dir_cnt;
    uint32_t quick_root_sig;
    uint32_t quick_dir_sigs[GAL_STORE_MAX_DIRS];
    uint8_t  quick_dir_valid[GAL_STORE_MAX_DIRS];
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
    uint32_t         scan_cur_sig;
    uint32_t         scan_cur_files;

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
    S5GalExifInfo    exif_tmp;         /* Heap-free .bss scratch avoids 388 B stack frame in probe */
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
        sc->items            = 0;
        sc->item_cap         = 0u;
        sc->item_count       = 0u;
        sc->live_count       = 0u;
        sc->dir_count        = 0u;
        sc->last_scan_ms     = 0u;
        sc->scanned          = 0u;
        sc->on_heap          = 0u;
        sc->quick_sig_valid  = 0u;
        sc->quick_root_valid = 0u;
        sc->quick_dir_cnt    = 0u;
        sc->quick_root_sig   = 0u;
        for (uint32_t d = 0u; d < GAL_STORE_MAX_DIRS; ++d) {
            sc->quick_dir_sigs[d]  = 0u;
            sc->quick_dir_valid[d] = 0u;
        }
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

static inline uint32_t gal_sig_mix_u32(uint32_t h, uint32_t v) {
    h ^= (v & 0xFFu);         h *= 16777619u;
    h ^= ((v >> 8) & 0xFFu);  h *= 16777619u;
    h ^= ((v >> 16) & 0xFFu); h *= 16777619u;
    h ^= ((v >> 24) & 0xFFu); h *= 16777619u;
    return h;
}

static inline uint32_t gal_sig_mix_entry(uint32_t sig, const S5DirEntry *e) {
    for (uint32_t i = 0u; e->name[i]; ++i) {
        sig ^= (uint8_t)gal_st_upper(e->name[i]);
        sig *= 16777619u;
    }
    sig = gal_sig_mix_u32(sig, (uint32_t)e->size);
    uint32_t dt = ((uint32_t)e->year << 16) | ((uint32_t)e->month << 8) | (uint32_t)e->day;
    uint32_t tm = ((uint32_t)e->hour << 16) | ((uint32_t)e->minute << 8) | (uint32_t)e->second;
    sig = gal_sig_mix_u32(sig, dt);
    sig = gal_sig_mix_u32(sig, tm);
    return sig;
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
    st->scan_cur_files++;
    st->scan_cur_sig = gal_sig_mix_entry(st->scan_cur_sig, e);

    char base[16];
    uint32_t bl = n - 4u;
    if (bl == 0u || bl > 15u) return 1; /* Skip exFAT >15-char stems instead of truncating/colliding */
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
                if (e->attr & S5_DIR_ATTR_RDONLY)
                    it->flags |= GAL_ITEM_F_PROTECTED;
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
    it->flags      = (uint8_t)((is_hsp ? GAL_ITEM_F_HSP : 0u) |
                               ((e->attr & S5_DIR_ATTR_RDONLY) ? GAL_ITEM_F_PROTECTED : 0u));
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

static int gal_st_is_fat83_dir(const char *s) {
    uint32_t n = 0u;
    if (!s || s[0] == '\0') return 0;
    while (s[n]) {
        char c = s[n];
        int ok = ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-');
        if (!ok || ++n > 8u) return 0;
    }
    return 1;
}

static int gal_store_dcim_dir_cb(const S5DirEntry *e, void *ctx) {
    GalStore *st = (GalStore *)ctx;
    if (!e || !st || e->name[0] == '.') return 1;
    GalSlotCache *sc = &st->slots[st->scan_slot];
    if (e->attr & S5_DIR_ATTR_DIR) {
        if (!gal_st_is_fat83_dir(e->name)) return 1; /* Matches s5_dir_list() 8-char FAT83 & wire del_dir[9] */
        st->scan_cur_sig = gal_sig_mix_u32(st->scan_cur_sig, 0xD1u);
        for (uint32_t i = 0u; e->name[i]; ++i) {
            st->scan_cur_sig ^= (uint8_t)gal_st_upper(e->name[i]);
            st->scan_cur_sig *= 16777619u;
        }
        if (sc->dir_count >= GAL_STORE_MAX_DIRS) return 1;
        uint32_t i = 0u;
        while (e->name[i] && i < 8u) { sc->dirs[sc->dir_count][i] = e->name[i]; i++; }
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
    sc->live_count = n;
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
    sc->item_count       = 0u;
    sc->live_count       = 0u;
    sc->dir_count        = 0u;
    sc->scanned          = 0u;
    sc->quick_sig_valid  = 0u;
    sc->quick_root_valid = 0u;
    for (uint32_t d = 0u; d < GAL_STORE_MAX_DIRS; ++d) {
        sc->quick_dir_sigs[d]  = 0u;
        sc->quick_dir_valid[d] = 0u;
    }
    st->scan_slot      = slot;
    st->scan_cur_slot  = slot;
    st->scan_next_dir  = 0u;
    st->scan_in_prog   = 1u;
    st->scan_cur_sig   = 2166136261u;
    st->scan_cur_files = 0u;

    char root[12];
    root[0] = (slot == 1u) ? 'B' : 'A';
    root[1] = ':'; root[2] = '\\';
    root[3] = 'D'; root[4] = 'C'; root[5] = 'I'; root[6] = 'M';
    root[7] = '\0';

    if (st->api->dir_list(root, gal_store_dcim_dir_cb, st) >= 0 && sc->item_count < sc->item_cap) {
        sc->quick_dir_cnt    = sc->dir_count;
        sc->quick_root_sig   = gal_sig_mix_u32(st->scan_cur_sig, st->scan_cur_files);
        sc->quick_root_valid = 1u;
        sc->quick_sig_valid  = 1u;
    }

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
        st->scan_slot      = slot;
        st->scan_dir_idx   = (uint8_t)d;
        st->scan_cur_sig   = 2166136261u;
        st->scan_cur_files = 0u;
        char sub[32];
        uint32_t p = 0u;
        sub[p++] = (slot == 1u) ? 'B' : 'A';
        sub[p++] = ':'; sub[p++] = '\\';
        sub[p++] = 'D'; sub[p++] = 'C'; sub[p++] = 'I'; sub[p++] = 'M';
        sub[p++] = '\\';
        for (uint32_t k = 0u; sc->dirs[d][k] && p + 1u < sizeof(sub); ++k) sub[p++] = sc->dirs[d][k];
        sub[p] = '\0';
        if (st->api->dir_list(sub, gal_store_file_cb, st) >= 0 &&
            sc->item_count < sc->item_cap &&
            d < GAL_STORE_MAX_DIRS) {
            sc->quick_dir_sigs[d]  = gal_sig_mix_u32(st->scan_cur_sig, st->scan_cur_files);
            sc->quick_dir_valid[d] = 1u;
        }
    }

    if (st->scan_next_dir < sc->dir_count && sc->item_count < sc->item_cap)
        return 1;

    gal_store_sort_slot(sc, slot);
    sc->scanned      = 1u;
    sc->last_scan_ms = (st->api && st->api->tick_ms) ? st->api->tick_ms() : 1u;
    st->scan_in_prog = 0u;
    return 0;
}

/* ============================================================================
 * Read-Only Single-Step DCIM Change Probe (1 dir_list per call, <= 4 ms budget)
 * Never mutates items[] or obj_ids! Detects changes across ALL DCF folders.
 * ============================================================================ */

typedef struct {
    uint32_t dir_cnt;
    uint32_t files;
    uint32_t sig;
} GalProbeCtx;

static int gal_sig_is_media(const char *name) {
    uint32_t n = 0u;
    while (name[n]) n++;
    if (n < 5u || name[n - 4u] != '.') return 0;
    char c1 = gal_st_upper(name[n - 3u]);
    char c2 = gal_st_upper(name[n - 2u]);
    char c3 = gal_st_upper(name[n - 1u]);
    return ((c1 == 'J' && c2 == 'P' && c3 == 'G') ||
            (c1 == 'H' && c2 == 'S' && c3 == 'P') ||
            (c1 == 'R' && c2 == 'W' && c3 == '2') ||
            (c1 == 'M' && c2 == 'P' && c3 == '4') ||
            (c1 == 'M' && c2 == 'O' && c3 == 'V')) ? 1 : 0;
}

static int gal_probe_sub_cb(const S5DirEntry *e, void *ctx) {
    GalProbeCtx *pc = (GalProbeCtx *)ctx;
    if (!e || !pc || (e->attr & S5_DIR_ATTR_DIR) || e->size == 0u || e->size > 0xFFFFFFFFULL)
        return 1;
    if (!gal_sig_is_media(e->name)) return 1;
    pc->files++;
    pc->sig = gal_sig_mix_entry(pc->sig, e);
    return 1;
}

static int gal_probe_root_cb(const S5DirEntry *e, void *ctx) {
    GalProbeCtx *pc = (GalProbeCtx *)ctx;
    if (!e || !pc || e->name[0] == '.') return 1;
    if (e->attr & S5_DIR_ATTR_DIR) {
        pc->dir_cnt++;
        pc->sig = gal_sig_mix_u32(pc->sig, 0xD1u);
        for (uint32_t i = 0u; e->name[i]; ++i) {
            pc->sig ^= (uint8_t)gal_st_upper(e->name[i]);
            pc->sig *= 16777619u;
        }
        return 1;
    }
    return gal_probe_sub_cb(e, pc);
}

/* Probe ONLY X:\DCIM root (1 dir_list call). Returns:
 *   1 = changed vs baseline, 0 = unchanged or baseline initialized, -1 = transient error (ignored). */
static int gal_store_probe_root_changed(GalStore *st, uint8_t slot) {
    if (!st || !st->api || !st->api->dir_list) return -1;
    slot = (slot == 1u) ? 1u : 0u;
    GalSlotCache *sc = &st->slots[slot];
    GalProbeCtx pc;
    pc.dir_cnt = 0u;
    pc.files   = 0u;
    pc.sig     = 2166136261u;

    char root[12];
    root[0] = (slot == 1u) ? 'B' : 'A';
    root[1] = ':'; root[2] = '\\';
    root[3] = 'D'; root[4] = 'C'; root[5] = 'I'; root[6] = 'M';
    root[7] = '\0';

    if (st->api->dir_list(root, gal_probe_root_cb, &pc) < 0)
        return -1; /* Never poison baseline on S5_ERR_BUSY / transient I/O errors */

    uint32_t combined = gal_sig_mix_u32(pc.sig, pc.files);
    if (!sc->quick_root_valid) {
        sc->quick_dir_cnt    = pc.dir_cnt;
        sc->quick_root_sig   = combined;
        sc->quick_root_valid = 1u;
        sc->quick_sig_valid  = 1u;
        return 0;
    }
    if (pc.dir_cnt != sc->quick_dir_cnt || combined != sc->quick_root_sig) {
        sc->quick_dir_cnt  = pc.dir_cnt;
        sc->quick_root_sig = combined;
        return 1;
    }
    return 0;
}

/* Probe ONLY one cached DCF subdir sc->dirs[dir_idx] (1 dir_list call). Returns:
 *   1 = changed vs baseline, 0 = unchanged or baseline initialized, -1 = transient error (ignored). */
static int gal_store_probe_dir_changed(GalStore *st, uint8_t slot, uint32_t dir_idx) {
    if (!st || !st->api || !st->api->dir_list) return -1;
    slot = (slot == 1u) ? 1u : 0u;
    GalSlotCache *sc = &st->slots[slot];
    if (dir_idx >= sc->dir_count || dir_idx >= GAL_STORE_MAX_DIRS) return 0;

    GalProbeCtx pc;
    pc.dir_cnt = 0u;
    pc.files   = 0u;
    pc.sig     = 2166136261u;

    char sub[32];
    uint32_t p = 0u;
    sub[p++] = (slot == 1u) ? 'B' : 'A';
    sub[p++] = ':'; sub[p++] = '\\';
    sub[p++] = 'D'; sub[p++] = 'C'; sub[p++] = 'I'; sub[p++] = 'M';
    sub[p++] = '\\';
    for (uint32_t i = 0u; sc->dirs[dir_idx][i] && p + 1u < sizeof(sub); ++i)
        sub[p++] = sc->dirs[dir_idx][i];
    sub[p] = '\0';

    if (st->api->dir_list(sub, gal_probe_sub_cb, &pc) < 0)
        return -1; /* Never poison baseline on S5_ERR_BUSY / transient I/O errors */

    uint32_t combined = gal_sig_mix_u32(pc.sig, pc.files);
    if (!sc->quick_dir_valid[dir_idx]) {
        sc->quick_dir_sigs[dir_idx]  = combined;
        sc->quick_dir_valid[dir_idx] = 1u;
        return 0;
    }
    if (combined != sc->quick_dir_sigs[dir_idx]) {
        sc->quick_dir_sigs[dir_idx] = combined;
        return 1;
    }
    return 0;
}

static uint32_t gal_store_live_count(const GalStore *st, uint8_t slot) {
    if (!st) return 0u;
    const GalSlotCache *sc = &st->slots[slot & 1u];
    return sc->items ? sc->live_count : 0u;
}

static void gal_store_evict_obj(GalStore *st, uint32_t obj_id) {
    if (!st || obj_id == 0u) return;
    if (st->thumb_hdrs) {
        for (uint32_t i = 0u; i < st->thumb_cap; ++i) {
            if (st->thumb_hdrs[i].obj_id == obj_id) {
                st->thumb_hdrs[i].obj_id  = 0u;
                st->thumb_hdrs[i].len     = 0u;
                st->thumb_hdrs[i].lru_seq = 0u;
            }
        }
    }
    if (st->meta_slots) {
        for (uint32_t i = 0u; i < GAL_META_CACHE_SLOTS; ++i) {
            if (st->meta_slots[i].obj_id == obj_id) {
                st->meta_slots[i].obj_id  = 0u;
                st->meta_slots[i].lru_seq = 0u;
            }
        }
    }
}

static int gal_st_is_safe_segment(const char *s, int allow_empty) {
    if (!s || s[0] == '\0') return allow_empty ? 1 : 0;
    for (uint32_t i = 0u; s[i]; ++i) {
        char c = s[i];
        if (c == '/' || c == '\\' || c == ':') return 0;
        if (c == '.' && s[i + 1u] == '.') return 0;
    }
    return 1;
}

/* Non-scanning lookup: safe to call inside <= 4 ms s5_sched deferred jobs! */
static GalItem *gal_store_find_noscan(GalStore *st, uint32_t obj_id) {
    if (!st || obj_id == 0u) return 0;
    uint8_t slot = (obj_id > GAL_STORE_SD2_ID_BASE) ? 1u : 0u;
    uint32_t local = (slot == 1u) ? (obj_id - GAL_STORE_SD2_ID_BASE) : obj_id;
    GalSlotCache *sc = &st->slots[slot];
    if (!sc->scanned || !sc->items || local == 0u || local > sc->item_count) return 0;
    GalItem *it = &sc->items[local - 1u];
    if ((it->flags & GAL_ITEM_F_DELETED) != 0u) return 0;
    return it;
}

/* Ultra-safe verified unlink:
 *   - Never triggers a synchronous full-card scan (uses gal_store_find_noscan)
 *   - Requires exact 6-field match (obj_id, slot_idx, media_type, jpg_size, raw_size, dir, stem)
 *   - Enforces delete_mask strictly for videos (requires GAL_DEL_MASK_JPG) & stills
 *   - Rejects path traversal & read-only/protected camera files (S5_DIR_ATTR_RDONLY)
 *   - Tombstones deleted item in-place so remaining obj_ids never shift mid-batch! */
static uint8_t gal_store_delete_verified(GalStore *st,
                                         uint32_t obj_id,
                                         uint8_t slot_idx,
                                         uint8_t delete_mask,
                                         uint8_t media_type,
                                         uint32_t exp_jpg_sz,
                                         uint32_t exp_raw_sz,
                                         const char exp_dir[9],
                                         const char exp_stem[17],
                                         uint8_t *out_deleted_mask,
                                         uint8_t *out_rem_media) {
    if (out_deleted_mask) *out_deleted_mask = 0u;
    if (out_rem_media)    *out_rem_media    = 0u;
    if (!st || !st->api ||
        st->api->struct_size < (uint32_t)(offsetof(S5CoreApi, file_unlink) + sizeof(st->api->file_unlink)) ||
        !st->api->file_unlink) {
        return GAL_ST_ERR_UNSUP;
    }
    if (delete_mask == 0u || (delete_mask & (uint8_t)~(GAL_DEL_MASK_JPG | GAL_DEL_MASK_RAW)) != 0u)
        return GAL_ST_ERR_INVAL;
    if (!gal_st_is_safe_segment(exp_dir, 1) || !gal_st_is_safe_segment(exp_stem, 0))
        return GAL_ST_ERR_INVAL;

    GalItem *it = gal_store_find_noscan(st, obj_id);
    if (!it) return GAL_ST_ERR_NOT_FOUND;

    const char *actual_dir = "";
    if (it->dir_idx != 0xFFu && it->dir_idx < st->slots[it->slot_idx & 1u].dir_count)
        actual_dir = st->slots[it->slot_idx & 1u].dirs[it->dir_idx];

    /* Strict 6-field identity check — refuse on ANY discrepancy */
    if (it->slot_idx != slot_idx ||
        it->media_type != media_type ||
        it->jpg_size != exp_jpg_sz ||
        it->raw_size != exp_raw_sz ||
        !gal_st_streq_ci(it->base, exp_stem) ||
        !gal_st_streq_ci(actual_dir, exp_dir)) {
        return GAL_ST_ERR_NOT_FOUND;
    }

    if ((it->flags & GAL_ITEM_F_PROTECTED) != 0u)
        return GAL_ST_ERR_PROTECTED;

    uint8_t deleted = 0u;
    uint8_t rem_media = it->media_type;
    int is_vid = (it->media_type == GAL_MEDIA_MP4 || it->media_type == GAL_MEDIA_MOV);
    char path[56];

    if (is_vid) {
        /* P1-1: Never delete a video when caller only requested GAL_DEL_MASK_RAW! */
        if ((delete_mask & GAL_DEL_MASK_JPG) == 0u)
            return GAL_ST_ERR_INVAL;
        gal_store_build_path(st, path, it, 0);
        if ((path[0] == 'A' || path[0] == 'B') && path[1] == ':' && path[2] == '\\' &&
            path[3] == 'D' && path[4] == 'C' && path[5] == 'I' && path[6] == 'M' && path[7] == '\\') {
            if (st->api->file_unlink(path) == 0) {
                deleted |= GAL_DEL_MASK_JPG;
                it->jpg_size = 0u;
                it->has_jpg  = 0u;
                it->has_raw  = 0u;
                it->flags   |= GAL_ITEM_F_DELETED;
                if (st->slots[it->slot_idx & 1u].live_count > 0u)
                    st->slots[it->slot_idx & 1u].live_count--;
                rem_media    = 0u;
            }
        }
    } else {
        /* P2-9: Distinguish missing targeted component (NOT_FOUND) from actual unlink I/O failure (IO) */
        int target_jpg = ((delete_mask & GAL_DEL_MASK_JPG) && it->has_jpg) ? 1 : 0;
        int target_raw = ((delete_mask & GAL_DEL_MASK_RAW) && it->has_raw) ? 1 : 0;
        if (!target_jpg && !target_raw)
            return GAL_ST_ERR_NOT_FOUND;

        if (target_jpg) {
            gal_store_build_path(st, path, it, 0);
            if ((path[0] == 'A' || path[0] == 'B') && path[1] == ':' && path[2] == '\\' &&
                path[3] == 'D' && path[4] == 'C' && path[5] == 'I' && path[6] == 'M' && path[7] == '\\') {
                if (st->api->file_unlink(path) == 0) {
                    deleted |= GAL_DEL_MASK_JPG;
                    it->has_jpg  = 0u;
                    it->jpg_size = 0u;
                    it->flags   &= (uint8_t)~GAL_ITEM_F_HSP;
                }
            }
        }
        if (target_raw) {
            gal_store_build_path(st, path, it, 1);
            if ((path[0] == 'A' || path[0] == 'B') && path[1] == ':' && path[2] == '\\' &&
                path[3] == 'D' && path[4] == 'C' && path[5] == 'I' && path[6] == 'M' && path[7] == '\\') {
                if (st->api->file_unlink(path) == 0) {
                    deleted |= GAL_DEL_MASK_RAW;
                    it->has_raw  = 0u;
                    it->raw_size = 0u;
                }
            }
        }
        if (!it->has_jpg && !it->has_raw) {
            it->flags |= GAL_ITEM_F_DELETED;
            if (st->slots[it->slot_idx & 1u].live_count > 0u)
                st->slots[it->slot_idx & 1u].live_count--;
            rem_media  = 0u;
        } else {
            it->media_type = it->has_raw ? GAL_MEDIA_RAW : GAL_MEDIA_JPG;
            rem_media      = it->media_type;
        }
    }

    if (deleted == 0u) return GAL_ST_ERR_IO;
    gal_store_evict_obj(st, obj_id);
    /* Invalidate baseline sig for this dir (deferred idle probe re-baselines cleanly without blocking s5_sched) */
    {
        GalSlotCache *sc = &st->slots[it->slot_idx & 1u];
        if (it->dir_idx != 0xFFu && it->dir_idx < GAL_STORE_MAX_DIRS)
            sc->quick_dir_valid[it->dir_idx] = 0u;
        else
            sc->quick_root_valid = 0u;
    }
    if (out_deleted_mask) *out_deleted_mask = deleted;
    if (out_rem_media)    *out_rem_media    = rem_media;
    return GAL_ST_OK;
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
    GalItem *it = gal_store_find_noscan(st, obj_id);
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

    S5GalExifInfo *meta_ptr = out_meta ? out_meta : &st->exif_tmp;
    uint8_t *mp = (uint8_t *)meta_ptr;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*meta_ptr); ++i) mp[i] = 0u;
    meta_ptr->obj_id = obj_id;
    meta_ptr->orientation = 1u;
    meta_ptr->schema_ver = GAL_EXIF_SCHEMA_VER;
#define meta (*meta_ptr)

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
                    if (toff > 0u && tlen >= 64u && toff <= nr - i && tlen <= (nr - i) - toff &&
                        scratch[i + toff] == 0xFFu && scratch[i + toff + 1u] == 0xD8u) {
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
            if (jptr && javail >= 64u && jptr[0] == 0xFFu && jptr[1] == 0xD8u) {
                if (jfr_len >= 1024u) meta.flags |= GAL_EXIF_F_HAS_PREVIEW;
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
    if (out_meta && out_meta != &meta) *out_meta = meta;
#undef meta
    return out_thumb ? thumb_len_out : 1u;
}

static uint32_t gal_store_probe_and_thumb(GalStore *st, uint32_t obj_id,
                                          S5GalExifInfo *out_meta,
                                          uint8_t *out_thumb, uint32_t thumb_cap) {
    return gal_store_probe_and_thumb_ex(st, obj_id, out_meta, out_thumb, thumb_cap, 1);
}

#endif /* S5_GAL_STORE_H */
