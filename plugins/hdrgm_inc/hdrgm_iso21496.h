#ifndef S5_HDRGM_ISO21496_H
#define S5_HDRGM_ISO21496_H

/* ============================================================================
 * ISO/TS 21496-1 + Ultra HDR (hdrgm / GContainer) + CIPA DC-007 MPF Builder
 *
 * 100% Zero-libc, freestanding, -mno-unaligned-access safe C.
 *
 * Produces JPEG metadata that activates native HDR/EDR rendering on:
 *   - iOS 18+ / macOS Sequoia+ (ISO 21496-1 APP2 + MPF)
 *   - Android 14+ / Chrome / Lightroom (Ultra HDR XMP hdrgm + GContainer)
 * While preserving Panasonic DC-S5 native EXIF (160x120 thumb) and MPF
 * (1920x1280 full-screen playback preview) intact.
 * ============================================================================ */

#include <stdint.h>

#define HDRGM_ISO_URN        "urn:iso:std:iso:ts:21496:-1"
#define HDRGM_ISO_URN_LEN    28u /* includes trailing NUL */
#define HDRGM_XMP_HDR        "http://ns.adobe.com/xap/1.0/"
#define HDRGM_XMP_HDR_LEN    29u /* includes trailing NUL */

/* ---- Byte-safe helpers (Zero-libc, Zero unaligned access) ---- */

static inline void hdrgm_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void hdrgm_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline void hdrgm_put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static inline void hdrgm_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint16_t hdrgm_get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t hdrgm_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint16_t hdrgm_get_le16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[1] << 8) | (uint16_t)p[0]);
}

static inline uint32_t hdrgm_get_le32(const uint8_t *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[1] << 8)  | (uint32_t)p[0];
}

static inline uint16_t hdrgm_get_t16(const uint8_t *p, int le) {
    return le ? hdrgm_get_le16(p) : hdrgm_get_be16(p);
}

static inline uint32_t hdrgm_get_t32(const uint8_t *p, int le) {
    return le ? hdrgm_get_le32(p) : hdrgm_get_be32(p);
}

static inline void hdrgm_put_t16(uint8_t *p, uint16_t v, int le) {
    if (le) hdrgm_put_le16(p, v); else hdrgm_put_be16(p, v);
}

static inline void hdrgm_put_t32(uint8_t *p, uint32_t v, int le) {
    if (le) hdrgm_put_le32(p, v); else hdrgm_put_be32(p, v);
}

static inline void hdrgm_byte_copy(uint8_t *dst, const uint8_t *src, uint32_t n) {
    volatile uint8_t *d = dst;
    const uint8_t *s = src;
    for (uint32_t i = 0u; i < n; ++i) d[i] = s[i];
}

static inline int hdrgm_byte_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static inline void hdrgm_buf_app_str(uint8_t *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos < cap) {
        buf[(*pos)++] = (uint8_t)(*s++);
    }
}

static inline void hdrgm_buf_app_u32(uint8_t *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos < cap) buf[(*pos)++] = (uint8_t)'0';
        return;
    }
    while (v > 0u && n < 12u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos < cap) {
        buf[(*pos)++] = (uint8_t)tmp[--n];
    }
}

/* Append Q2 stops value (e.g. 12 -> "3.00", 10 -> "2.50") */
static inline void hdrgm_buf_app_q2(uint8_t *buf, uint32_t *pos, uint32_t cap, uint32_t q2) {
    static const char *const k_frac[4] = { ".00", ".25", ".50", ".75" };
    hdrgm_buf_app_u32(buf, pos, cap, q2 >> 2);
    hdrgm_buf_app_str(buf, pos, cap, k_frac[q2 & 3u]);
}

/* ---- 1. Primary Image ISO 21496-1 Version-Only APP2 Segment (36 bytes) ---- */
static inline uint32_t hdrgm_build_iso_primary_app2(uint8_t *out, uint32_t cap) {
    const uint32_t seg_len = 2u + HDRGM_ISO_URN_LEN + 4u; /* 34 */
    if (!out || cap < 2u + seg_len) return 0u;
    out[0] = 0xFFu;
    out[1] = 0xE2u;
    hdrgm_put_be16(out + 2u, (uint16_t)seg_len);
    hdrgm_byte_copy(out + 4u, (const uint8_t *)HDRGM_ISO_URN, HDRGM_ISO_URN_LEN);
    hdrgm_put_be16(out + 4u + HDRGM_ISO_URN_LEN,      0u); /* minimum_version = 0 */
    hdrgm_put_be16(out + 4u + HDRGM_ISO_URN_LEN + 2u, 0u); /* writer_version  = 0 */
    return 2u + seg_len; /* 36 bytes */
}

