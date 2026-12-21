#ifndef S5_LAB_GALLERY_H
#define S5_LAB_GALLERY_H

/* ============================================================================
 * s5_lab_gallery.h — LUMIX Lab v3.1.0 USB-C Gallery & EXIF Thumbnail Engine
 *
 * Enumerates `A:\DCIM\*` (SD1) or `B:\DCIM\*` (SD2) via Luminol's native
 * `api->dir_list()`, supports `.JPG` (type=2), `.RW2` (type=1), RAW+JPG pairs
 * (type=3), `.MP4` (type=4), and `.MOV` (type=5), preserves real FAT/exFAT
 * timestamps (`YYYYMMDDHHMMSS000`), sorts chronologically ascending via in-place
 * Shell sort so newest items always sit at the tail (loaded first by LUMIX Lab),
 * supports `0x9912`/`0x9913` date filtering, extracts real EXIF IFD1 thumbnails
 * (plus embedded `.RW2` JPEG previews) for `0x9915`, and prepares streaming
 * full-file transfer for `0x9916` -> `0x9917`.
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define LAB_GAL_HEAP_CAP       4096u /* 4,096 items (~180 KiB in 16 MiB DRAM heap) */
#define LAB_GAL_SD2_ID_BASE    100000u /* Globally unique SD2 ImageId namespace (100001+) */
#define LAB_GAL_FALLBACK_CAP   64u   /* Tiny static fallback if heap_alloc unavailable */
#define LAB_GAL_MAX_DIRS       64u
#define LAB_GAL_ENTRY_601      601u  /* p205s6/C2218v.java:68-95 */
#define LAB_GAL_ENTRY_596      596u  /* p205s6/t0.java:19-94 */
#define LAB_GAL_DIR_ROOT       0xFFu /* Direct file inside X:\DCIM\ */

/* LUMIX Lab media type codes (LlcService.java:539-566 & C1410v.java:1491) */
#define LAB_GAL_TYPE_RAW       1u    /* .RW2 */
#define LAB_GAL_TYPE_JPG       2u    /* .JPG */
#define LAB_GAL_TYPE_RAW_JPG   3u    /* .RW2 + .JPG pair */
#define LAB_GAL_TYPE_MP4       4u    /* .MP4 */
#define LAB_GAL_TYPE_MOV       5u    /* .MOV */

typedef struct {
    uint32_t obj_id;          /* 1-based objectId (assigned after chronological sort) */
    uint32_t jpg_size;        /* JPG or video (.MP4/.MOV) byte size */
    uint32_t raw_size;        /* RW2 byte size */
    uint16_t year;            /* Real FAT/exFAT modification timestamp */
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
    uint8_t  slot_idx;        /* 0=SD1(A:), 1=SD2(B:) */
    uint8_t  type;            /* LAB_GAL_TYPE_* (1=RAW, 2=JPG, 3=RAW+JPG, 4=MP4, 5=MOV) */
    uint8_t  has_jpg;
    uint8_t  has_raw;
    uint8_t  dir_idx;         /* Index into g->dirs[], or LAB_GAL_DIR_ROOT */
    uint8_t  is_hsp;          /* 1 if HLG Photo (.HSP) */
    uint16_t vid_dur_s;       /* Cached MP4/MOV duration in seconds */
    uint16_t vid_w;           /* Cached MP4/MOV tkhd width (0 = unprobed) */
    uint16_t vid_h;           /* Cached MP4/MOV tkhd height (0 = unprobed) */
    uint8_t  vid_dur_valid;   /* 1 once vid_dur_s/vid_w/vid_h have been probed */
    uint8_t  pad_gal;
    char     base[16];        /* Stem without extension (e.g. "P1000001") */
} LabGalItem; /* 52 B -> 4096 items = 212,992 B in DRAM heap */

typedef struct {
    LabGalItem      *items;
    uint32_t         item_cap;
    uint32_t         item_count;
    uint32_t         dir_count;
    uint32_t         last_scan_ms;
    uint32_t         scan_gen;
    uint8_t          scanned;
    uint8_t          on_heap;
    uint8_t          pad_sc[2];
    char             dirs[LAB_GAL_MAX_DIRS][16];
} LabGalSlotCache;

typedef struct {
    const S5CoreApi *api;
    uint8_t          cur_slot;        /* Active scanned slot: 0=SD1 (A:), 1=SD2 (B:) */
    uint8_t          scanned_slot;    /* 0xFF = not scanned */
    uint8_t          items_on_heap;
    uint8_t          ui_cur_slot;     /* User-selected gallery slot (preserved across cross-SD downloads!) */
    uint32_t         item_count;
    uint32_t         item_cap;
    uint32_t         last_scan_ms;    /* SYSTIM_MS of last full scan (avoids back-to-back rescans) */
    LabGalItem      *items;
    LabGalItem       fallback_items[LAB_GAL_FALLBACK_CAP];

    /* Independent dual-slot SD1 + SD2 caches (0 ms SD1<->SD2 switching!) */
    LabGalSlotCache  slot_cache[2];
    uint32_t         scan_dir_idx;

    /* Selected object for 0x9916 -> 0x9917 */
    uint32_t         sel_total_size;
    char             sel_path[56];

    /* Stats */
    uint32_t         files_sent;
} LabGalState;

static inline char lab_g_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static inline int lab_g_streq_ci(const char *a, const char *b) {
    uint32_t i = 0u;
    while (a[i] && b[i]) {
        if (lab_g_upper(a[i]) != lab_g_upper(b[i])) return 0;
        i++;
    }
    return (a[i] == '\0' && b[i] == '\0') ? 1 : 0;
}

static inline int lab_g_strcmp_ci(const char *a, const char *b) {
    uint32_t i = 0u;
    while (a[i] && b[i]) {
        char ca = lab_g_upper(a[i]);
        char cb = lab_g_upper(b[i]);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        i++;
    }
    return (int)(unsigned char)lab_g_upper(a[i]) - (int)(unsigned char)lab_g_upper(b[i]);
}

static void lab_gal_bind_slot(LabGalState *g, uint8_t slot) {
    if (!g) return;
    slot = (slot == 1u) ? 1u : 0u;
    g->cur_slot = slot;
    LabGalSlotCache *sc = &g->slot_cache[slot];
    g->items         = sc->items;
    g->item_cap      = sc->item_cap;
    g->item_count    = sc->item_count;
    g->last_scan_ms  = sc->last_scan_ms;
    g->items_on_heap = sc->on_heap;
    g->scanned_slot  = (sc->scanned && sc->items) ? slot : 0xFFu;
}

static void lab_gal_free_ex(LabGalState *g, int call_heap_free) {
    if (!g) return;
    for (uint32_t s = 0u; s < 2u; ++s) {
        LabGalSlotCache *sc = &g->slot_cache[s];
        if (call_heap_free && sc->on_heap && sc->items && g->api && g->api->heap_free)
            g->api->heap_free(sc->items);
        sc->items        = 0;
        sc->item_cap     = 0u;
        sc->item_count   = 0u;
        sc->dir_count    = 0u;
        sc->last_scan_ms = 0u;
        sc->scanned      = 0u;
        sc->on_heap      = 0u;
    }
    g->items         = 0;
    g->item_cap      = 0u;
    g->item_count    = 0u;
    g->last_scan_ms  = 0u;
    g->items_on_heap = 0u;
    g->scanned_slot  = 0xFFu;
}

