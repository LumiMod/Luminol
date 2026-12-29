#ifndef S5_GAL_EXIF_H
#define S5_GAL_EXIF_H

/* ============================================================================
 * s5_gal_exif.h — Zero-Libm Fast EXIF + GPS + Thumbnail + RW2 Preview Parser
 *
 * Parses Panasonic DC-S5 .JPG/.HSP (APP1 EXIF) and .RW2 (Panasonic TIFF 0x0055
 * + JpgFromRaw tag 0x002E) in a single pass with strict bounds checking and
 * tiny stack footprint (< 256 B per function).
 *
 * Extracts:
 *   1. Exposure parameters (Shutter, Aperture, ISO, Focal Length, 35mm eq, EV,
 *      Metering, WB, Program, Flash, ColorSpace, Width/Height, Orientation)
 *   2. Camera Model, Lens Model, DateTimeOriginal, OffsetTimeOriginal
 *   3. Exact WGS-84 GPS Latitude / Longitude (signed 1e-7 deg), Altitude (cm),
 *      and GPS UTC timestamp (pure 64-bit integer math, 0 libm calls)
 *   4. EXIF IFD1 thumbnail range (offset, length)
 *   5. RW2 embedded JpgFromRaw preview JPEG range (offset, length)
 * ============================================================================ */

#include <stdint.h>
#include "s5_gal_proto.h"

static inline uint16_t gal_ex_u16(const uint8_t *p, int le) {
    return le ? (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8))
              : (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t gal_ex_u32(const uint8_t *p, int le) {
    return le ? ((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24))
              : (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                 ((uint32_t)p[2] << 8)  | (uint32_t)p[3]);
}

static inline uint32_t gal_ex_short_or_long(const uint8_t *ep, int le, uint16_t typ) {
    if (typ == 3u) return (uint32_t)gal_ex_u16(ep + 8u, le);
    if (typ == 4u) return gal_ex_u32(ep + 8u, le);
    if (typ == 1u) return (uint32_t)ep[8];
    return 0u;
}

static void gal_ex_copy_ascii(char *dst, uint32_t cap,
                              const uint8_t *buf, uint32_t buf_len,
                              uint32_t tiff, const uint8_t *ep, int le) {
    uint32_t cnt = gal_ex_u32(ep + 4u, le);
    if (cnt == 0u || cap == 0u) return;
    const uint8_t *src = 0;
    uint32_t avail = 0u;
    if (cnt <= 4u) {
        src = ep + 8u;
        avail = cnt;
    } else {
        uint32_t rel = gal_ex_u32(ep + 8u, le);
        if (rel > buf_len || tiff > buf_len - rel) return;
        uint32_t off = tiff + rel;
        src = buf + off;
        avail = buf_len - off;
        if (cnt < avail) avail = cnt;
    }
    uint32_t out_n = 0u;
    for (uint32_t i = 0u; i < avail && out_n + 1u < cap; ++i) {
        uint8_t c = src[i];
        if (c == 0u) break;
        if (c >= 0x20u && c <= 0x7Eu) dst[out_n++] = (char)c;
    }
    while (out_n > 0u && dst[out_n - 1u] == ' ') out_n--;
    dst[out_n] = '\0';
}

static int gal_ex_read_rat(const uint8_t *buf, uint32_t buf_len,
                           uint32_t tiff, const uint8_t *ep, int le,
                           uint32_t *out_num, uint32_t *out_den) {
    uint32_t rel = gal_ex_u32(ep + 8u, le);
    if (rel > buf_len || tiff > buf_len - rel) return 0;
    uint32_t off = tiff + rel;
    if (off > buf_len || buf_len - off < 8u) return 0;
    *out_num = gal_ex_u32(buf + off, le);
    *out_den = gal_ex_u32(buf + off + 4u, le);
    return (*out_den != 0u) ? 1 : 0;
}

/* Freestanding 64-bit unsigned division (avoids __aeabi_uldivmod under -nostdlib) */
static uint64_t gal_ex_udiv64(uint64_t num, uint64_t den) {
    if (den == 0ULL) return 0ULL;
    if (num < den) return 0ULL;
    uint64_t q = 0ULL, r = 0ULL;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((num >> i) & 1ULL);
        if (r >= den) {
            r -= den;
            q |= (1ULL << i);
        }
    }
    return q;
}