/* ---- 2. Gain Map Image ISO 21496-1 Metadata APP2 Segment (93 bytes) ---- */
static inline uint32_t hdrgm_build_iso_gainmap_app2(uint8_t *out, uint32_t cap, uint8_t max_stops_q2) {
    /* Payload: 4B versions + 1B flags + 16B headrooms + 40B channel0 = 61 bytes */
    const uint32_t payload_len = 61u;
    const uint32_t seg_len     = 2u + HDRGM_ISO_URN_LEN + payload_len; /* 91 */
    if (!out || cap < 2u + seg_len) return 0u;
    out[0] = 0xFFu;
    out[1] = 0xE2u;
    hdrgm_put_be16(out + 2u, (uint16_t)seg_len);
    hdrgm_byte_copy(out + 4u, (const uint8_t *)HDRGM_ISO_URN, HDRGM_ISO_URN_LEN);

    uint8_t *p = out + 4u + HDRGM_ISO_URN_LEN;
    hdrgm_put_be16(p + 0u,  0u);              /* minimum_version = 0 */
    hdrgm_put_be16(p + 2u,  0u);              /* writer_version  = 0 */
    p[4] = 0x40u;                             /* single-channel (bit7=0), use_base_colour_space=1 (bit6=1) */
    hdrgm_put_be32(p + 5u,  0u);              /* base_hdr_headroom_num = 0 */
    hdrgm_put_be32(p + 9u,  1u);              /* base_hdr_headroom_den = 1 */
    hdrgm_put_be32(p + 13u, (uint32_t)max_stops_q2); /* alternate_hdr_headroom_num */
    hdrgm_put_be32(p + 17u, 4u);              /* alternate_hdr_headroom_den = 4 */
    /* Channel 0 (luminance gain map) */
    hdrgm_put_be32(p + 21u, 0u);              /* gain_map_min_num = 0 */
    hdrgm_put_be32(p + 25u, 1u);              /* gain_map_min_den = 1 */
    hdrgm_put_be32(p + 29u, (uint32_t)max_stops_q2); /* gain_map_max_num */
    hdrgm_put_be32(p + 33u, 4u);              /* gain_map_max_den = 4 */
    hdrgm_put_be32(p + 37u, 1u);              /* gamma_num = 1 */
    hdrgm_put_be32(p + 41u, 1u);              /* gamma_den = 1 */
    hdrgm_put_be32(p + 45u, 1u);              /* base_offset_num = 1 */
    hdrgm_put_be32(p + 49u, 64u);             /* base_offset_den = 64 (1/64 = 0.015625) */
    hdrgm_put_be32(p + 53u, 1u);              /* alternate_offset_num = 1 */
    hdrgm_put_be32(p + 57u, 64u);             /* alternate_offset_den = 64 */
    return 2u + seg_len; /* 93 bytes */
}

/* ---- 3. Primary Image APP1 XMP (GContainer + hdrgm:Version) ----
 * preview_pad: byte length of Panasonic's native 1920x1280 MPF preview image
 * sitting between primary EOI and the appended Gain Map JPEG (0 if none). */
static inline uint32_t hdrgm_build_primary_xmp_app1(uint8_t *out, uint32_t cap,
                                                    uint32_t preview_pad,
                                                    uint32_t gm_jpeg_len) {
    if (!out || cap < 768u) return 0u;
    uint32_t pos = 4u; /* reserve FF E1 + 2B length */
    hdrgm_byte_copy(out + pos, (const uint8_t *)HDRGM_XMP_HDR, HDRGM_XMP_HDR_LEN);
    pos += HDRGM_XMP_HDR_LEN;

    hdrgm_buf_app_str(out, &pos, cap,
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
        "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description rdf:about=\"\""
        " xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\""
        " xmlns:Container=\"http://ns.google.com/photos/1.0/container/\""
        " xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\""
        " hdrgm:Version=\"1.0\">"
        "<Container:Directory><rdf:Seq>"
        "<rdf:li rdf:parseType=\"Resource\"><Container:Item"
        " Item:Semantic=\"Primary\" Item:Mime=\"image/jpeg\"");
    if (preview_pad > 0u) {
        hdrgm_buf_app_str(out, &pos, cap, " Item:Padding=\"");
        hdrgm_buf_app_u32(out, &pos, cap, preview_pad);
        hdrgm_buf_app_str(out, &pos, cap, "\"");
    }
    hdrgm_buf_app_str(out, &pos, cap,
        "/></rdf:li>"
        "<rdf:li rdf:parseType=\"Resource\"><Container:Item"
        " Item:Semantic=\"GainMap\" Item:Mime=\"image/jpeg\" Item:Length=\"");
    hdrgm_buf_app_u32(out, &pos, cap, gm_jpeg_len);
    hdrgm_buf_app_str(out, &pos, cap,
        "\"/></rdf:li>"
        "</rdf:Seq></Container:Directory>"
        "</rdf:Description></rdf:RDF></x:xmpmeta>");

    if (pos >= cap || (pos - 2u) > 65535u) return 0u;
    out[0] = 0xFFu;
    out[1] = 0xE1u;
    hdrgm_put_be16(out + 2u, (uint16_t)(pos - 2u));
    return pos;
}