static void lab_gal_free(LabGalState *g) {
    lab_gal_free_ex(g, 1);
}

static void lab_gal_reset_poweroff(LabGalState *g) {
    lab_gal_free_ex(g, 0);
}

static int lab_gal_ensure_buf(LabGalState *g) {
    if (!g) return -1;
    uint8_t slot = (g->cur_slot == 1u) ? 1u : 0u;
    LabGalSlotCache *sc = &g->slot_cache[slot];
    if (sc->items && sc->item_cap > 0u) {
        lab_gal_bind_slot(g, slot);
        return 0;
    }
    if (g->api && g->api->heap_alloc) {
        LabGalItem *p = (LabGalItem *)g->api->heap_alloc(LAB_GAL_HEAP_CAP * (uint32_t)sizeof(LabGalItem), 64u);
        if (p) {
            sc->items    = p;
            sc->item_cap = LAB_GAL_HEAP_CAP;
            sc->on_heap  = 1u;
            lab_gal_bind_slot(g, slot);
            return 0;
        }
    }
    /* Static fallback (host tests without heap): invalidate sibling if it shares fallback_items */
    LabGalSlotCache *other = &g->slot_cache[slot ^ 1u];
    if (!other->on_heap && other->items == g->fallback_items) {
        other->items      = 0;
        other->item_cap   = 0u;
        other->item_count = 0u;
        other->scanned    = 0u;
    }
    sc->items    = g->fallback_items;
    sc->item_cap = LAB_GAL_FALLBACK_CAP;
    sc->on_heap  = 0u;
    lab_gal_bind_slot(g, slot);
    return 0;
}

static void lab_gal_build_path(const LabGalState *g, char out[56], const LabGalItem *it, int want_raw) {
    uint32_t p = 0u;
    uint8_t slot = (it->slot_idx == 1u) ? 1u : 0u;
    out[p++] = (slot == 1u) ? 'B' : 'A';
    out[p++] = ':';
    out[p++] = '\\';
    out[p++] = 'D'; out[p++] = 'C'; out[p++] = 'I'; out[p++] = 'M';
    out[p++] = '\\';
    if (g && it->dir_idx != LAB_GAL_DIR_ROOT && it->dir_idx < g->slot_cache[slot].dir_count) {
        const char *dn = g->slot_cache[slot].dirs[it->dir_idx];
        for (uint32_t i = 0u; dn[i] && p < 30u; ++i) out[p++] = dn[i];
        out[p++] = '\\';
    }
    for (uint32_t i = 0u; it->base[i] && p < 50u; ++i) out[p++] = it->base[i];
    out[p++] = '.';
    if (it->type == LAB_GAL_TYPE_MP4) {
        out[p++] = 'M'; out[p++] = 'P'; out[p++] = '4';
    } else if (it->type == LAB_GAL_TYPE_MOV) {
        out[p++] = 'M'; out[p++] = 'O'; out[p++] = 'V';
    } else if (want_raw) {
        out[p++] = 'R'; out[p++] = 'W'; out[p++] = '2';
    } else if (it->is_hsp) {
        out[p++] = 'H'; out[p++] = 'S'; out[p++] = 'P';
    } else {
        out[p++] = 'J'; out[p++] = 'P'; out[p++] = 'G';
    }
    out[p] = '\0';
}

static int lab_gal_file_cb(const S5DirEntry *e, void *ctx);

static int lab_gal_dcim_dir_cb(const S5DirEntry *e, void *ctx) {
    LabGalState *g = (LabGalState *)ctx;
    if (!e || !g) return 1;
    if (e->name[0] == '.') return 1;
    LabGalSlotCache *sc = &g->slot_cache[(g->cur_slot == 1u) ? 1u : 0u];
    if (e->attr & S5_DIR_ATTR_DIR) {
        if (sc->dir_count >= LAB_GAL_MAX_DIRS) return 1;
        uint32_t i = 0u;
        while (e->name[i] && i < 15u) { sc->dirs[sc->dir_count][i] = e->name[i]; i++; }
        sc->dirs[sc->dir_count][i] = '\0';
        sc->dir_count++;
        return 1;
    }
    /* Also accept media files placed directly inside X:\DCIM\ */
    g->scan_dir_idx = LAB_GAL_DIR_ROOT;
    (void)lab_gal_file_cb(e, g);
    return 1;
}

static int lab_gal_file_cb(const S5DirEntry *e, void *ctx) {
    LabGalState *g = (LabGalState *)ctx;
    if (!e || !g || !g->items || (e->attr & S5_DIR_ATTR_DIR) || e->size == 0u) return 1;

    uint32_t n = 0u;
    while (e->name[n]) n++;
    if (n < 5u || e->name[n - 4u] != '.') return 1;
    char c1 = lab_g_upper(e->name[n - 3u]);
    char c2 = lab_g_upper(e->name[n - 2u]);
    char c3 = lab_g_upper(e->name[n - 1u]);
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

    uint8_t cur_didx = (uint8_t)g->scan_dir_idx;
    if (is_still || is_rw2) {
        /* Backward scan merges adjacent RAW+JPG/HSP pairs in O(1) while stopping at dir boundary! */
        for (uint32_t i = g->item_count; i > 0u; --i) {
            LabGalItem *it = &g->items[i - 1u];
            if (it->dir_idx != cur_didx) break;
            if (it->type == LAB_GAL_TYPE_MP4 || it->type == LAB_GAL_TYPE_MOV) continue;
            if (lab_g_streq_ci(it->base, base)) {
                if (is_still) { it->has_jpg = 1u; it->is_hsp = (uint8_t)is_hsp; it->jpg_size = (uint32_t)e->size; }
                if (is_rw2)   { it->has_raw = 1u; it->raw_size = (uint32_t)e->size; }
                if (it->year < 2000u && e->year >= 2000u && e->year <= 2099u) {
                    it->year   = e->year;
                    it->month  = (uint8_t)e->month;
                    it->day    = (uint8_t)e->day;
                    it->hour   = (uint8_t)e->hour;
                    it->minute = (uint8_t)e->minute;
                    it->second = (uint8_t)e->second;
                }
                it->type = (it->has_jpg && it->has_raw) ? LAB_GAL_TYPE_RAW_JPG
                         : (it->has_raw ? LAB_GAL_TYPE_RAW : LAB_GAL_TYPE_JPG);
                return 1;
            }
        }
    }
    if (g->item_count >= g->item_cap) return 0;

    LabGalItem *it = &g->items[g->item_count++];
    it->obj_id        = ((g->cur_slot == 1u) ? LAB_GAL_SD2_ID_BASE : 0u) + g->item_count;
    it->slot_idx      = g->cur_slot;
    it->dir_idx       = cur_didx;
    it->has_jpg       = (uint8_t)is_still;
    it->has_raw       = (uint8_t)is_rw2;
    it->is_hsp        = (uint8_t)is_hsp;
    it->vid_dur_s     = 0u;
    it->vid_w         = 0u;
    it->vid_h         = 0u;
    it->vid_dur_valid = 0u;
    it->pad_gal       = 0u;
    it->jpg_size      = (is_still || is_mp4 || is_mov) ? (uint32_t)e->size : 0u;
    it->raw_size      = is_rw2 ? (uint32_t)e->size : 0u;
    it->type          = is_mp4 ? LAB_GAL_TYPE_MP4
                      : is_mov ? LAB_GAL_TYPE_MOV
                      : is_rw2 ? LAB_GAL_TYPE_RAW
                               : LAB_GAL_TYPE_JPG;
    it->year     = e->year;
    it->month    = (uint8_t)e->month;
    it->day      = (uint8_t)e->day;
    it->hour     = (uint8_t)e->hour;
    it->minute   = (uint8_t)e->minute;
    it->second   = (uint8_t)e->second;
    for (uint32_t i = 0u; i < 16u; ++i) it->base[i] = (i <= bl) ? base[i] : '\0';
    return 1;
}

