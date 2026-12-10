#ifndef S5_LAB_LUT_H
#define S5_LAB_LUT_H

/* ============================================================================
 * s5_lab_lut.h — LUMIX Lab v3.1.0 LUT Library <-> A:\LUT\ (lut17.s5p) Bridge
 *
 * Maps LUMIX Lab LUT slots (0..38) directly to strict FAT32 8.3 files under
 * `A:\LUT\` (`.CUB` / `.VLT`) so LUTs uploaded from the unmodified LUMIX Lab
 * app are immediately selectable in `lut17.s5p` Real Time LUT!
 *
 * Persists friendly long LUT names + visibility + base PhotoStyle in compact
 * sidecar `A:\LUT\LABIDX.BIN` (strict 8.3; ignored by lut17's .CUB/.VLT scan).
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define LAB_LUT_MAX_SLOTS      39u         /* Matches DC-S9 39 user LUT slots (A6/k.java 0..40) */
#define LAB_LUT_NAME_CAP       64u
#define LAB_LUT_IDX_MAGIC      0x58494C4Cu /* "LLIX" */
#define LAB_LUT_IDX_PATH       "A:\\LUT\\LABIDX.BIN"
#define LAB_LUT_ENTRY_WIRE_SZ  272u        /* p205s6/L.java:62-123 */
#define LAB_LUT_TYPE_USER      3u          /* E1.java:101: 3 = user-writable LUT library slot */
#define LAB_LUT_WBUF_HEAP_SZ   65536u      /* 64 KiB write coalesce buffer (1800x512B -> 14x64KiB!) */

typedef struct {
    uint8_t  used;
    uint8_t  visible;        /* 0 or 1 */
    uint8_t  is_vlt;         /* 0 = .CUB, 1 = .VLT */
    uint8_t  pad;
    uint16_t base_style;     /* 40=VLOG, 0=STD, 49=RealTimeLUT, 0xFFFF=disabled */
    uint16_t pad2;
    uint32_t file_size;
    char     fname83[16];    /* e.g. "LL00.CUB" or existing "CINEMA.CUB" */
    char     name[LAB_LUT_NAME_CAP]; /* Friendly UTF-8/ASCII LUT title */
} LabLutSlot; /* 92 B -> 39 slots = 3,588 B */

typedef struct {
    const S5CoreApi *api;
    LabLutSlot       slots[LAB_LUT_MAX_SLOTS];
    uint8_t          scanned;
    uint8_t          seen_mask[LAB_LUT_MAX_SLOTS];

    /* Pending upload state (0x9922 Start -> 0x9924 Send) */
    uint8_t          up_pending;
    uint8_t          up_slot;
    uint8_t          up_fd_open;
    uint8_t          up_is_vlt;
    uint32_t         up_fd;
    uint32_t         up_written;
    uint8_t         *up_wbuf;        /* 64 KiB DRAM heap staging buffer */
    uint32_t         up_wbuf_cap;
    uint32_t         up_wbuf_len;
    char             up_name[LAB_LUT_NAME_CAP];
    char             up_fname83[16];
    char             up_path[32];

    /* Stats */
    uint32_t         uploads_ok;
} LabLutState;

static inline char lab_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static inline int lab_has_ext3(const char *name, char a, char b, char c) {
    uint32_t n = 0u;
    while (name[n]) n++;
    if (n < 5u || name[n - 4u] != '.') return 0;
    return (lab_upper(name[n - 3u]) == a &&
            lab_upper(name[n - 2u]) == b &&
            lab_upper(name[n - 1u]) == c) ? 1 : 0;
}

static inline void lab_lut_make_path(char out[32], const char *fname83) {
    static const char k_pfx[8] = "A:\\LUT\\";
    uint32_t i = 0u;
    for (; i < 7u; ++i) out[i] = k_pfx[i];
    uint32_t j = 0u;
    while (fname83[j] && i + 1u < 32u) out[i++] = fname83[j++];
    out[i] = '\0';
}