static int gal_ex_read_dms_1e7(const uint8_t *buf, uint32_t buf_len,
                               uint32_t tiff, const uint8_t *ep, int le,
                               int32_t *out_1e7) {
    uint32_t cnt = gal_ex_u32(ep + 4u, le);
    if (cnt < 3u) return 0;
    uint32_t rel = gal_ex_u32(ep + 8u, le);
    if (rel > buf_len || tiff > buf_len - rel) return 0;
    uint32_t off = tiff + rel;
    if (off > buf_len || buf_len - off < 24u) return 0;

    uint32_t d_n = gal_ex_u32(buf + off + 0u,  le);
    uint32_t d_d = gal_ex_u32(buf + off + 4u,  le);
    uint32_t m_n = gal_ex_u32(buf + off + 8u,  le);
    uint32_t m_d = gal_ex_u32(buf + off + 12u, le);
    uint32_t s_n = gal_ex_u32(buf + off + 16u, le);
    uint32_t s_d = gal_ex_u32(buf + off + 20u, le);
    if (d_d == 0u || m_d == 0u || s_d == 0u) return 0;

    /* Pure 64-bit integer conversion: deg*1e7 + min*1e7/60 + sec*1e7/3600 */
    uint64_t deg_part = gal_ex_udiv64((uint64_t)d_n * 10000000ULL + (uint64_t)(d_d / 2u), (uint64_t)d_d);
    uint64_t min_den  = (uint64_t)m_d * 60ULL;
    uint64_t min_part = gal_ex_udiv64((uint64_t)m_n * 10000000ULL + (min_den / 2ULL), min_den);
    uint64_t sec_den  = (uint64_t)s_d * 3600ULL;
    uint64_t sec_part = gal_ex_udiv64((uint64_t)s_n * 10000000ULL + (sec_den / 2ULL), sec_den);
    uint64_t total = deg_part + min_part + sec_part;
    if (total > 1800000000ULL) return 0;
    *out_1e7 = (int32_t)total;
    return 1;
}