static inline uint32_t lab_gal_date_key(const LabGalItem *it) {
    return ((uint32_t)it->year << 9) | ((uint32_t)it->month << 5) | (uint32_t)it->day;
}

static inline uint32_t lab_gal_time_key(const LabGalItem *it) {
    return ((uint32_t)it->hour << 12) | ((uint32_t)it->minute << 6) | (uint32_t)it->second;
}

static int lab_gal_item_cmp(const LabGalItem *a, const LabGalItem *b) {
    uint32_t da = lab_gal_date_key(a), db = lab_gal_date_key(b);
    if (da != db) return (da < db) ? -1 : 1;
    uint32_t ta = lab_gal_time_key(a), tb = lab_gal_time_key(b);
    if (ta != tb) return (ta < tb) ? -1 : 1;
    if (a->dir_idx != b->dir_idx) return (a->dir_idx < b->dir_idx) ? -1 : 1;
    return lab_g_strcmp_ci(a->base, b->base);
}

/* In-place Shell sort by real timestamp ascending (zero recursion, <2 ms for 4096 items) */
static void lab_gal_sort_chronological(LabGalState *g) {
    uint32_t id_base = (g && g->cur_slot == 1u) ? LAB_GAL_SD2_ID_BASE : 0u;
    if (!g || !g->items || g->item_count < 2u) {
        if (g && g->items && g->item_count == 1u) g->items[0].obj_id = id_base + 1u;
        return;
    }
    static const uint16_t k_gaps[8] = { 701u, 301u, 132u, 57u, 23u, 10u, 4u, 1u };
    uint32_t n = g->item_count;
    for (uint32_t gi = 0u; gi < 8u; ++gi) {
        uint32_t gap = k_gaps[gi];
        if (gap >= n) continue;
        for (uint32_t i = gap; i < n; ++i) {
            LabGalItem tmp = g->items[i];
            uint32_t j = i;
            while (j >= gap && lab_gal_item_cmp(&g->items[j - gap], &tmp) > 0) {
                g->items[j] = g->items[j - gap];
                j -= gap;
            }
            g->items[j] = tmp;
        }
    }
    for (uint32_t i = 0u; i < n; ++i)
        g->items[i].obj_id = id_base + i + 1u;
}

static void lab_gal_scan(LabGalState *g, int force) {
    if (!g || !g->api || !g->api->dir_list) return;
    uint8_t slot = (g->cur_slot == 1u) ? 1u : 0u;
    LabGalSlotCache *sc = &g->slot_cache[slot];
    if (!force && sc->scanned && sc->items) {
        lab_gal_bind_slot(g, slot);
        return;
    }
    if (lab_gal_ensure_buf(g) != 0) return;

    g->item_count   = 0u;
    sc->item_count  = 0u;
    sc->dir_count   = 0u;
    sc->scanned     = 0u;

    char root[12];
    root[0] = (slot == 1u) ? 'B' : 'A';
    root[1] = ':'; root[2] = '\\';
    root[3] = 'D'; root[4] = 'C'; root[5] = 'I'; root[6] = 'M';
    root[7] = '\0';

    (void)g->api->dir_list(root, lab_gal_dcim_dir_cb, g);

    /* Sort DCIM subdirectories ascending (100_PANA < 101_PANA < ...) */
    for (uint32_t i = 1u; i < sc->dir_count; ++i) {
        char key[16];
        for (uint32_t k = 0u; k < 16u; ++k) key[k] = sc->dirs[i][k];
        uint32_t j = i;
        while (j > 0u && lab_g_strcmp_ci(sc->dirs[j - 1u], key) > 0) {
            for (uint32_t k = 0u; k < 16u; ++k) sc->dirs[j][k] = sc->dirs[j - 1u][k];
            j--;
        }
        for (uint32_t k = 0u; k < 16u; ++k) sc->dirs[j][k] = key[k];
    }

    for (uint32_t d = 0u; d < sc->dir_count && g->item_count < g->item_cap; ++d) {
        g->scan_dir_idx = d;
        char sub[32];
        uint32_t p = 0u;
        for (uint32_t k = 0u; root[k]; ++k) sub[p++] = root[k];
        sub[p++] = '\\';
        for (uint32_t k = 0u; sc->dirs[d][k] && p + 1u < sizeof(sub); ++k) sub[p++] = sc->dirs[d][k];
        sub[p] = '\0';
        (void)g->api->dir_list(sub, lab_gal_file_cb, g);
    }

    /* Sort all discovered items chronologically ascending (newest at tail!) */
    lab_gal_sort_chronological(g);
    sc->item_count = g->item_count;
    sc->scanned    = 1u;
    sc->scan_gen++;
#ifndef S5_HOST_TEST
    sc->last_scan_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
#else
    sc->last_scan_ms = 1u;
#endif
    lab_gal_bind_slot(g, slot);
}

static void lab_gal_scan_if_stale(LabGalState *g, uint32_t now_ms, uint32_t max_age_ms) {
    if (!g) return;
    uint8_t slot = (g->cur_slot == 1u) ? 1u : 0u;
    LabGalSlotCache *sc = &g->slot_cache[slot];
    /* Always rescan when cached empty (0 items takes <1 ms and immediately discovers first shot) */
    if (sc->scanned && sc->items && sc->item_count > 0u &&
        now_ms != 0u && sc->last_scan_ms != 0u &&
        (now_ms - sc->last_scan_ms) < max_age_ms) {
        lab_gal_bind_slot(g, slot);
        return;
    }
    lab_gal_scan(g, 1);
}

/* Globally unique cross-SD1/SD2 lookup: LUMIX Lab official app allows multi-selecting
 * items across SD1 & SD2 and calls /media/image without switching /media/gallery/current-sd
 * back, so SD2 uses obj_id = 100001+ and lab_gal_find() hits slot_cache[want_slot] in O(1)! */