/* ---- 4. Gain Map Image APP1 XMP (Ultra HDR hdrgm parameters) ---- */
static inline uint32_t hdrgm_build_gainmap_xmp_app1(uint8_t *out, uint32_t cap,
                                                    uint8_t max_stops_q2) {
    if (!out || cap < 640u) return 0u;
    uint32_t pos = 4u;
    hdrgm_byte_copy(out + pos, (const uint8_t *)HDRGM_XMP_HDR, HDRGM_XMP_HDR_LEN);
    pos += HDRGM_XMP_HDR_LEN;

    hdrgm_buf_app_str(out, &pos, cap,
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
        "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description rdf:about=\"\""
        " xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\""
        " hdrgm:Version=\"1.0\""
        " hdrgm:GainMapMin=\"0.00\""
        " hdrgm:GainMapMax=\"");
    hdrgm_buf_app_q2(out, &pos, cap, max_stops_q2);
    hdrgm_buf_app_str(out, &pos, cap,
        "\" hdrgm:Gamma=\"1.00\""
        " hdrgm:OffsetSDR=\"0.015625\""
        " hdrgm:OffsetHDR=\"0.015625\""
        " hdrgm:HDRCapacityMin=\"0.00\""
        " hdrgm:HDRCapacityMax=\"");
    hdrgm_buf_app_q2(out, &pos, cap, max_stops_q2);
    hdrgm_buf_app_str(out, &pos, cap,
        "\" hdrgm:BaseRenditionIsHDR=\"False\"/>"
        "</rdf:RDF></x:xmpmeta>");

    if (pos >= cap || (pos - 2u) > 65535u) return 0u;
    out[0] = 0xFFu;
    out[1] = 0xE1u;
    hdrgm_put_be16(out + 2u, (uint16_t)(pos - 2u));
    return pos;
}

/* ---- 5. Panasonic JPEG Header / MPF Scanner & Rewriter ---- */

typedef struct {
    uint32_t insert_pos;      /* Byte offset in orig JPEG where new XMP+ISO segments go (after MPF or after APP0/APP1) */
    uint32_t mpf_seg_pos;     /* Byte offset of FF E2 MPF segment (0 if absent) */
    uint32_t mpf_seg_len;     /* Full segment length including FF E2 + 2B len */
    uint32_t mpf_tiff_pos;    /* Byte offset of MPF TIFF header ('II'/'MM') */
    uint32_t mpf_num_imgs;    /* Original NumberOfImages in MPF (typically 2 on DC-S5) */
    uint32_t mpf_primary_sz;  /* Original primary image byte size from MPF[0] */
    uint32_t mpf_preview_sz;  /* Original preview image byte size from MPF[1] (if any) */
    uint32_t mpf_preview_off; /* Original preview offset relative to mpf_tiff_pos */
    uint8_t  has_mpf;         /* 1 if original APP2 MPF segment found */
    uint8_t  mpf_le;          /* 1 if MPF TIFF is little-endian ('II'), 0 if big-endian ('MM') */
    uint8_t  already_hdrgm;   /* 1 if ISO 21496-1 URN already present (idempotency guard) */
    uint8_t  valid_jpeg;      /* 1 if valid SOI..SOS header scanned */
} HdrGmJpegInfo;