static inline void lab_lut_make_slot_fname(char out[16], uint8_t slot, int is_vlt) {
    out[0] = 'L';
    out[1] = 'L';
    out[2] = (char)('0' + (slot / 10u));
    out[3] = (char)('0' + (slot % 10u));
    out[4] = '.';
    out[5] = is_vlt ? 'V' : 'C';
    out[6] = is_vlt ? 'L' : 'U';
    out[7] = is_vlt ? 'T' : 'B';
    out[8] = '\0';
}

static inline void lab_copy_str(char *dst, uint32_t cap, const char *src, uint32_t max_src) {
    if (cap == 0u) return;
    uint32_t i = 0u;
    while (i + 1u < cap && i < max_src && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int lab_lut_str_eq_ci(const char *a, const char *b) {
    uint32_t i = 0u;
    while (a[i] && b[i]) {
        if (lab_upper(a[i]) != lab_upper(b[i])) return 0;
        i++;
    }
    return (a[i] == '\0' && b[i] == '\0') ? 1 : 0;
}

static int lab_lut_dir_cb(const S5DirEntry *e, void *ctx) {
    LabLutState *st = (LabLutState *)ctx;
    if (!e || !st || (e->attr & S5_DIR_ATTR_DIR)) return 1;
    int is_cub = lab_has_ext3(e->name, 'C', 'U', 'B');
    int is_vlt = lab_has_ext3(e->name, 'V', 'L', 'T');
    if (!is_cub && !is_vlt) return 1;
    if (e->size == 0u) return 1;

    /* Update existing slot if filename already indexed */
    for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS; ++i) {
        if (st->slots[i].used && lab_lut_str_eq_ci(st->slots[i].fname83, e->name)) {
            st->slots[i].file_size = e->size;
            st->slots[i].is_vlt    = (uint8_t)is_vlt;
            st->seen_mask[i]       = 1u;
            return 1;
        }
    }
    /* Otherwise place in first free slot */
    for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS; ++i) {
        if (!st->slots[i].used) {
            LabLutSlot *s = &st->slots[i];
            s->used       = 1u;
            s->visible    = 1u;
            s->is_vlt     = (uint8_t)is_vlt;
            s->base_style = 40u; /* V-Log default */
            s->file_size  = e->size;
            lab_copy_str(s->fname83, sizeof(s->fname83), e->name, 15u);
            /* Strip extension for friendly display title */
            uint32_t nl = 0u;
            while (e->name[nl] && e->name[nl] != '.' && nl + 1u < LAB_LUT_NAME_CAP) {
                s->name[nl] = e->name[nl];
                nl++;
            }
            s->name[nl] = '\0';
            st->seen_mask[i] = 1u;
            break;
        }
    }
    return 1;
}

static void lab_lut_save_idx(LabLutState *st) {
    if (!st || !st->api || !st->api->file_open) return;
    uint32_t fd = 0u;
    if (st->api->file_open(LAB_LUT_IDX_PATH, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &fd) != 0) return;
    uint32_t hdr[3] = { LAB_LUT_IDX_MAGIC, 1u, LAB_LUT_MAX_SLOTS };
    (void)st->api->file_write(fd, hdr, sizeof(hdr));
    (void)st->api->file_write(fd, st->slots, (uint32_t)sizeof(st->slots));
    st->api->file_close(fd);
}