static const LabGalItem *lab_gal_find(LabGalState *g, uint32_t obj_id) {
    if (!g || obj_id == 0u) return 0;
    uint8_t want_slot = (obj_id > LAB_GAL_SD2_ID_BASE) ? 1u : 0u;
    uint32_t local_id = (want_slot == 1u) ? (obj_id - LAB_GAL_SD2_ID_BASE) : obj_id;
    LabGalSlotCache *sc = &g->slot_cache[want_slot];
    if (!sc->scanned || !sc->items) {
        g->cur_slot = want_slot;
        lab_gal_scan(g, 0);
    } else if (g->cur_slot != want_slot) {
        lab_gal_bind_slot(g, want_slot);
    }
    if (!sc->items || local_id == 0u || local_id > sc->item_count) return 0;
    return &sc->items[local_id - 1u];
}

/* Decode LUMIX Lab A6/r.java:q0 date filter (2x big-endian ASCII u32: "YYYY" + "MMDD") */
static int lab_gal_decode_date8(uint32_t d_hi, uint32_t d_lo,
                                uint16_t *out_y, uint8_t *out_m, uint8_t *out_d) {
    if (d_hi == 0u || d_lo == 0u) return 0;
    uint8_t c[8];
    c[0] = (uint8_t)((d_hi >> 24) & 0xFFu);
    c[1] = (uint8_t)((d_hi >> 16) & 0xFFu);
    c[2] = (uint8_t)((d_hi >> 8)  & 0xFFu);
    c[3] = (uint8_t)(d_hi & 0xFFu);
    c[4] = (uint8_t)((d_lo >> 24) & 0xFFu);
    c[5] = (uint8_t)((d_lo >> 16) & 0xFFu);
    c[6] = (uint8_t)((d_lo >> 8)  & 0xFFu);
    c[7] = (uint8_t)(d_lo & 0xFFu);
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (c[i] < '0' || c[i] > '9') return 0;
        c[i] = (uint8_t)(c[i] - '0');
    }
    *out_y = (uint16_t)((uint32_t)c[0] * 1000u + (uint32_t)c[1] * 100u + (uint32_t)c[2] * 10u + (uint32_t)c[3]);
    *out_m = (uint8_t)(c[4] * 10u + c[5]);
    *out_d = (uint8_t)(c[6] * 10u + c[7]);
    return (*out_y >= 2000u && *out_m >= 1u && *out_m <= 12u && *out_d >= 1u && *out_d <= 31u) ? 1 : 0;
}

static uint32_t lab_gal_count_filtered(LabGalState *g, uint32_t d_hi, uint32_t d_lo) {
    lab_gal_scan(g, 1);
    uint16_t fy = 0u; uint8_t fm = 0u, fd = 0u;
    if (!lab_gal_decode_date8(d_hi, d_lo, &fy, &fm, &fd))
        return g->item_count;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < g->item_count; ++i) {
        if (g->items[i].year == fy && g->items[i].month == fm && g->items[i].day == fd)
            n++;
    }
    return n;
}

static inline void lab_gal_wr2(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)('0' + ((v / 10u) % 10u));
    dst[1] = (uint8_t)('0' + (v % 10u));
}

static void lab_gal_format_date17(uint8_t out[17], const LabGalItem *it) {
    uint32_t y  = it->year;
    uint32_t mo = it->month;
    uint32_t d  = it->day;
    uint32_t h  = it->hour;
    uint32_t mi = it->minute;
    uint32_t s  = it->second;
    if (y < 2000u || y > 2099u || mo < 1u || mo > 12u || d < 1u || d > 31u ||
        h > 23u || mi > 59u || s > 59u) {
        y  = 2026u; mo = 1u; d = 1u; h = 12u;
        mi = (it->obj_id / 60u) % 60u;
        s  = it->obj_id % 60u;
    }
    out[0] = (uint8_t)('0' + ((y / 1000u) % 10u));
    out[1] = (uint8_t)('0' + ((y / 100u) % 10u));
    out[2] = (uint8_t)('0' + ((y / 10u) % 10u));
    out[3] = (uint8_t)('0' + (y % 10u));
    lab_gal_wr2(out + 4u,  mo);
    lab_gal_wr2(out + 6u,  d);
    lab_gal_wr2(out + 8u,  h);
    lab_gal_wr2(out + 10u, mi);
    lab_gal_wr2(out + 12u, s);
    out[14] = '0'; out[15] = '0'; out[16] = '0';
}

static inline uint32_t lab_gal_rd_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

/* Read real MP4/MOV duration in seconds by walking top-level MP4/MOV boxes
 * (supports both fast-start moov-before-mdat AND camera-recorded moov-after-mdat). */
static uint32_t lab_gal_parse_mvhd_buf(const uint8_t *buf, uint32_t n) {
    for (uint32_t i = 4u; i + 28u <= n; ++i) {
        if (buf[i] == 'm' && buf[i + 1u] == 'v' && buf[i + 2u] == 'h' && buf[i + 3u] == 'd') {
            uint8_t ver = buf[i + 4u];
            uint32_t ts = 0u, dur = 0u;
            if (ver == 0u && i + 24u <= n) {
                ts  = lab_gal_rd_u32be(buf + i + 16u);
                dur = lab_gal_rd_u32be(buf + i + 20u);
            } else if (ver == 1u && i + 36u <= n) {
                ts = lab_gal_rd_u32be(buf + i + 24u);
                uint32_t dhi = lab_gal_rd_u32be(buf + i + 28u);
                uint32_t dlo = lab_gal_rd_u32be(buf + i + 32u);
                while (dhi != 0u && ts > 1u) {
                    dlo = (dlo >> 1) | (dhi << 31);
                    dhi >>= 1;
                    ts >>= 1;
                }
                dur = dlo;
            }
            if (ts > 0u) {
                uint32_t secs = dur / ts;
                return (secs > 0u) ? secs : 1u;
            }
            break;
        }
    }
    return 0u;
}

static inline uint16_t lab_gal_rd_u16be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/* Parse tkhd box inside moov slice to extract real video width x height (fixed-point 16.16) */
static void lab_gal_parse_tkhd_buf(const uint8_t *buf, uint32_t n, uint16_t *out_w, uint16_t *out_h) {
    if (!out_w || !out_h) return;
    for (uint32_t i = 4u; i + 88u <= n; ++i) {
        if (buf[i] == 't' && buf[i + 1u] == 'k' && buf[i + 2u] == 'h' && buf[i + 3u] == 'd') {
            uint8_t ver = buf[i + 4u];
            uint32_t w_off = (ver == 1u) ? (i + 92u) : (i + 80u);
            if (ver <= 1u && w_off + 8u <= n) {
                uint16_t w = lab_gal_rd_u16be(buf + w_off);
                uint16_t h = lab_gal_rd_u16be(buf + w_off + 4u);
                if (w >= 160u && w <= 8192u && h >= 120u && h <= 8192u) {
                    *out_w = w;
                    *out_h = h;
                    return;
                }
            }
        }
    }
}