static void gal_ex_parse_gps_ifd(const uint8_t *buf, uint32_t n,
                                 uint32_t tiff, uint32_t gps_rel, int le,
                                 S5GalExifInfo *out) {
    if (gps_rel == 0u || gps_rel > n || tiff > n - gps_rel) return;
    uint32_t ifd = tiff + gps_rel;
    if (ifd >= n || n - ifd < 2u) return;
    uint32_t cnt = gal_ex_u16(buf + ifd, le);
    uint32_t max_k = (n - ifd - 2u) / 12u;
    if (cnt > max_k) cnt = max_k;
    if (cnt > 64u) cnt = 64u;

    char lat_ref = 'N', lon_ref = 'E';
    uint8_t alt_ref = 0u;
    int32_t lat_val = 0, lon_val = 0;
    int has_lat = 0, has_lon = 0, has_alt = 0;
    uint32_t alt_num = 0u, alt_den = 1u;

    for (uint32_t k = 0u; k < cnt; ++k) {
        const uint8_t *ep = buf + ifd + 2u + k * 12u;
        uint16_t tag = gal_ex_u16(ep, le);
        uint16_t typ = gal_ex_u16(ep + 2u, le);
        if (tag == 0x0001u && typ == 2u) {
            lat_ref = (char)ep[8];
        } else if (tag == 0x0002u && typ == 5u) {
            has_lat = gal_ex_read_dms_1e7(buf, n, tiff, ep, le, &lat_val);
        } else if (tag == 0x0003u && typ == 2u) {
            lon_ref = (char)ep[8];
        } else if (tag == 0x0004u && typ == 5u) {
            has_lon = gal_ex_read_dms_1e7(buf, n, tiff, ep, le, &lon_val);
        } else if (tag == 0x0005u) {
            alt_ref = ep[8];
        } else if (tag == 0x0006u && typ == 5u) {
            has_alt = gal_ex_read_rat(buf, n, tiff, ep, le, &alt_num, &alt_den);
        } else if (tag == 0x0007u && typ == 5u && gal_ex_u32(ep + 4u, le) >= 3u) {
            /* GPSTimeStamp: 3 rationals [H, M, S] */
            uint32_t rel = gal_ex_u32(ep + 8u, le);
            if (rel <= n && tiff <= n - rel) {
                uint32_t off = tiff + rel;
                if (n - off >= 24u) {
                    uint32_t hn = gal_ex_u32(buf + off + 0u,  le), hd = gal_ex_u32(buf + off + 4u,  le);
                    uint32_t mn = gal_ex_u32(buf + off + 8u,  le), md = gal_ex_u32(buf + off + 12u, le);
                    uint32_t sn = gal_ex_u32(buf + off + 16u, le), sd = gal_ex_u32(buf + off + 20u, le);
                    if (hd && md && sd) {
                        uint32_t hh = hn / hd, mm = mn / md, ss = sn / sd;
                        if (hh <= 23u && mm <= 59u && ss <= 60u) {
                            out->gps_hour   = (uint8_t)hh;
                            out->gps_minute = (uint8_t)mm;
                            out->gps_second = (uint8_t)(ss > 59u ? 59u : ss);
                            out->flags |= GAL_EXIF_F_HAS_GPS_TIME;
                        }
                    }
                }
            }
        } else if (tag == 0x001Du && typ == 2u) {
            char ds[16];
            for (uint32_t zi = 0u; zi < (uint32_t)sizeof(ds); ++zi) ds[zi] = '\0';
            gal_ex_copy_ascii(ds, sizeof(ds), buf, n, tiff, ep, le);
            int digits_ok = (ds[4] == ':' && ds[7] == ':');
            static const uint8_t k_dpos[8] = { 0u, 1u, 2u, 3u, 5u, 6u, 8u, 9u };
            for (uint32_t di = 0u; di < 8u && digits_ok; ++di) {
                char c = ds[k_dpos[di]];
                if (c < '0' || c > '9') digits_ok = 0;
            }
            if (digits_ok) {
                uint16_t y = (uint16_t)((ds[0]-'0')*1000 + (ds[1]-'0')*100 + (ds[2]-'0')*10 + (ds[3]-'0'));
                uint8_t  m = (uint8_t)((ds[5]-'0')*10 + (ds[6]-'0'));
                uint8_t  d = (uint8_t)((ds[8]-'0')*10 + (ds[9]-'0'));
                if (y >= 1980u && y <= 2099u && m >= 1u && m <= 12u && d >= 1u && d <= 31u) {
                    out->gps_year  = y;
                    out->gps_month = m;
                    out->gps_day   = d;
                }
            }
        }
    }

    if (has_lat && has_lon && !(lat_val == 0 && lon_val == 0)) {
        if (lat_ref == 'S' || lat_ref == 's') lat_val = -lat_val;
        if (lon_ref == 'W' || lon_ref == 'w') lon_val = -lon_val;
        if (lat_val >= -900000000 && lat_val <= 900000000 &&
            lon_val >= -1800000000 && lon_val <= 1800000000) {
            out->lat_1e7 = lat_val;
            out->lon_1e7 = lon_val;
            out->flags  |= GAL_EXIF_F_HAS_GPS;
        }
    }
    if (has_alt && alt_den > 0u) {
        uint64_t cm = gal_ex_udiv64((uint64_t)alt_num * 100ULL + (uint64_t)(alt_den / 2u), (uint64_t)alt_den);
        if (cm <= 3000000ULL) {
            int32_t signed_cm = (int32_t)cm;
            if (alt_ref == 1u) signed_cm = -signed_cm;
            out->alt_cm = signed_cm;
            out->flags |= GAL_EXIF_F_HAS_ALT;
        }
    }
}