/* Scan up to header_len bytes (typically first 64 KiB) of a JPEG file. */
static inline int hdrgm_scan_jpeg_header(const uint8_t *hdr, uint32_t hdr_len, HdrGmJpegInfo *info) {
    if (!hdr || !info || hdr_len < 4u) return -1;
    volatile uint8_t *zp = (volatile uint8_t *)info;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*info); ++i)
        zp[i] = 0u;

    if (hdr[0] != 0xFFu || hdr[1] != 0xD8u) return -1;
    info->insert_pos = 2u;

    uint32_t pos = 2u;
    while (pos + 4u <= hdr_len) {
        if (hdr[pos] != 0xFFu) break;
        uint32_t seg_start = pos; /* Record before skipping repeated 0xFF fill bytes */
        while (pos < hdr_len && hdr[pos] == 0xFFu) pos++;
        if (pos >= hdr_len) break;
        uint8_t marker = hdr[pos++];

        if (marker == 0xDAu) { /* SOS: end of header segments */
            info->valid_jpeg = 1u;
            return 0;
        }
        if (marker == 0xD9u || marker == 0x00u) break;
        if (marker >= 0xD0u && marker <= 0xD7u) continue;
        if (pos + 2u > hdr_len) break;

        uint16_t len_field = hdrgm_get_be16(hdr + pos);
        if (len_field < 2u || (uint32_t)len_field > hdr_len - pos) break;
        uint32_t seg_end = pos + (uint32_t)len_field;
        const uint8_t *payload = hdr + pos + 2u;
        uint32_t pay_len = (uint32_t)len_field - 2u;

        /* Track safe insertion point right after APP0/APP1/APP2 segments */
        if (marker >= 0xE0u && marker <= 0xEFu) {
            info->insert_pos = seg_end;
        }

        /* Idempotency check: ISO 21496-1 URN in APP2 */
        if (marker == 0xE2u && pay_len >= HDRGM_ISO_URN_LEN &&
            hdrgm_byte_eq(payload, (const uint8_t *)HDRGM_ISO_URN, HDRGM_ISO_URN_LEN)) {
            info->already_hdrgm = 1u;
        }

        /* Panasonic / CIPA DC-007 MPF segment: APP2 starting with "MPF\0" */
        if (marker == 0xE2u && !info->has_mpf && pay_len >= 16u &&
            payload[0] == 'M' && payload[1] == 'P' && payload[2] == 'F' && payload[3] == 0x00u) {
            const uint8_t *tiff = payload + 4u;
            uint32_t tiff_len = pay_len - 4u;
            int le = (tiff[0] == 'I' && tiff[1] == 'I') ? 1 :
                     (tiff[0] == 'M' && tiff[1] == 'M') ? 0 : -1;
            if (le >= 0 && hdrgm_get_t16(tiff + 2u, le) == 42u) {
                uint32_t ifd_off = hdrgm_get_t32(tiff + 4u, le);
                if (ifd_off <= tiff_len && (tiff_len - ifd_off) >= 2u) {
                    uint16_t cnt = hdrgm_get_t16(tiff + ifd_off, le);
                    if (cnt > 64u) cnt = 64u;
                    uint32_t num_imgs = 0u;
                    uint32_t entry_off = 0u;
                    uint32_t entry_cnt = 0u;
                    uint32_t entries_base = ifd_off + 2u;
                    for (uint16_t e = 0u; e < cnt; ++e) {
                        uint32_t e_rel = (uint32_t)e * 12u;
                        if (entries_base > tiff_len || (tiff_len - entries_base) < e_rel + 12u) break;
                        uint32_t epos = entries_base + e_rel;
                        uint16_t tag = hdrgm_get_t16(tiff + epos, le);
                        if (tag == 0xB001u) {
                            num_imgs = hdrgm_get_t32(tiff + epos + 8u, le);
                        } else if (tag == 0xB002u) {
                            entry_cnt = hdrgm_get_t32(tiff + epos + 4u, le);
                            entry_off = hdrgm_get_t32(tiff + epos + 8u, le);
                        }
                    }
                    if (num_imgs >= 1u && num_imgs <= 16u) {
                        uint32_t need_bytes = num_imgs * 16u;
                        if (entry_cnt >= need_bytes &&
                            entry_off <= tiff_len &&
                            (tiff_len - entry_off) >= need_bytes) {
                            info->has_mpf      = 1u;
                            info->mpf_le       = (uint8_t)le;
                            info->mpf_seg_pos  = seg_start;
                            info->mpf_seg_len  = seg_end - seg_start;
                            info->mpf_tiff_pos = (uint32_t)(payload - hdr) + 4u; /* Exact TIFF header offset */
                            info->mpf_num_imgs = num_imgs;
                            info->mpf_primary_sz = hdrgm_get_t32(tiff + entry_off + 4u, le);
                            if (num_imgs >= 2u) {
                                info->mpf_preview_sz  = hdrgm_get_t32(tiff + entry_off + 16u + 4u, le);
                                info->mpf_preview_off = hdrgm_get_t32(tiff + entry_off + 16u + 8u, le);
                            }
                        }
                    }
                }
            }
        }
        pos = seg_end;
    }
    return -1;
}