static void lab_lut_refresh(LabLutState *st) {
    if (!st || !st->api) return;
    if (!st->scanned) {
        uint32_t fd = 0u;
        if (st->api->file_open && st->api->file_open(LAB_LUT_IDX_PATH, S5_FOPEN_READ, &fd) == 0) {
            uint32_t hdr[3] = { 0u, 0u, 0u };
            if (st->api->file_read(fd, hdr, sizeof(hdr)) == (uint32_t)sizeof(hdr) &&
                hdr[0] == LAB_LUT_IDX_MAGIC && hdr[1] == 1u && hdr[2] == LAB_LUT_MAX_SLOTS) {
                (void)st->api->file_read(fd, st->slots, (uint32_t)sizeof(st->slots));
                for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS; ++i) {
                    st->slots[i].fname83[sizeof(st->slots[i].fname83) - 1u] = '\0';
                    st->slots[i].name[LAB_LUT_NAME_CAP - 1u] = '\0';
                }
            }
            st->api->file_close(fd);
        }
        st->scanned = 1u;
    }
    if (st->api->dir_list) {
        for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS; ++i) st->seen_mask[i] = 0u;
        if (st->api->dir_list("A:\\LUT", lab_lut_dir_cb, st) == 0) {
            /* Prune slots whose backing SD files were externally deleted */
            for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS; ++i) {
                if (st->slots[i].used && !st->seen_mask[i]) {
                    st->slots[i].used       = 0u;
                    st->slots[i].file_size  = 0u;
                    st->slots[i].fname83[0] = '\0';
                    st->slots[i].name[0]    = '\0';
                }
            }
        }
    }
}

/* Build 0x9414 0x53000011 (GetLutInfo) payload:
 *   u32 0x53000011, u32 (1 + N*272), u8 N, then N x 272B entries (p205s6/L.java:62-123)
 *
 * CRITICAL (LutFragment.java:5045 + E1.java:101):
 *   LUMIX Lab aborts if GetLutInfo returns 0 entries, and ONLY shows empty
 *   upload targets ("Set1".."Set39") for entries with lutType == 3 and empty
 *   lutName! Always emit all LAB_LUT_MAX_SLOTS (39) user slots. */
static uint32_t lab_lut_build_info_list(LabLutState *st, uint8_t *out, uint32_t cap) {
    lab_lut_refresh(st);
    uint32_t cnt = LAB_LUT_MAX_SLOTS;
    uint32_t max_n = (cap > 9u) ? ((cap - 9u) / LAB_LUT_ENTRY_WIRE_SZ) : 0u;
    if (cnt > max_n) cnt = max_n;

    uint32_t body_len = 1u + cnt * LAB_LUT_ENTRY_WIRE_SZ;
    s5_wr_u32le(out + 0u, 0x53000011u);
    s5_wr_u32le(out + 4u, body_len);
    out[8] = (uint8_t)cnt;

    uint32_t pos = 9u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        const LabLutSlot *s = &st->slots[i];
        uint8_t *e = out + pos;
        for (uint32_t z = 0u; z < LAB_LUT_ENTRY_WIRE_SZ; ++z) e[z] = 0u;
        s5_wr_u16le(e + 0u, (uint16_t)i);                           /* lutId (0..38) */
        if (s->used) {
            lab_copy_str((char *)(e + 2u), 256u, s->name, LAB_LUT_NAME_CAP);
            s5_wr_u16le(e + 258u, s->base_style);                   /* basePhotoStyle */
        } else {
            s5_wr_u16le(e + 258u, 0xFFFFu);                         /* unused slot */
        }
        s5_wr_u16le(e + 260u, LAB_LUT_TYPE_USER);                   /* lutType = 3 (user slot) */
        s5_wr_u16le(e + 262u, 0xFFFFu);                             /* grain */
        s5_wr_u16le(e + 264u, 0xFFFFu);                             /* colorNoise */
        s5_wr_u16le(e + 266u, 0xFFFFu);                             /* sharpness */
        s5_wr_u16le(e + 268u, 0xFFFFu);                             /* noiseReduction */
        s5_wr_u16le(e + 270u, (!s->used || s->visible) ? 1u : 0u);  /* selectable */
        pos += LAB_LUT_ENTRY_WIRE_SZ;
    }
    return pos;
}

/* Build 0x9414 0x53000016 (DisplaySetting): u32 0x53000016, u32 N*4, N x {u16 id, u16 vis} */
static uint32_t lab_lut_build_disp_setting(LabLutState *st, uint8_t *out, uint32_t cap) {
    lab_lut_refresh(st);
    uint32_t cnt = 0u;
    uint32_t pos = 8u;
    for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS && pos + 4u <= cap; ++i) {
        s5_wr_u16le(out + pos + 0u, (uint16_t)i);
        s5_wr_u16le(out + pos + 2u, (!st->slots[i].used || st->slots[i].visible) ? 1u : 0u);
        pos += 4u;
        cnt++;
    }
    s5_wr_u32le(out + 0u, 0x53000016u);
    s5_wr_u32le(out + 4u, cnt * 4u);
    return pos;
}