static uint32_t lab_gal_calc_vid_bitrate(const LabGalItem *it, uint32_t dur_s) {
    if (!it || it->jpg_size == 0u || dur_s == 0u) return 28000000u;
    uint32_t bps = it->jpg_size / dur_s;
    bps = (bps > 50000000u) ? 400000000u : (bps * 8u);
    if (bps < 1000000u) bps = 1000000u;
    return bps;
}

static uint32_t lab_gal_probe_vid_dur(const LabGalState *g, const LabGalItem *it) {
    if (!g || !g->api || !g->api->file_open || !it) return 1u;
    if (it->vid_dur_valid) return (it->vid_dur_s > 0u) ? (uint32_t)it->vid_dur_s : 1u;
    char path[56];
    lab_gal_build_path(g, path, it, 0);
    uint32_t fd = 0u;
    uint32_t result = 1u;
    uint16_t vw = 0u, vh = 0u;
    if (g->api->file_open(path, S5_FOPEN_READ, &fd) == 0) {
        uint8_t hdr[288];
        int32_t nr = g->api->file_read(fd, hdr, sizeof(hdr));
        uint32_t parsed = (nr >= 64) ? lab_gal_parse_mvhd_buf(hdr, (uint32_t)nr) : 0u;
        if (parsed > 0u)
            lab_gal_parse_tkhd_buf(hdr, (uint32_t)nr, &vw, &vh);
        if (parsed == 0u && g->api->file_seek && it->jpg_size > 0u && it->jpg_size <= 0x7FFFFFFFu) {
            /* Walk top-level MP4/MOV boxes to locate moov after mdat */
            uint32_t off = 0u;
            for (uint32_t step = 0u; step < 32u && off + 8u <= it->jpg_size; ++step) {
                if (g->api->file_seek(fd, (int32_t)off, S5_SEEK_SET) != 0) break;
                uint8_t bh[16];
                int32_t bnr = g->api->file_read(fd, bh, 16u);
                if (bnr < 8) break;
                uint32_t bsz = lab_gal_rd_u32be(bh);
                if (bh[4] == 'm' && bh[5] == 'o' && bh[6] == 'o' && bh[7] == 'v') {
                    if (g->api->file_seek(fd, (int32_t)(off + 8u), S5_SEEK_SET) == 0) {
                        int32_t mnr = g->api->file_read(fd, hdr, sizeof(hdr));
                        if (mnr >= 32) {
                            parsed = lab_gal_parse_mvhd_buf(hdr, (uint32_t)mnr);
                            lab_gal_parse_tkhd_buf(hdr, (uint32_t)mnr, &vw, &vh);
                        }
                    }
                    break;
                }
                if (bsz == 1u && bnr >= 16) {
                    /* 64-bit extended box size */
                    uint32_t hi = lab_gal_rd_u32be(bh + 8u);
                    uint32_t lo = lab_gal_rd_u32be(bh + 12u);
                    if (hi != 0u || lo < 16u || lo > it->jpg_size - off) break;
                    off += lo;
                } else if (bsz >= 8u && bsz <= it->jpg_size - off) {
                    off += bsz;
                } else {
                    break;
                }
            }
        }
        g->api->file_close(fd);
        if (parsed > 0u) result = parsed;
    }
    /* Cache duration + resolution on the mutable LabGalItem inside g->slot_cache[slot].items[] */
    uint8_t slot = (it->obj_id > LAB_GAL_SD2_ID_BASE) ? 1u : 0u;
    uint32_t local_id = (slot == 1u) ? (it->obj_id - LAB_GAL_SD2_ID_BASE) : it->obj_id;
    const LabGalSlotCache *sc = &g->slot_cache[slot];
    if (sc->items && local_id >= 1u && local_id <= sc->item_count &&
        &sc->items[local_id - 1u] == it) {
        sc->items[local_id - 1u].vid_dur_s     = (result > 65535u) ? 65535u : (uint16_t)result;
        sc->items[local_id - 1u].vid_w         = vw;
        sc->items[local_id - 1u].vid_h         = vh;
        sc->items[local_id - 1u].vid_dur_valid = 1u;
    }
    return result;
}

static void lab_gal_write_entry(const LabGalState *g, uint8_t *e, uint32_t esz,
                                const LabGalItem *it, int is_select_596) {
    for (uint32_t z = 0u; z < esz; ++z) e[z] = 0u;

    s5_wr_u32le(e + 0u, it->obj_id);
    /* +4..36: originalFileName (e.g. "P1000001.JPG" / "P1000001.MP4") */
    uint32_t fp = 0u;
    for (uint32_t k = 0u; it->base[k] && fp < 28u; ++k) e[4u + fp++] = (uint8_t)it->base[k];
    e[4u + fp++] = '.';
    if (it->type == LAB_GAL_TYPE_MP4)      { e[4u + fp++] = 'M'; e[4u + fp++] = 'P'; e[4u + fp++] = '4'; }
    else if (it->type == LAB_GAL_TYPE_MOV) { e[4u + fp++] = 'M'; e[4u + fp++] = 'O'; e[4u + fp++] = 'V'; }
    else if (it->is_hsp)                   { e[4u + fp++] = 'H'; e[4u + fp++] = 'S'; e[4u + fp++] = 'P'; }
    else if (it->has_jpg)                  { e[4u + fp++] = 'J'; e[4u + fp++] = 'P'; e[4u + fp++] = 'G'; }
    else                                   { e[4u + fp++] = 'R'; e[4u + fp++] = 'W'; e[4u + fp++] = '2'; }

    e[37] = it->type;
    e[38] = 0u;              /* rating */
    lab_gal_format_date17(e + 39u, it);
    e[56] = it->slot_idx;    /* 0=SD1, 1=SD2 */
    int is_vid = (it->type == LAB_GAL_TYPE_MP4 || it->type == LAB_GAL_TYPE_MOV);
    uint32_t vsecs = is_vid ? lab_gal_probe_vid_dur(g, it) : 0u;
    s5_wr_u32le(e + 57u, is_vid ? lab_gal_calc_vid_bitrate(it, vsecs) : 0u); /* bitRate */
    for (uint32_t k = 0u; k < 6u; ++k) e[61u + k] = (uint8_t)'0';
    if (is_vid) {
        uint32_t hh = vsecs / 3600u;
        uint32_t mm = (vsecs % 3600u) / 60u;
        uint32_t ss = vsecs % 60u;
        if (hh > 99u) hh = 99u;
        lab_gal_wr2(e + 61u, hh);
        lab_gal_wr2(e + 63u, mm);
        lab_gal_wr2(e + 65u, ss);
    }
    s5_wr_u32le(e + 67u, it->jpg_size);
    s5_wr_u32le(e + 71u, it->raw_size);
    uint32_t vw = (is_vid && it->vid_w > 0u && it->vid_h > 0u) ? (uint32_t)it->vid_w : 1920u;
    uint32_t vh = (is_vid && it->vid_w > 0u && it->vid_h > 0u) ? (uint32_t)it->vid_h : 1080u;
    s5_wr_u32le(e + 75u, is_vid ? ((vw << 16) | vh) : ((6000u << 16) | 4000u));

    uint32_t off_ps = is_select_596 ? 79u : 84u;
    if (!is_select_596) {
        e[79] = 0u; /* burstType */
        s5_wr_u32le(e + 80u, 0u); /* burstCount */
    }
    s5_wr_u16le(e + off_ps, 0u); /* photoStyle */
    e[off_ps + 514u] = 0u; /* hiresoMode */
    e[off_ps + 515u] = is_vid ? 0u : 1u; /* orientation */
    e[off_ps + 516u] = 0u; /* synthesis */
}