/* Build a clean CIPA DC-007 MPF APP2 segment (either upgrading Panasonic's 2-image MPF
 * to 3 images [Primary + Preview + GainMap], or creating a 2-image MPF [Primary + GainMap]).
 *
 * Returns total bytes written (including FF E2 + 2B length), or 0 on error. */
static inline uint32_t hdrgm_build_mpf_app2(uint8_t *out, uint32_t cap,
                                            int le,
                                            uint32_t primary_size,
                                            uint32_t preview_size,
                                            uint32_t preview_rel_off,
                                            uint32_t gm_size,
                                            uint32_t gm_rel_off) {
    uint32_t n_imgs = (preview_size > 0u) ? 3u : 2u;
    /* TIFF layout:
     *   0..7   : TIFF header (8 B)
     *   8..9   : IFD0 entry count = 3 (2 B)
     *  10..45  : 3 IFD entries (36 B): 0xB000 Version, 0xB001 NumImages, 0xB002 MPEntry
     *  46..49  : Next IFD offset = 0 (4 B)
     *  50..    : MPEntry array (n_imgs * 16 B) */
    uint32_t tiff_sz = 50u + n_imgs * 16u;
    uint32_t seg_len = 2u + 4u + tiff_sz; /* len_field(2) + "MPF\0"(4) + tiff */
    if (!out || cap < 2u + seg_len) return 0u;

    out[0] = 0xFFu;
    out[1] = 0xE2u;
    hdrgm_put_be16(out + 2u, (uint16_t)seg_len);
    out[4] = 'M'; out[5] = 'P'; out[6] = 'F'; out[7] = 0x00u;

    uint8_t *t = out + 8u;
    if (le) { t[0] = 'I'; t[1] = 'I'; } else { t[0] = 'M'; t[1] = 'M'; }
    hdrgm_put_t16(t + 2u, 42u, le);
    hdrgm_put_t32(t + 4u, 8u,  le); /* IFD0 at offset 8 */

    hdrgm_put_t16(t + 8u, 3u, le);  /* 3 tags */

    /* Tag 0: 0xB000 MPFVersion = "0100" (UNDEFINED, count 4) */
    hdrgm_put_t16(t + 10u, 0xB000u, le);
    hdrgm_put_t16(t + 12u, 7u, le);
    hdrgm_put_t32(t + 14u, 4u, le);
    t[18] = '0'; t[19] = '1'; t[20] = '0'; t[21] = '0';

    /* Tag 1: 0xB001 NumberOfImages (LONG, count 1) */
    hdrgm_put_t16(t + 22u, 0xB001u, le);
    hdrgm_put_t16(t + 24u, 4u, le);
    hdrgm_put_t32(t + 26u, 1u, le);
    hdrgm_put_t32(t + 30u, n_imgs, le);

    /* Tag 2: 0xB002 MPEntry (UNDEFINED, count n_imgs * 16, offset 50) */
    hdrgm_put_t16(t + 34u, 0xB002u, le);
    hdrgm_put_t16(t + 36u, 7u, le);
    hdrgm_put_t32(t + 38u, n_imgs * 16u, le);
    hdrgm_put_t32(t + 42u, 50u, le);

    hdrgm_put_t32(t + 46u, 0u, le); /* Next IFD = 0 */

    /* Entry 0: Primary Image (type 0x030000, offset always 0) */
    uint8_t *e = t + 50u;
    hdrgm_put_t32(e + 0u,  0x00030000u, le);
    hdrgm_put_t32(e + 4u,  primary_size, le);
    hdrgm_put_t32(e + 8u,  0u, le);
    hdrgm_put_t32(e + 12u, 0u, le);
    e += 16u;

    /* Entry 1 (optional): Panasonic native Full-HD Preview (type 0x010002) */
    if (preview_size > 0u) {
        hdrgm_put_t32(e + 0u,  0x00010002u, le);
        hdrgm_put_t32(e + 4u,  preview_size, le);
        hdrgm_put_t32(e + 8u,  preview_rel_off, le);
        hdrgm_put_t32(e + 12u, 0u, le);
        e += 16u;
    }

    /* Last Entry: Gain Map Image (type 0x000000 Undefined / Gain Map per ISO 21496-1) */
    hdrgm_put_t32(e + 0u,  0x00000000u, le);
    hdrgm_put_t32(e + 4u,  gm_size, le);
    hdrgm_put_t32(e + 8u,  gm_rel_off, le);
    hdrgm_put_t32(e + 12u, 0u, le);

    return 2u + seg_len;
}

#endif /* S5_HDRGM_ISO21496_H */
