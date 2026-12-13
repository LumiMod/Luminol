#ifndef S5_LAB_PREVIEW_H
#define S5_LAB_PREVIEW_H

#include "s5_lab_gallery.h"

/* Both transports use the same bounded, read-only JPEG selection. Only the
 * existing EXIF path populates the small-thumbnail cache. A preview stays
 * on SD and is streamed from its own file descriptor, never from sel_path. */
static inline int lab_wants_preview(const LabGalState *g, uint32_t category) {
    /* Category 1 is the existing gallery request. Treat 2 as detail; the
     * override also covers clients reusing one request for both views. */
    int32_t mode = g->preview_mode;
    return mode == 1 || (mode == 0 && category == 2u);
}

#define LAB_PREVIEW_WINDOW 4096u
typedef struct {
    const S5CoreApi *api;
    uint8_t *buf; /* borrowed from the caller for this synchronous probe */
    uint32_t fd, size, start, used, reads;
} LabPreviewReader;

/* Skip large APP1 MakerNotes with a seek. Bound both the I/O cost and every
 * offset before converting the unsigned file offset to the signed SDK API. */
static const uint8_t *lab_preview_at(LabPreviewReader *r, uint32_t pos, uint32_t len) {
    if (pos > r->size || len > r->size - pos || len > LAB_PREVIEW_WINDOW)
        return 0;
    if (pos >= r->start && pos - r->start <= r->used && len <= r->used - (pos - r->start))
        return r->buf + (pos - r->start);
    if (r->reads >= 12u || r->api->file_seek(r->fd, (int32_t)pos, S5_SEEK_SET) != 0)
        return 0;
    ++r->reads;
    uint32_t want = r->size - pos;
    if (want > LAB_PREVIEW_WINDOW) want = LAB_PREVIEW_WINDOW;
    r->start = pos;
    r->used = r->api->file_read(r->fd, r->buf, want);
    return (r->used >= len && r->used <= want) ? r->buf : 0;
}

static inline uint32_t lab_preview_u32(const uint8_t *p, int le) {
    return le ? s5_rd_u32le(p) : lab_gal_rd_u32be(p);
}

/* MP offsets are relative to the first TIFF byte after "MPF\0". Accept
 * only typed large thumbnails. Ultra HDR may put a gain map in entry 1. */
static int lab_mpf_range(const uint8_t *t, uint32_t n, uint32_t base, uint32_t size,
                         uint32_t *off, uint32_t *len) {
    if (n < 10u || t[0] != t[1] || (t[0] != 'I' && t[0] != 'M')) return 0;
    int le = t[0] == 'I';
    if ((le ? s5_rd_u16le(t + 2u) : lab_gal_rd_u16be(t + 2u)) != 42u) return 0;
    uint32_t dir = lab_preview_u32(t + 4u, le);
    if (dir < 8u || dir > n - 2u) return 0;
    uint32_t count = le ? s5_rd_u16le(t + dir) : lab_gal_rd_u16be(t + dir);
    if (count > 64u || count > (n - dir - 2u) / 12u) return 0;
    uint32_t images = 0u, bytes = 0u, table = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint8_t *e = t + dir + 2u + 12u * i;
        uint16_t tag  = le ? s5_rd_u16le(e) : lab_gal_rd_u16be(e);
        uint16_t kind = le ? s5_rd_u16le(e + 2u) : lab_gal_rd_u16be(e + 2u);
        if (tag == 0xB001u && kind == 4u && lab_preview_u32(e + 4u, le) == 1u)
            images = lab_preview_u32(e + 8u, le);
        if (tag == 0xB002u && kind == 7u) {
            bytes = lab_preview_u32(e + 4u, le);
            table = lab_preview_u32(e + 8u, le);
        }
    }
    if (images < 2u || images > 16u || bytes != 16u * images ||
        table < dir + 2u + 12u * count + 4u || table > n || bytes > n - table)
        return 0;
    uint32_t primary = lab_preview_u32(t + table + 4u, le);
    if (primary < base + n || primary >= size) return 0;
    for (uint32_t i = 1u; i < images; ++i) {
        const uint8_t *entry = t + table + 16u * i;
        uint32_t type = lab_preview_u32(entry, le) & 0x00FFFFFFu;
        if (type != 0x010002u && type != 0x010001u) continue;
        uint32_t rel = lab_preview_u32(entry + 8u, le);
        if (rel > size - base || base + rel < primary) return 0;
        *off = base + rel;
        *len = lab_preview_u32(entry + 4u, le);
        return 1;
    }
    return 0;
}