static void gal_ex_parse_exif_subifd(const uint8_t *buf, uint32_t n,
                                     uint32_t tiff, uint32_t exif_rel, int le,
                                     S5GalExifInfo *out) {
    if (exif_rel == 0u || exif_rel > n || tiff > n - exif_rel) return;
    uint32_t ifd = tiff + exif_rel;
    if (ifd >= n || n - ifd < 2u) return;
    uint32_t cnt = gal_ex_u16(buf + ifd, le);
    uint32_t max_k = (n - ifd - 2u) / 12u;
    if (cnt > max_k) cnt = max_k;
    if (cnt > 128u) cnt = 128u;

    for (uint32_t k = 0u; k < cnt; ++k) {
        const uint8_t *ep = buf + ifd + 2u + k * 12u;
        uint16_t tag = gal_ex_u16(ep, le);
        uint16_t typ = gal_ex_u16(ep + 2u, le);
        uint32_t rn = 0u, rd = 0u;
        switch (tag) {
            case 0x829Au: /* ExposureTime */
                if (typ == 5u && gal_ex_read_rat(buf, n, tiff, ep, le, &rn, &rd)) {
                    out->exposure_num = rn;
                    out->exposure_den = rd;
                }
                break;
            case 0x829Du: /* FNumber */
                if (typ == 5u && gal_ex_read_rat(buf, n, tiff, ep, le, &rn, &rd)) {
                    out->fnumber_num = rn;
                    out->fnumber_den = rd;
                }
                break;
            case 0x8822u: /* ExposureProgram */
                out->exposure_prog = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0x8827u: /* ISOSpeedRatings */
                out->iso = gal_ex_short_or_long(ep, le, typ);
                break;
            case 0x9003u: /* DateTimeOriginal */
                if (typ == 2u) gal_ex_copy_ascii(out->date_taken, sizeof(out->date_taken), buf, n, tiff, ep, le);
                break;
            case 0x9011u: /* OffsetTimeOriginal */
            case 0x9010u: /* OffsetTime fallback */
                if (typ == 2u && out->offset_time[0] == '\0')
                    gal_ex_copy_ascii(out->offset_time, sizeof(out->offset_time), buf, n, tiff, ep, le);
                break;
            case 0x9204u: /* ExposureBiasValue (SRATIONAL) */
                if (typ == 10u && gal_ex_read_rat(buf, n, tiff, ep, le, &rn, &rd)) {
                    out->ev_bias_num = (int32_t)rn;
                    out->ev_bias_den = rd;
                }
                break;
            case 0x9207u: /* MeteringMode */
                out->metering_mode = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0x9209u: /* Flash */
                out->flash = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0x920Au: /* FocalLength */
                if (typ == 5u && gal_ex_read_rat(buf, n, tiff, ep, le, &rn, &rd)) {
                    out->focal_num = rn;
                    out->focal_den = rd;
                }
                break;
            case 0xA001u: /* ColorSpace */
                out->color_space = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0xA002u: /* PixelXDimension */
                if (out->width == 0u) out->width = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0xA003u: /* PixelYDimension */
                if (out->height == 0u) out->height = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0xA403u: /* WhiteBalance */
                out->white_balance = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0xA405u: /* FocalLengthIn35mmFilm */
                out->focal_35mm = (uint16_t)gal_ex_short_or_long(ep, le, typ);
                break;
            case 0xA434u: /* LensModel */
                if (typ == 2u) {
                    gal_ex_copy_ascii(out->lens_model, sizeof(out->lens_model), buf, n, tiff, ep, le);
                    if (out->lens_model[0] != '\0') out->flags |= GAL_EXIF_F_HAS_LENS;
                }
                break;
            default:
                break;
        }
    }
}

/* Parse a TIFF header starting at buf[tiff..n-1] (standard EXIF 0x002A or Panasonic RW2 0x0055).
 * Optionally also returns IFD1 thumbnail range (relative to buf[0]) and RW2 JpgFromRaw range. */