/* Shared LUT mutation helpers (used by BOTH USB 0x9415 and Wi-Fi HTTPS /lut/... endpoints) */
static void lab_lut_truncate_sd_file(LabLutState *st, const char *fname83) {
    if (!st || !fname83 || !fname83[0] || !st->api) return;
    char path[32];
    lab_lut_make_path(path, fname83);
    /* Prefer real VFS unlink (ABI v3.1) so deleted slots do not leave 0-byte tombstones on SD. */
    if (st->api->struct_size >= (uint32_t)(offsetof(S5CoreApi, file_unlink) + sizeof(st->api->file_unlink)) &&
        st->api->file_unlink && st->api->file_unlink(path) == 0) {
        return;
    }
    if (!st->api->file_open) return;
    uint32_t fd = 0u;
    if (st->api->file_open(path, S5_FOPEN_WRITE, &fd) == 0)
        st->api->file_close(fd);
}

static int lab_lut_rename_slot(LabLutState *st, uint32_t sid, const char *name, uint32_t nlen) {
    if (!st || sid >= LAB_LUT_MAX_SLOTS) return -1;
    lab_lut_refresh(st);
    if (!st->slots[sid].used) return -1;
    lab_copy_str(st->slots[sid].name, LAB_LUT_NAME_CAP, name, nlen);
    lab_lut_save_idx(st);
    return 0;
}

static int lab_lut_fname_in_use(const LabLutState *st, const char *fname83, uint32_t skip_sid) {
    if (!st || !fname83 || !fname83[0]) return 0;
    for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS; ++i) {
        if (i == skip_sid || !st->slots[i].used || !st->slots[i].fname83[0]) continue;
        if (lab_lut_str_eq_ci(st->slots[i].fname83, fname83))
            return 1;
    }
    return 0;
}

static void lab_lut_alloc_unique_fname(const LabLutState *st, uint32_t pref_sid, int is_vlt, char out[16]) {
    lab_lut_make_slot_fname(out, pref_sid, is_vlt);
    if (!lab_lut_fname_in_use(st, out, pref_sid))
        return;
    for (uint32_t cand = 0u; cand < 99u; ++cand) {
        lab_lut_make_slot_fname(out, cand, is_vlt);
        if (!lab_lut_fname_in_use(st, out, pref_sid))
            return;
    }
}

static int lab_lut_delete_slot(LabLutState *st, uint32_t sid) {
    if (!st || sid >= LAB_LUT_MAX_SLOTS) return -1;
    lab_lut_refresh(st);
    if (st->slots[sid].used && st->slots[sid].fname83[0] &&
        !lab_lut_fname_in_use(st, st->slots[sid].fname83, sid)) {
        lab_lut_truncate_sd_file(st, st->slots[sid].fname83);
    }
    st->slots[sid].used       = 0u;
    st->slots[sid].file_size  = 0u;
    st->slots[sid].fname83[0] = '\0';
    st->slots[sid].name[0]    = '\0';
    lab_lut_save_idx(st);
    return 0;
}

static int lab_lut_rearrange_slots(LabLutState *st, uint32_t a, uint32_t b) {
    if (!st || a >= LAB_LUT_MAX_SLOTS || b >= LAB_LUT_MAX_SLOTS) return -1;
    lab_lut_refresh(st);
    if (a != b) {
        /* Official LUMIX Lab C2553l7.java performs insert-shift (not a 2-slot swap) */
        LabLutSlot moved = st->slots[a];
        if (a < b) {
            for (uint32_t i = a; i < b; ++i)
                st->slots[i] = st->slots[i + 1u];
        } else {
            for (uint32_t i = a; i > b; --i)
                st->slots[i] = st->slots[i - 1u];
        }
        st->slots[b] = moved;
        lab_lut_save_idx(st);
    }
    return 0;
}