/* Build 0x9913 (601 B/entry) or 0x9931 (596 B/entry) paginated list (with optional date filter) */
static uint32_t lab_gal_build_info_list(LabGalState *g, uint32_t start_idx, uint32_t limit,
                                        uint32_t d_hi, uint32_t d_lo,
                                        int is_select_596, uint8_t *out, uint32_t cap) {
    lab_gal_scan(g, 0);
    uint32_t esz = is_select_596 ? LAB_GAL_ENTRY_596 : LAB_GAL_ENTRY_601;
    uint32_t max_fit = (cap > 8u) ? ((cap - 8u) / esz) : 0u;
    if (limit > max_fit) limit = max_fit;

    uint16_t fy = 0u; uint8_t fm = 0u, fd = 0u;
    int has_date = lab_gal_decode_date8(d_hi, d_lo, &fy, &fm, &fd);

    uint32_t pos = 8u;
    uint32_t cnt = 0u;
    if (g->items) {
        if (!has_date) {
            if (start_idx < g->item_count) {
                cnt = g->item_count - start_idx;
                if (cnt > limit) cnt = limit;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    lab_gal_write_entry(g, out + pos, esz, &g->items[start_idx + i], is_select_596);
                    pos += esz;
                }
            }
        } else {
            uint32_t matched = 0u;
            for (uint32_t i = 0u; i < g->item_count && cnt < limit; ++i) {
                const LabGalItem *it = &g->items[i];
                if (it->year == fy && it->month == fm && it->day == fd) {
                    if (matched >= start_idx) {
                        lab_gal_write_entry(g, out + pos, esz, it, is_select_596);
                        pos += esz;
                        cnt++;
                    }
                    matched++;
                }
            }
        }
    }

    s5_wr_u32le(out + 0u, start_idx);
    s5_wr_u32le(out + 4u, cnt);
    return pos;
}

/* Scan a JPEG stream starting at buf[0..n-1] for its EXIF APP1 IFD1 thumbnail
 * (tags 0x0201 offset & 0x0202 length). Returns 1 if found, writing file-relative
 * offset (relative to the start of this JPEG) into *out_rel_off and length into *out_len.
 * Does NOT abort when APP1 seglen > n (Panasonic DC-S5 MakerNote APP1 is often 40-60 KiB
 * while IFD0/IFD1 pointers sit in the first few KiB!). */
static int lab_gal_find_exif_ifd1(const uint8_t *buf, uint32_t n,
                                  uint32_t *out_rel_off, uint32_t *out_len) {
    if (!buf || n < 32u || buf[0] != 0xFFu || buf[1] != 0xD8u) return 0;
    uint32_t pos = 2u;
    while (pos + 4u <= n && buf[pos] == 0xFFu) {
        while (pos + 1u < n && buf[pos + 1u] == 0xFFu) pos++;
        if (pos + 4u > n) break;
        uint8_t mk = buf[pos + 1u];
        if (mk == 0xDAu || mk == 0xD9u) break;
        uint32_t seglen = ((uint32_t)buf[pos + 2u] << 8) | buf[pos + 3u];
        if (seglen < 2u) break;

        if (mk == 0xE1u && pos + 18u <= n &&
            buf[pos + 4u] == 'E' && buf[pos + 5u] == 'x' &&
            buf[pos + 6u] == 'i' && buf[pos + 7u] == 'f' &&
            buf[pos + 8u] == 0u  && buf[pos + 9u] == 0u) {
            uint32_t tiff = pos + 10u;
            int le = (buf[tiff] == 'I' && buf[tiff + 1u] == 'I');
            int be = (buf[tiff] == 'M' && buf[tiff + 1u] == 'M');
            if (le || be) {
                uint32_t ifd0_rel = le ? s5_rd_u32le(buf + tiff + 4u)
                                       : (((uint32_t)buf[tiff+4]<<24)|((uint32_t)buf[tiff+5]<<16)|((uint32_t)buf[tiff+6]<<8)|buf[tiff+7]);
                if (ifd0_rel <= n - tiff && n - (tiff + ifd0_rel) >= 2u) {
                    uint32_t ifd0 = tiff + ifd0_rel;
                    uint32_t cnt0 = le ? s5_rd_u16le(buf + ifd0)
                                       : (((uint32_t)buf[ifd0]<<8)|buf[ifd0+1]);
                    if (cnt0 <= (n - ifd0 - 2u) / 12u) {
                        uint32_t next_off_pos = ifd0 + 2u + cnt0 * 12u;
                        if (n - next_off_pos >= 4u) {
                            uint32_t ifd1_rel = le ? s5_rd_u32le(buf + next_off_pos)
                                                   : (((uint32_t)buf[next_off_pos]<<24)|((uint32_t)buf[next_off_pos+1]<<16)|((uint32_t)buf[next_off_pos+2]<<8)|buf[next_off_pos+3]);
                            if (ifd1_rel > 0u && ifd1_rel <= n - tiff && n - (tiff + ifd1_rel) >= 2u) {
                                uint32_t ifd1 = tiff + ifd1_rel;
                                uint32_t cnt1 = le ? s5_rd_u16le(buf + ifd1)
                                                   : (((uint32_t)buf[ifd1]<<8)|buf[ifd1+1]);
                                uint32_t max_k = (n - ifd1 - 2u) / 12u;
                                if (cnt1 > max_k) cnt1 = max_k;
                                uint32_t toff = 0u, tlen = 0u;
                                for (uint32_t k = 0u; k < cnt1; ++k) {
                                    uint32_t ep = ifd1 + 2u + k * 12u;
                                    uint16_t tag = le ? s5_rd_u16le(buf + ep)
                                                      : (uint16_t)(((uint32_t)buf[ep]<<8)|buf[ep+1]);
                                    uint32_t val = le ? s5_rd_u32le(buf + ep + 8u)
                                                      : (((uint32_t)buf[ep+8]<<24)|((uint32_t)buf[ep+9]<<16)|((uint32_t)buf[ep+10]<<8)|buf[ep+11]);
                                    if (tag == 0x0201u && val <= 0x7FFFFFFFu - tiff) toff = tiff + val;
                                    else if (tag == 0x0202u) tlen = val;
                                }
                                if (toff > 0u && tlen >= 64u) {
                                    *out_rel_off = toff;
                                    *out_len     = tlen;
                                    return 1;
                                }
                            }
                        }
                    }
                }
            }
            break;
        }
        if (seglen > n - pos - 2u) break;
        pos += 2u + seglen;
    }
    return 0;
}