static int gal_ex_parse_tiff(const uint8_t *buf, uint32_t n, uint32_t tiff,
                             S5GalExifInfo *out,
                             uint32_t *out_thumb_off, uint32_t *out_thumb_len,
                             uint32_t *out_jfr_off,   uint32_t *out_jfr_len) {
    if (!buf || tiff >= n || n - tiff < 8u) return 0;
    int le = (buf[tiff] == 'I' && buf[tiff + 1u] == 'I');
    int be = (buf[tiff] == 'M' && buf[tiff + 1u] == 'M');
    if (!le && !be) return 0;
    uint16_t tmagic = gal_ex_u16(buf + tiff + 2u, le);
    if (tmagic != 0x002Au && tmagic != 0x0055u) return 0;

    uint32_t ifd0_rel = gal_ex_u32(buf + tiff + 4u, le);
    if (ifd0_rel > n - tiff || n - (tiff + ifd0_rel) < 2u) return 0;
    uint32_t ifd0 = tiff + ifd0_rel;
    uint32_t cnt0 = gal_ex_u16(buf + ifd0, le);
    uint32_t max_k = (n - ifd0 - 2u) / 12u;
    if (cnt0 > max_k) cnt0 = max_k;
    if (cnt0 > 128u) cnt0 = 128u;

    uint32_t exif_rel = 0u, gps_rel = 0u;
    for (uint32_t k = 0u; k < cnt0; ++k) {
        const uint8_t *ep = buf + ifd0 + 2u + k * 12u;
        uint16_t tag = gal_ex_u16(ep, le);
        uint16_t typ = gal_ex_u16(ep + 2u, le);
        if (tag == 0x0110u && typ == 2u && out) {
            gal_ex_copy_ascii(out->camera_model, sizeof(out->camera_model), buf, n, tiff, ep, le);
        } else if (tag == 0x0112u && out) {
            uint16_t ori = (uint16_t)gal_ex_short_or_long(ep, le, typ);
            if (ori >= 1u && ori <= 8u) out->orientation = ori;
        } else if (tag == 0x010Eu && typ == 2u && out) {
            gal_ex_copy_ascii(out->image_desc, sizeof(out->image_desc), buf, n, tiff, ep, le);
            if (out->image_desc[0] != '\0') out->flags |= GAL_EXIF_F_HAS_DESC;
        } else if (tag == 0x0131u && typ == 2u && out) {
            gal_ex_copy_ascii(out->software, sizeof(out->software), buf, n, tiff, ep, le);
            if (out->software[0] != '\0') out->flags |= GAL_EXIF_F_HAS_SW;
        } else if (tag == 0x0132u && typ == 2u && out && out->date_taken[0] == '\0') {
            gal_ex_copy_ascii(out->date_taken, sizeof(out->date_taken), buf, n, tiff, ep, le);
        } else if (tag == 0x0002u && tmagic == 0x0055u && out && out->width == 0u) {
            out->width = (uint16_t)gal_ex_short_or_long(ep, le, typ);
        } else if (tag == 0x0003u && tmagic == 0x0055u && out && out->height == 0u) {
            out->height = (uint16_t)gal_ex_short_or_long(ep, le, typ);
        } else if (tag == 0x002Eu && tmagic == 0x0055u) {
            uint32_t jlen = gal_ex_u32(ep + 4u, le);
            uint32_t joff = gal_ex_u32(ep + 8u, le);
            if (joff > 0u && jlen >= 1024u && joff <= 0x7FFFFFFFu - tiff) {
                if (out_jfr_off) *out_jfr_off = tiff + joff;
                if (out_jfr_len) *out_jfr_len = jlen;
            }
        } else if (tag == 0x8769u) {
            exif_rel = gal_ex_u32(ep + 8u, le);
        } else if (tag == 0x8825u) {
            gps_rel = gal_ex_u32(ep + 8u, le);
        }
    }

    if (out) {
        out->flags |= GAL_EXIF_F_VALID;
        if (out->schema_ver == 0u) out->schema_ver = GAL_EXIF_SCHEMA_VER;
        if (exif_rel) gal_ex_parse_exif_subifd(buf, n, tiff, exif_rel, le, out);
        if (gps_rel)  gal_ex_parse_gps_ifd(buf, n, tiff, gps_rel, le, out);
    }

    /* Check IFD1 thumbnail pointer right after IFD0 entries */
    uint32_t next_off_pos = ifd0 + 2u + cnt0 * 12u;
    if ((out_thumb_off || out_thumb_len) && next_off_pos <= n && n - next_off_pos >= 4u) {
        uint32_t ifd1_rel = gal_ex_u32(buf + next_off_pos, le);
        if (ifd1_rel > 0u && ifd1_rel <= n - tiff && n - (tiff + ifd1_rel) >= 2u) {
            uint32_t ifd1 = tiff + ifd1_rel;
            uint32_t cnt1 = gal_ex_u16(buf + ifd1, le);
            uint32_t max1 = (n - ifd1 - 2u) / 12u;
            if (cnt1 > max1) cnt1 = max1;
            if (cnt1 > 64u) cnt1 = 64u;
            uint32_t toff = 0u, tlen = 0u;
            for (uint32_t k = 0u; k < cnt1; ++k) {
                const uint8_t *ep = buf + ifd1 + 2u + k * 12u;
                uint16_t tag = gal_ex_u16(ep, le);
                uint16_t typ = gal_ex_u16(ep + 2u, le);
                uint32_t val = gal_ex_short_or_long(ep, le, typ);
                if (tag == 0x0201u && val <= 0x7FFFFFFFu - tiff) toff = tiff + val;
                else if (tag == 0x0202u) tlen = val;
            }
            if (toff > 0u && tlen >= 64u) {
                if (out_thumb_off) *out_thumb_off = toff;
                if (out_thumb_len) *out_thumb_len = tlen;
            }
        }
    }
    return 1;
}