static int lab_lut_set_vis_slot(LabLutState *st, uint32_t sid, uint8_t visible) {
    if (!st || sid >= LAB_LUT_MAX_SLOTS) return -1;
    lab_lut_refresh(st);
    if (st->slots[sid].used) {
        st->slots[sid].visible = visible ? 1u : 0u;
        lab_lut_save_idx(st);
    }
    return 0;
}

/* Handle 0x9415 LUT SetParamInfo (0x53000013 Rename / 14 Delete / 15 Sort / 16 Visibility) */
static int lab_lut_handle_set_param(LabLutState *st, uint32_t tag, const uint8_t *pay, uint32_t len) {
    if (!st || !pay || len < 8u) return -1;
    uint32_t vlen = s5_rd_u32le(pay + 4u);
    const uint8_t *v = pay + 8u;
    if (vlen > len - 8u) vlen = len - 8u;

    if (tag == 0x53000013u && vlen >= 4u)
        return lab_lut_rename_slot(st, s5_rd_u16le(v), (const char *)(v + 2u), vlen - 2u);
    if (tag == 0x53000014u && vlen >= 2u)
        return lab_lut_delete_slot(st, s5_rd_u16le(v));
    if (tag == 0x53000015u && vlen >= 4u)
        return lab_lut_rearrange_slots(st, s5_rd_u16le(v + 0u), s5_rd_u16le(v + 2u));
    if (tag == 0x53000016u) {
        lab_lut_refresh(st);
        for (uint32_t off = 0u; off + 4u <= vlen; off += 4u) {
            uint16_t sid = s5_rd_u16le(v + off);
            uint16_t vis = s5_rd_u16le(v + off + 2u);
            if (sid < LAB_LUT_MAX_SLOTS && st->slots[sid].used)
                st->slots[sid].visible = vis ? 1u : 0u;
        }
        lab_lut_save_idx(st);
        return 0;
    }
    return -1;
}

static void lab_lut_free_wbuf(LabLutState *st) {
    if (!st) return;
    if (st->up_wbuf && st->api && st->api->heap_free)
        st->api->heap_free(st->up_wbuf);
    st->up_wbuf     = 0;
    st->up_wbuf_cap = 0u;
    st->up_wbuf_len = 0u;
}

static void lab_lut_cancel_upload(LabLutState *st) {
    if (!st) return;
    if (st->up_fd_open && st->api && st->api->file_close) {
        st->api->file_close(st->up_fd);
    }
    lab_lut_free_wbuf(st);
    st->up_fd_open = 0u;
    st->up_pending = 0u;
    st->up_written = 0u;
}

/* 0x9922 LumixLutStartFileData: Param1=slotId, Data=256B raw ASCII name */
static int lab_lut_start_upload(LabLutState *st, uint32_t slot_id, const uint8_t *name_buf, uint32_t len) {
    if (!st || slot_id >= LAB_LUT_MAX_SLOTS) return -1;
    lab_lut_cancel_upload(st); /* Never leak SD FD or 64 KiB heap from an aborted upload */
    lab_lut_refresh(st);
    st->up_pending = 1u;
    st->up_slot    = (uint8_t)slot_id;
    st->up_fd_open = 0u;
    st->up_written = 0u;
    st->up_is_vlt  = 0u;
    lab_copy_str(st->up_name, LAB_LUT_NAME_CAP, (const char *)name_buf, len);
    if (st->up_name[0] == '\0')
        lab_copy_str(st->up_name, LAB_LUT_NAME_CAP, "LabLUT", 6u);
    return 0;
}

static int lab_lut_flush_wbuf(LabLutState *st) {
    if (!st || !st->up_fd_open || st->up_wbuf_len == 0u) return 0;
    if (st->api->file_write(st->up_fd, st->up_wbuf, st->up_wbuf_len) != 0)
        return -1;
    st->up_wbuf_len = 0u;
    return 0;
}