/* Walk JPEG segments, never byte-search inside EXIF or compressed pixels.
 * For the primary look for its MP Index. For a candidate require a colour
 * SOF and SOS before handing its exact range to the transfer code. */
static int lab_preview_jpeg(LabPreviewReader *r, uint32_t start, uint32_t length,
                            uint32_t *off, uint32_t *len) {
    const uint8_t *p = lab_preview_at(r, start, 2u);
    if (!p || lab_gal_rd_u16be(p) != 0xFFD8u) return 0;
    uint32_t pos = start + 2u, end = start + length;
    int color = 0;
    for (uint32_t i = 0u; i < 64u && pos < end && end - pos >= 4u; ++i) {
        p = lab_preview_at(r, pos, 4u);
        if (!p || p[0] != 0xFFu) break;
        uint8_t marker = p[1];
        if (marker == 0xFFu) { ++pos; continue; }
        if (marker == 0xD9u || marker == 0u) break;
        uint32_t size = lab_gal_rd_u16be(p + 2u);
        pos += 2u;
        if (size < 2u || size > end - pos) break;
        if (marker == 0xDAu) return !off && color && size >= 8u && end - pos > size + 2u;
        if (off && marker == 0xE2u && size >= 16u && size <= LAB_PREVIEW_WINDOW) {
            p = lab_preview_at(r, pos, size);
            if (!p) return 0;
            if (lab_gal_rd_u32be(p + 2u) == 0x4D504600u)
                return lab_mpf_range(p + 6u, size - 6u, pos + 6u, r->size, off, len);
        }
        if (!off && (marker == 0xC0u || marker == 0xC2u)) {
            if (size != 17u) return 0;
            p = lab_preview_at(r, pos, size);
            if (!p || p[2] != 8u || p[7] != 3u) return 0;
            uint32_t h = lab_gal_rd_u16be(p + 3u), w = lab_gal_rd_u16be(p + 5u);
            if (h <= 120u || w <= 160u || h > 8192u || w > 8192u || w*h > 24000000u)
                return 0;
            color = 1;
        }
        pos += size;
    }
    return 0;
}

/* Success transfers ownership of an open fd positioned at the preview's SOI.
 * Failure leaves no open handle and callers can use the original EXIF path. */
static uint32_t lab_open_preview(LabGalState *g, const LabGalItem *it, uint8_t *scratch,
                                 uint32_t *fd) {
    if (!it || it->is_hsp || (it->type != LAB_GAL_TYPE_JPG &&
        it->type != LAB_GAL_TYPE_RAW_JPG && it->type != LAB_GAL_TYPE_RAW)) return 0u;
    const S5CoreApi *api = g->api;
    if (!api || !api->file_open || !api->file_read || !api->file_seek || !api->file_close)
        return 0u;
    int raw = !it->has_jpg && it->has_raw;
    uint32_t size = raw ? it->raw_size : it->jpg_size;
    if (size < 64u || size > 0x7FFFFFFFu) return 0u;
    char path[56];
    lab_gal_build_path(g, path, it, raw);
    LabPreviewReader r = { .api = api, .buf = scratch, .size = size };
    if (api->file_open(path, S5_FOPEN_READ, &r.fd) != 0) return 0u;
    uint32_t off = 0u, len = 0u;
    if (raw) {
        const uint8_t *head = lab_preview_at(&r, 0u, 8u);
        if (head) lab_gal_rw2_jpeg(head, r.used, &off, &len);
    } else if (!lab_preview_jpeg(&r, 0u, size, &off, &len)) {
        goto fallback;
    }
    if (!off || off > size || len < 64u || len > size - off || len > 8u*1024u*1024u ||
        !lab_preview_jpeg(&r, off, len, 0, 0)) goto fallback;
    const uint8_t *tail = lab_preview_at(&r, off + len - 2u, 2u);
    if (!tail || lab_gal_rd_u16be(tail) != 0xFFD9u ||
        api->file_seek(r.fd, (int32_t)off, S5_SEEK_SET) != 0) goto fallback;
    *fd = r.fd;
    return len;
fallback:
    api->file_close(r.fd);
    return 0u;
}

#endif