/* Parse a JPEG stream starting at buf[0..n-1] for APP1 EXIF + SOF0/2 dimensions + IFD1 thumbnail */
static int gal_ex_parse_jpeg(const uint8_t *buf, uint32_t n, S5GalExifInfo *out,
                             uint32_t *out_thumb_off, uint32_t *out_thumb_len) {
    if (!buf || n < 32u || buf[0] != 0xFFu || buf[1] != 0xD8u) return 0;
    int got_exif = 0;
    uint32_t pos = 2u;
    while (pos + 2u <= n && buf[pos] == 0xFFu) {
        while (pos + 1u < n && buf[pos + 1u] == 0xFFu) pos++;
        if (pos + 2u > n) break;
        uint8_t mk = buf[pos + 1u];
        if (mk == 0xDAu || mk == 0xD9u) break;
        if (mk == 0x01u || (mk >= 0xD0u && mk <= 0xD8u)) { pos += 2u; continue; }
        if (pos + 4u > n) break;
        uint32_t seglen = ((uint32_t)buf[pos + 2u] << 8) | buf[pos + 3u];
        if (seglen < 2u) break;
        uint32_t seg_end = (seglen <= n - pos - 2u) ? (pos + 2u + seglen) : n;

        if (mk == 0xE1u && !got_exif && pos + 18u <= seg_end &&
            buf[pos + 4u] == 'E' && buf[pos + 5u] == 'x' &&
            buf[pos + 6u] == 'i' && buf[pos + 7u] == 'f' &&
            buf[pos + 8u] == 0u  && buf[pos + 9u] == 0u) {
            got_exif = gal_ex_parse_tiff(buf, seg_end, pos + 10u, out,
                                         out_thumb_off, out_thumb_len, 0, 0);
        } else if ((mk == 0xC0u || mk == 0xC2u) && out && pos + 9u <= seg_end) {
            uint16_t h = (uint16_t)(((uint16_t)buf[pos + 5u] << 8) | buf[pos + 6u]);
            uint16_t w = (uint16_t)(((uint16_t)buf[pos + 7u] << 8) | buf[pos + 8u]);
            if (w >= 64u && h >= 64u) {
                if (out->width == 0u)  out->width  = w;
                if (out->height == 0u) out->height = h;
            }
        }
        if (seglen > n - pos - 2u) break;
        pos += 2u + seglen;
    }
    return got_exif;
}

#endif /* S5_GAL_EXIF_H */