static int lab_lut_upload_chunk(LabLutState *st, const uint8_t *data, uint32_t len, int is_first, int is_last) {
    if (!st || !st->api || !st->up_pending) return -1;
    if (is_first) {
        /* Auto-detect .VLT vs .CUB from file header ("VLT_3D_LUT" vs "LUT_3D_SIZE"/"TITLE") */
        int is_vlt = 0;
        if (data && len >= 10u) {
            for (uint32_t i = 0u; i + 6u < len && i < 64u; ++i) {
                if (data[i] == 'V' && data[i+1] == 'L' && data[i+2] == 'T' && data[i+3] == '_') {
                    is_vlt = 1;
                    break;
                }
            }
        }
        st->up_is_vlt = (uint8_t)is_vlt;
        lab_lut_alloc_unique_fname(st, st->up_slot, is_vlt, st->up_fname83);
        lab_lut_make_path(st->up_path, st->up_fname83);
        if (st->api->file_open(st->up_path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &st->up_fd) != 0) {
            st->up_pending = 0u;
            return -1;
        }
        st->up_fd_open  = 1u;
        st->up_written  = 0u;
        st->up_wbuf_len = 0u;
        if (!st->up_wbuf && st->api->heap_alloc) {
            st->up_wbuf = (uint8_t *)st->api->heap_alloc(LAB_LUT_WBUF_HEAP_SZ, 64u);
            st->up_wbuf_cap = st->up_wbuf ? LAB_LUT_WBUF_HEAP_SZ : 0u;
        }
    }
    if (st->up_fd_open && data && len > 0u) {
        if (st->up_wbuf && st->up_wbuf_cap > 0u) {
            /* Coalesce 512B USB Bulk-OUT packets into 64 KiB DMA-aligned SD writes! */
            uint32_t off = 0u;
            while (off < len) {
                uint32_t room = st->up_wbuf_cap - st->up_wbuf_len;
                uint32_t take = (len - off < room) ? (len - off) : room;
                for (uint32_t i = 0u; i < take; ++i)
                    st->up_wbuf[st->up_wbuf_len + i] = data[off + i];
                st->up_wbuf_len += take;
                off += take;
                if (st->up_wbuf_len >= st->up_wbuf_cap) {
                    if (lab_lut_flush_wbuf(st) != 0) {
                        lab_lut_cancel_upload(st);
                        return -1;
                    }
                }
            }
        } else {
            if (st->api->file_write(st->up_fd, data, len) != 0) {
                lab_lut_cancel_upload(st);
                return -1;
            }
        }
        st->up_written += len;
    }
    if (is_last) {
        if (!st->up_fd_open) {
            lab_lut_cancel_upload(st);
            return -1;
        }
        if (lab_lut_flush_wbuf(st) != 0) {
            lab_lut_cancel_upload(st);
            return -1;
        }
        st->api->file_close(st->up_fd);
        st->up_fd_open = 0u;
        lab_lut_free_wbuf(st);

        LabLutSlot *s = &st->slots[st->up_slot];
        if (s->used && s->fname83[0] &&
            !lab_lut_str_eq_ci(s->fname83, st->up_fname83) &&
            !lab_lut_fname_in_use(st, s->fname83, st->up_slot)) {
            /* Clean up prior file when overwriting a slot with a different extension/name */
            lab_lut_truncate_sd_file(st, s->fname83);
        }
        s->used       = 1u;
        s->visible    = 1u;
        s->is_vlt     = st->up_is_vlt;
        s->base_style = 40u;
        s->file_size  = st->up_written;
        lab_copy_str(s->fname83, sizeof(s->fname83), st->up_fname83, 15u);
        lab_copy_str(s->name, LAB_LUT_NAME_CAP, st->up_name, LAB_LUT_NAME_CAP);
        lab_lut_save_idx(st);
        st->up_pending = 0u;
        st->uploads_ok++;
    }
    return 0;
}

#endif /* S5_LAB_LUT_H */