/* Measure a complete JPEG starting at buf[0..n-1] by properly stepping over
 * APPn/COM/DQT/DHT/SOF segments (so nested APP1 EXIF thumbnails never fool EOI!)
 * and finding the real FF D9 after FF DA (SOS). Returns 0 if incomplete. */
static uint32_t lab_gal_measure_jpeg(const uint8_t *buf, uint32_t n) {
    if (!buf || n < 64u || buf[0] != 0xFFu || buf[1] != 0xD8u) return 0u;
    uint32_t pos = 2u;
    while (pos + 2u <= n) {
        if (buf[pos] != 0xFFu) return 0u;
        while (pos + 1u < n && buf[pos + 1u] == 0xFFu) pos++;
        if (pos + 2u > n) return 0u;
        uint8_t mk = buf[pos + 1u];
        if (mk == 0xD9u) return pos + 2u;
        if (mk == 0xDAu) {
            /* Start of Scan: skip SOS header then scan entropy data for FF D9 */
            if (pos + 4u > n) return 0u;
            uint32_t sl = ((uint32_t)buf[pos + 2u] << 8) | buf[pos + 3u];
            if (sl < 2u || pos + 2u + sl > n) return 0u;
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
        if (seglen < 2u || pos + 2u + seglen > n) return 0u;
        pos += 2u + seglen;
    }
    return 0u;
}

/* Parse JPEG APP1/EXIF IFD1, embedded JPEG/IFD1 in .RW2, or udta/PANA JPEG in .MP4/.MOV.
 * Reads directly into `out` (caller passes 64-128 KiB scratch/work buffer). */
static uint32_t lab_gal_extract_exif_thumb(LabGalState *g, uint32_t obj_id,
                                           uint8_t *out, uint32_t cap) {
    if (!g || !g->api || !g->api->file_open || !out || cap < 4096u) return 0u;
    const LabGalItem *it = lab_gal_find(g, obj_id);
    if (!it) return 0u;
    int is_vid = (it->type == LAB_GAL_TYPE_MP4 || it->type == LAB_GAL_TYPE_MOV);
    if (!is_vid && !it->has_jpg && !it->has_raw) return 0u;

    int open_raw = (!is_vid && !it->has_jpg && it->has_raw) ? 1 : 0;
    char path[56];
    lab_gal_build_path(g, path, it, open_raw);
    uint32_t fd = 0u;
    if (g->api->file_open(path, S5_FOPEN_READ, &fd) != 0) return 0u;

    /* 1. Video (.MP4/.MOV): walk top-level boxes to find moov (start OR end of file!),
     *    then read the exact tail of moov (up to 128 KiB) containing udta/PANA JPEG! */
    if (is_vid) {
        uint32_t moov_off = 0u, moov_sz = 0u;
        uint64_t fpos = 0u;
        uint32_t fsize = it->jpg_size;
        for (uint32_t bi = 0u; bi < 16u && fpos + 8u <= (uint64_t)fsize; ++bi) {
            if (bi > 0u) {
                if (!g->api->file_seek || fpos > 0x7FFFFFFFu) break;
                if (g->api->file_seek(fd, (int32_t)fpos, S5_SEEK_SET) != 0) break;
            }
            uint8_t bh[16];
            int32_t hn = g->api->file_read(fd, bh, sizeof(bh));
            if (hn < 8) break;
            uint32_t sz32 = lab_gal_rd_u32be(bh + 0u);
            uint64_t bsz = (uint64_t)sz32;
            if (sz32 == 1u && hn >= 16) {
                bsz = ((uint64_t)lab_gal_rd_u32be(bh + 8u) << 32) | (uint64_t)lab_gal_rd_u32be(bh + 12u);
            } else if (sz32 == 0u) {
                bsz = (uint64_t)fsize - fpos;
            }
            if (bsz < 8u) break;
            if (bh[4] == 'm' && bh[5] == 'o' && bh[6] == 'o' && bh[7] == 'v') {
                moov_off = (uint32_t)fpos;
                moov_sz  = (bsz > 0x7FFFFFFFu) ? 0x7FFFFFFFu : (uint32_t)bsz;
                break;
            }
            if (bsz > (uint64_t)fsize - fpos) break;
            fpos += bsz;
        }

        uint32_t rcap = (cap > 131072u) ? 131072u : cap;
        uint32_t seek_off = 0u;
        if (moov_sz > 0u) {
            if (rcap > moov_sz) rcap = moov_sz;
            if (moov_sz > 0xFFFFFFFFu - moov_off) {
                g->api->file_close(fd);
                return 0u;
            }
            seek_off = moov_off + moov_sz - rcap;
        }
        if (seek_off >= 0x80000000u ||
            (g->api->file_seek && g->api->file_seek(fd, (int32_t)seek_off, S5_SEEK_SET) != 0)) {
            g->api->file_close(fd);
            return 0u;
        }
        int32_t nr = g->api->file_read(fd, out, rcap);
        g->api->file_close(fd);
        if (nr < 64) return 0u;
        uint32_t n = (uint32_t)nr;
        uint32_t scan_from = 0u;
        for (uint32_t i = 0u; i + 4u < n; ++i) {
            if (out[i] == 'P' && out[i + 1u] == 'A' && out[i + 2u] == 'N' && out[i + 3u] == 'A') {
                scan_from = i + 4u;
                break;
            }
        }
        for (uint32_t i = scan_from; i + 64u < n; ++i) {
            if (out[i] == 0xFFu && out[i + 1u] == 0xD8u && out[i + 2u] == 0xFFu) {
                /* Prefer compact inner EXIF IFD1 thumbnail (~8-15 KiB) BEFORE full preview JPEG
                 * so 65-128 KiB udta/PANA preview JPEGs never get rejected as >65 KiB! */
                uint32_t rel_off = 0u, rel_len = 0u;
                if (lab_gal_find_exif_ifd1(out + i, n - i, &rel_off, &rel_len) &&
                    rel_off <= n - i && rel_len >= 64u && rel_len <= (n - i) - rel_off && rel_len <= 65000u) {
                    for (uint32_t k = 0u; k < rel_len; ++k) out[k] = out[i + rel_off + k];
                    return rel_len;
                }
                uint32_t jlen = lab_gal_measure_jpeg(out + i, n - i);
                if (jlen >= 64u && jlen <= 65000u) {
                    for (uint32_t k = 0u; k < jlen; ++k) out[k] = out[i + k];
                    return jlen;
                }
            }
        }
        return 0u;
    }

    uint32_t rcap = (cap > 131072u) ? 131072u : cap;
    /* Fast path for regular JPEG/HSP: read 1 single 16 KiB s_dma_buf chunk first!
     * IFD0/IFD1 tags sit near the front; if Panasonic MakerNote pushes thumbnail data
     * past 16 KiB, we seek directly to thumb_abs_off instead of reading 128 KiB of MakerNote! */
    uint32_t first_cap = (!open_raw && rcap > 16384u) ? 16384u : rcap;
    int32_t nr = g->api->file_read(fd, out, first_cap);
    if (nr < 32) {
        g->api->file_close(fd);
        return 0u;
    }
    uint32_t n = (uint32_t)nr;

    /* 2. RAW-only (.RW2): Panasonic RW2 (TIFF II 0x0055) stores JpgFromRaw in IFD0 tag 0x002E.
     *    That embedded preview JPEG itself contains a compact 160x120 EXIF IFD1 thumbnail! */
    if (open_raw) {
        uint32_t jfr_off = 0u, jfr_len = 0u;
        if (out[0] == 'I' && out[1] == 'I' && s5_rd_u16le(out + 2u) == 0x0055u) {
            uint32_t ifd0 = s5_rd_u32le(out + 4u);
            if (ifd0 <= n && n - ifd0 >= 2u) {
                uint32_t cnt0 = s5_rd_u16le(out + ifd0);
                uint32_t max_k = (n - ifd0 - 2u) / 12u;
                if (cnt0 > max_k) cnt0 = max_k;
                for (uint32_t k = 0u; k < cnt0; ++k) {
                    uint32_t ep = ifd0 + 2u + k * 12u;
                    uint16_t tag = s5_rd_u16le(out + ep);
                    if (tag == 0x002Eu) {
                        jfr_len = s5_rd_u32le(out + ep + 4u);
                        jfr_off = s5_rd_u32le(out + ep + 8u);
                        break;
                    }
                }
            }
        }
        /* Fallback: scan for embedded FF D8 FF inside read buffer */
        if (jfr_off == 0u) {
            for (uint32_t i = 16u; i + 64u < n; ++i) {
                if (out[i] == 0xFFu && out[i + 1u] == 0xD8u && out[i + 2u] == 0xFFu &&
                    (out[i + 3u] == 0xDBu || out[i + 3u] == 0xE0u || out[i + 3u] == 0xE1u)) {
                    jfr_off = i;
                    break;
                }
            }
        }
        if (jfr_off > 0u) {
            uint32_t base_off = jfr_off;
            const uint8_t *jptr = 0;
            uint32_t javail = 0u;
            /* Fix Issue #79 RW2 upper-half truncation: if JpgFromRaw starts inside the
             * upper half of the 128 KiB buffer (leaving < 64 KiB of tail while the file
             * continues past n), seek to jfr_off and read a full fresh chunk so the
             * inner APP1 + IFD1 thumbnail is NEVER truncated! */
            int need_seek = (jfr_off > n) || ((n - jfr_off) < 65536u && n == rcap);
            if (!need_seek && jfr_off <= n && n - jfr_off >= 64u) {
                jptr = out + jfr_off;
                javail = n - jfr_off;
            } else if (jfr_off <= 0x7FFFFFFFu && g->api->file_seek &&
                       g->api->file_seek(fd, (int32_t)jfr_off, S5_SEEK_SET) == 0) {
                int32_t jn = g->api->file_read(fd, out, rcap);
                if (jn >= 64) {
                    jptr = out;
                    javail = (uint32_t)jn;
                    base_off = jfr_off;
                }
            } else if (jfr_off <= n && n - jfr_off >= 64u) {
                jptr = out + jfr_off;
                javail = n - jfr_off;
            }
            if (jptr && javail >= 64u) {
                /* Prefer clean inner EXIF IFD1 thumbnail (always ~8-15 KiB!) */
                uint32_t rel_off = 0u, rel_len = 0u;
                if (lab_gal_find_exif_ifd1(jptr, javail, &rel_off, &rel_len) && rel_len <= cap) {
                    if (rel_off <= javail && rel_len <= javail - rel_off) {
                        uint32_t src_off = (uint32_t)(jptr - out) + rel_off;
                        for (uint32_t k = 0u; k < rel_len; ++k) out[k] = out[src_off + k];
                        g->api->file_close(fd);
                        return rel_len;
                    } else if (base_off <= 0x7FFFFFFFu && rel_off <= 0x7FFFFFFFu - base_off &&
                               g->api->file_seek &&
                               g->api->file_seek(fd, (int32_t)(base_off + rel_off), S5_SEEK_SET) == 0) {
                        int32_t tn = g->api->file_read(fd, out, rel_len);
                        g->api->file_close(fd);
                        if (tn == (int32_t)rel_len && tn >= 64 &&
                            out[0] == 0xFFu && out[1] == 0xD8u)
                            return (uint32_t)tn;
                        return 0u;
                    }
                }
                /* Otherwise return complete embedded JPEG if it fits in cap */
                uint32_t mlen = lab_gal_measure_jpeg(jptr, javail);
                if (mlen == 0u && jfr_len >= 64u && jfr_len <= javail) mlen = jfr_len;
                if (mlen >= 64u && mlen <= cap) {
                    uint32_t src_off = (uint32_t)(jptr - out);
                    if (src_off > 0u) {
                        for (uint32_t k = 0u; k < mlen; ++k) out[k] = out[src_off + k];
                    }
                    g->api->file_close(fd);
                    return mlen;
                }
            }
        }
        g->api->file_close(fd);
        return 0u;
    }

    /* 3. JPEG/HSP: extract EXIF APP1 IFD1 thumbnail
     *    - Fast 16 KiB hit: if IFD1 table is already parsed and thumb data sits past 16 KiB,
     *      seek straight to thumb_abs_off and read only thumb_len (avoids reading MakerNote!).
     *    - Only extend read up to 64 KiB (max JPEG APP1 size) when IFD1 table itself sits >16 KiB. */
    uint32_t thumb_abs_off = 0u, thumb_len = 0u;
    int found_ifd1 = lab_gal_find_exif_ifd1(out, n, &thumb_abs_off, &thumb_len);
    if (!found_ifd1 && n == first_cap && n < rcap) {
        uint32_t ext_cap = (rcap > 65536u) ? 65536u : rcap;
        if (ext_cap > n) {
            int32_t nr2 = g->api->file_read(fd, out + n, ext_cap - n);
            if (nr2 > 0) {
                n += (uint32_t)nr2;
                found_ifd1 = lab_gal_find_exif_ifd1(out, n, &thumb_abs_off, &thumb_len);
            }
        }
    }
    if (found_ifd1 && thumb_abs_off > 0u && thumb_len >= 64u && thumb_len <= cap) {
        if (thumb_abs_off <= n && thumb_len <= n - thumb_abs_off) {
            for (uint32_t i = 0u; i < thumb_len; ++i)
                out[i] = out[thumb_abs_off + i];
            g->api->file_close(fd);
            return thumb_len;
        } else if (thumb_abs_off <= 0x7FFFFFFFu && g->api->file_seek &&
                   g->api->file_seek(fd, (int32_t)thumb_abs_off, S5_SEEK_SET) == 0) {
            int32_t tn = g->api->file_read(fd, out, thumb_len);
            g->api->file_close(fd);
            if (tn == (int32_t)thumb_len && tn >= 64 &&
                out[0] == 0xFFu && out[1] == 0xD8u)
                return (uint32_t)tn;
            return 0u;
        }
    }

    g->api->file_close(fd);
    if (it->jpg_size <= n && n >= 64u)
        return it->jpg_size;
    return 0u;
}

#endif /* S5_LAB_GALLERY_H */
