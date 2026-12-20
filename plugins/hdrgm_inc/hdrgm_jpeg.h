#ifndef S5_HDRGM_JPEG_H
#define S5_HDRGM_JPEG_H

/* ============================================================================
 * Minimalist Zero-libc Grayscale Baseline JPEG Encoder for Gain Maps
 *
 * - ITU-T T.81 Baseline DCT (SOF0, 1-component 8-bit grayscale, 1x1 MCU)
 * - Embeds ISO/TS 21496-1 APP2 + Ultra HDR hdrgm APP1 XMP automatically
 * - Loeffler integer 8x8 FDCT + Annex K luminance quantization & Huffman tables
 * - Caller supplies HdrGmJpegEncCtx (lives in heap or static .bss; keeps stack
 *   usage well below Luminol's 1,024 B per-function limit)
 * ============================================================================ */

#include <stdint.h>
#include "hdrgm_iso21496.h"

/* Standard Annex K Luminance Quantization Table (scaled ~Q85 for smooth gain maps) */
static const uint8_t k_hdrgm_dqt_q85[64] = {
     5u,  3u,  3u,  5u,  7u, 12u, 15u, 18u,
     4u,  4u,  4u,  6u,  8u, 17u, 18u, 17u,
     4u,  4u,  5u,  7u, 12u, 17u, 21u, 17u,
     4u,  5u,  7u,  9u, 15u, 26u, 24u, 19u,
     5u,  7u, 11u, 17u, 20u, 33u, 31u, 23u,
     7u, 11u, 17u, 19u, 24u, 31u, 34u, 28u,
    15u, 19u, 23u, 26u, 31u, 36u, 36u, 30u,
    22u, 28u, 29u, 29u, 34u, 30u, 31u, 30u,
};

/* Zigzag scan order (natural 8x8 index for each zigzag position 0..63) */
static const uint8_t k_hdrgm_zigzag[64] = {
     0u,  1u,  8u, 16u,  9u,  2u,  3u, 10u,
    17u, 24u, 32u, 25u, 18u, 11u,  4u,  5u,
    12u, 19u, 26u, 33u, 40u, 48u, 41u, 34u,
    27u, 20u, 13u,  6u,  7u, 14u, 21u, 28u,
    35u, 42u, 49u, 56u, 57u, 50u, 43u, 36u,
    29u, 22u, 15u, 23u, 30u, 37u, 44u, 51u,
    58u, 59u, 52u, 45u, 38u, 31u, 39u, 46u,
    53u, 60u, 61u, 54u, 47u, 55u, 62u, 63u,
};

/* Standard Annex K Luminance DC Huffman specification */
static const uint8_t k_hdrgm_dc_bits[16] = {
    0u, 1u, 5u, 1u, 1u, 1u, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
};
static const uint8_t k_hdrgm_dc_vals[12] = {
    0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u
};

/* Standard Annex K Luminance AC Huffman specification */
static const uint8_t k_hdrgm_ac_bits[16] = {
    0u, 2u, 1u, 3u, 3u, 2u, 4u, 3u, 5u, 5u, 4u, 4u, 0u, 0u, 1u, 125u
};
static const uint8_t k_hdrgm_ac_vals[162] = {
    0x01u, 0x02u, 0x03u, 0x00u, 0x04u, 0x11u, 0x05u, 0x12u,
    0x21u, 0x31u, 0x41u, 0x06u, 0x13u, 0x51u, 0x61u, 0x07u,
    0x22u, 0x71u, 0x14u, 0x32u, 0x81u, 0x91u, 0xA1u, 0x08u,
    0x23u, 0x42u, 0xB1u, 0xC1u, 0x15u, 0x52u, 0xD1u, 0xF0u,
    0x24u, 0x33u, 0x62u, 0x72u, 0x82u, 0x09u, 0x0Au, 0x16u,
    0x17u, 0x18u, 0x19u, 0x1Au, 0x25u, 0x26u, 0x27u, 0x28u,
    0x29u, 0x2Au, 0x34u, 0x35u, 0x36u, 0x37u, 0x38u, 0x39u,
    0x3Au, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u, 0x49u,
    0x4Au, 0x53u, 0x54u, 0x55u, 0x56u, 0x57u, 0x58u, 0x59u,
    0x5Au, 0x63u, 0x64u, 0x65u, 0x66u, 0x67u, 0x68u, 0x69u,
    0x6Au, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u, 0x78u, 0x79u,
    0x7Au, 0x83u, 0x84u, 0x85u, 0x86u, 0x87u, 0x88u, 0x89u,
    0x8Au, 0x92u, 0x93u, 0x94u, 0x95u, 0x96u, 0x97u, 0x98u,
    0x99u, 0x9Au, 0xA2u, 0xA3u, 0xA4u, 0xA5u, 0xA6u, 0xA7u,
    0xA8u, 0xA9u, 0xAAu, 0xB2u, 0xB3u, 0xB4u, 0xB5u, 0xB6u,
    0xB7u, 0xB8u, 0xB9u, 0xBAu, 0xC2u, 0xC3u, 0xC4u, 0xC5u,
    0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu, 0xD2u, 0xD3u, 0xD4u,
    0xD5u, 0xD6u, 0xD7u, 0xD8u, 0xD9u, 0xDAu, 0xE1u, 0xE2u,
    0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u, 0xE8u, 0xE9u, 0xEAu,
    0xF1u, 0xF2u, 0xF3u, 0xF4u, 0xF5u, 0xF6u, 0xF7u, 0xF8u,
    0xF9u, 0xFAu
};

/* Heap/static encoder scratch context (~2.1 KiB) so stack stays tiny */
typedef struct {
    uint16_t dc_code[16];
    uint8_t  dc_len[16];
    uint16_t ac_code[256];
    uint8_t  ac_len[256];
    int32_t  block[64];
    int16_t  zz[64];
    uint8_t *out;
    uint32_t out_pos;
    uint32_t out_cap;
    uint32_t bit_buf;
    uint32_t bit_cnt;
    uint8_t  overflow;
    uint8_t  tables_ready;
    uint16_t _pad;
} HdrGmJpegEncCtx;

static inline void hdrgm_jpg_build_huff(const uint8_t *bits, const uint8_t *vals,
                                        uint16_t *code_tbl, uint8_t *len_tbl, uint32_t tbl_sz) {
    for (uint32_t i = 0u; i < tbl_sz; ++i) {
        code_tbl[i] = 0u;
        len_tbl[i]  = 0u;
    }
    uint32_t code = 0u;
    uint32_t k = 0u;
    for (uint32_t len = 1u; len <= 16u; ++len) {
        uint32_t cnt = bits[len - 1u];
        for (uint32_t j = 0u; j < cnt; ++j) {
            uint8_t sym = vals[k++];
            if (sym < tbl_sz) {
                code_tbl[sym] = (uint16_t)code;
                len_tbl[sym]  = (uint8_t)len;
            }
            code++;
        }
        code <<= 1;
    }
}

static inline void hdrgm_jpg_put_byte(HdrGmJpegEncCtx *c, uint8_t b) {
    if (c->out_pos < c->out_cap) {
        c->out[c->out_pos++] = b;
    } else {
        c->overflow = 1u;
    }
}

static inline void hdrgm_jpg_put_bits(HdrGmJpegEncCtx *c, uint32_t code, uint32_t nbits) {
    c->bit_buf = (c->bit_buf << nbits) | (code & ((1u << nbits) - 1u));
    c->bit_cnt += nbits;
    while (c->bit_cnt >= 8u) {
        c->bit_cnt -= 8u;
        uint8_t b = (uint8_t)((c->bit_buf >> c->bit_cnt) & 0xFFu);
        hdrgm_jpg_put_byte(c, b);
        if (b == 0xFFu) hdrgm_jpg_put_byte(c, 0x00u); /* JPEG byte stuffing */
    }
}

static inline void hdrgm_jpg_flush_bits(HdrGmJpegEncCtx *c) {
    if (c->bit_cnt > 0u) {
        uint32_t pad = 8u - c->bit_cnt;
        hdrgm_jpg_put_bits(c, (1u << pad) - 1u, pad);
    }
}

static inline uint32_t hdrgm_jpg_cat(int32_t v) {
    uint32_t a = (v < 0) ? (uint32_t)(-v) : (uint32_t)v;
    if (a == 0u) return 0u;
    return 32u - (uint32_t)__builtin_clz(a);
}

/* Loeffler 8-point integer FDCT (constants scaled by 2^13 = 8192).
 * Exact classic IJG/Loeffler integer transform, zero floating-point ops. */
static inline void hdrgm_fdct_8x8(int32_t *b) {
    /* Pass 1: rows */
    for (uint32_t i = 0u; i < 8u; ++i) {
        int32_t *r = b + i * 8u;
        int32_t tmp0 = r[0] + r[7];
        int32_t tmp7 = r[0] - r[7];
        int32_t tmp1 = r[1] + r[6];
        int32_t tmp6 = r[1] - r[6];
        int32_t tmp2 = r[2] + r[5];
        int32_t tmp5 = r[2] - r[5];
        int32_t tmp3 = r[3] + r[4];
        int32_t tmp4 = r[3] - r[4];

        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        r[0] = (tmp10 + tmp11) * 4;
        r[4] = (tmp10 - tmp11) * 4;

        int32_t z1 = (tmp12 + tmp13) * 4433; /* cos(3pi/8) * sqrt(2) * 8192 */
        r[2] = (z1 + tmp13 * 6270 + 1024) >> 11;
        r[6] = (z1 - tmp12 * 15137 + 1024) >> 11;

        int32_t z2 = tmp4 + tmp6;
        int32_t z3 = tmp5 + tmp7;
        int32_t z4 = tmp4 + tmp7;
        int32_t z5 = tmp5 + tmp6;
        int32_t z6 = (z2 + z3) * 9633;

        int32_t t4 = tmp4 * 2446;
        int32_t t5 = tmp5 * 16819;
        int32_t t6 = tmp6 * 25172;
        int32_t t7 = tmp7 * 12299;
        z4 = z4 * (-7373);
        z5 = z5 * (-20995);
        z2 = z2 * (-16069) + z6;
        z3 = z3 * (-3196)  + z6;

        r[7] = (t4 + z4 + z2 + 1024) >> 11;
        r[5] = (t5 + z5 + z3 + 1024) >> 11;
        r[3] = (t6 + z5 + z2 + 1024) >> 11;
        r[1] = (t7 + z4 + z3 + 1024) >> 11;
    }

    /* Pass 2: columns */
    for (uint32_t i = 0u; i < 8u; ++i) {
        int32_t *c = b + i;
        int32_t tmp0 = c[0]  + c[56];
        int32_t tmp7 = c[0]  - c[56];
        int32_t tmp1 = c[8]  + c[48];
        int32_t tmp6 = c[8]  - c[48];
        int32_t tmp2 = c[16] + c[40];
        int32_t tmp5 = c[16] - c[40];
        int32_t tmp3 = c[24] + c[32];
        int32_t tmp4 = c[24] - c[32];

        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        /* Output scaled by 8 relative to orthonormal DCT (standard JPEG factor) */
        c[0]  = (tmp10 + tmp11 + 2) >> 2;
        c[32] = (tmp10 - tmp11 + 2) >> 2;

        int32_t z1 = (tmp12 + tmp13) * 4433;
        c[16] = (z1 + tmp13 * 6270 + 16384) >> 15;
        c[48] = (z1 - tmp12 * 15137 + 16384) >> 15;

        int32_t z2 = tmp4 + tmp6;
        int32_t z3 = tmp5 + tmp7;
        int32_t z4 = tmp4 + tmp7;
        int32_t z5 = tmp5 + tmp6;
        int32_t z6 = (z2 + z3) * 9633;

        int32_t t4 = tmp4 * 2446;
        int32_t t5 = tmp5 * 16819;
        int32_t t6 = tmp6 * 25172;
        int32_t t7 = tmp7 * 12299;
        z4 = z4 * (-7373);
        z5 = z5 * (-20995);
        z2 = z2 * (-16069) + z6;
        z3 = z3 * (-3196)  + z6;

        c[56] = (t4 + z4 + z2 + 16384) >> 15;
        c[40] = (t5 + z5 + z3 + 16384) >> 15;
        c[24] = (t6 + z5 + z2 + 16384) >> 15;
        c[8]  = (t7 + z4 + z3 + 16384) >> 15;
    }
}

/* Encode an 8-bit grayscale gain map image into a complete Baseline JPEG with
 * ISO/TS 21496-1 APP2 + Ultra HDR hdrgm APP1 XMP headers.
 * If abort_flag is non-NULL and becomes non-zero, aborts promptly (<1 ms) and returns 0.
 * Returns encoded byte length, or 0 on overflow/abort/error. */
static inline uint32_t hdrgm_encode_gainmap_jpeg_ex(HdrGmJpegEncCtx *c,
                                                    const uint8_t *gray,
                                                    uint32_t w, uint32_t h, uint32_t stride,
                                                    uint8_t max_stops_q2,
                                                    uint8_t *out_buf, uint32_t out_cap,
                                                    const volatile uint8_t *abort_flag) {
    if (!c || !gray || !out_buf || w == 0u || h == 0u || out_cap < 1024u)
        return 0u;

    if (!c->tables_ready) {
        hdrgm_jpg_build_huff(k_hdrgm_dc_bits, k_hdrgm_dc_vals, c->dc_code, c->dc_len, 16u);
        hdrgm_jpg_build_huff(k_hdrgm_ac_bits, k_hdrgm_ac_vals, c->ac_code, c->ac_len, 256u);
        c->tables_ready = 1u;
    }

    c->out      = out_buf;
    c->out_pos  = 0u;
    c->out_cap  = out_cap;
    c->bit_buf  = 0u;
    c->bit_cnt  = 0u;
    c->overflow = 0u;

    /* 1. SOI */
    hdrgm_jpg_put_byte(c, 0xFFu);
    hdrgm_jpg_put_byte(c, 0xD8u);

    /* 2. APP2: ISO/TS 21496-1 Gain Map Metadata (93 bytes) */
    uint32_t n = hdrgm_build_iso_gainmap_app2(c->out + c->out_pos, c->out_cap - c->out_pos, max_stops_q2);
    if (n == 0u) return 0u;
    c->out_pos += n;

    /* 3. APP1: Ultra HDR hdrgm XMP (~480 bytes) */
    n = hdrgm_build_gainmap_xmp_app1(c->out + c->out_pos, c->out_cap - c->out_pos, max_stops_q2);
    if (n == 0u) return 0u;
    c->out_pos += n;

    /* 4. DQT (table 0, 8-bit precision, zigzag order) */
    hdrgm_jpg_put_byte(c, 0xFFu); hdrgm_jpg_put_byte(c, 0xDBu);
    hdrgm_jpg_put_byte(c, 0x00u); hdrgm_jpg_put_byte(c, 67u);
    hdrgm_jpg_put_byte(c, 0x00u); /* Pq=0, Tq=0 */
    for (uint32_t i = 0u; i < 64u; ++i)
        hdrgm_jpg_put_byte(c, k_hdrgm_dqt_q85[k_hdrgm_zigzag[i]]);

    /* 5. SOF0 (Baseline DCT, 8-bit, 1 component grayscale) */
    hdrgm_jpg_put_byte(c, 0xFFu); hdrgm_jpg_put_byte(c, 0xC0u);
    hdrgm_jpg_put_byte(c, 0x00u); hdrgm_jpg_put_byte(c, 11u);
    hdrgm_jpg_put_byte(c, 8u);
    hdrgm_jpg_put_byte(c, (uint8_t)(h >> 8)); hdrgm_jpg_put_byte(c, (uint8_t)(h & 0xFFu));
    hdrgm_jpg_put_byte(c, (uint8_t)(w >> 8)); hdrgm_jpg_put_byte(c, (uint8_t)(w & 0xFFu));
    hdrgm_jpg_put_byte(c, 1u);    /* Nf = 1 */
    hdrgm_jpg_put_byte(c, 1u);    /* Component ID = 1 */
    hdrgm_jpg_put_byte(c, 0x11u); /* 1x1 sampling */
    hdrgm_jpg_put_byte(c, 0u);    /* Tq = 0 */

    /* 6. DHT (DC table 0) */
    hdrgm_jpg_put_byte(c, 0xFFu); hdrgm_jpg_put_byte(c, 0xC4u);
    hdrgm_jpg_put_byte(c, 0x00u); hdrgm_jpg_put_byte(c, 31u);
    hdrgm_jpg_put_byte(c, 0x00u); /* Tc=0, Th=0 */
    for (uint32_t i = 0u; i < 16u; ++i) hdrgm_jpg_put_byte(c, k_hdrgm_dc_bits[i]);
    for (uint32_t i = 0u; i < 12u; ++i) hdrgm_jpg_put_byte(c, k_hdrgm_dc_vals[i]);

    /* 7. DHT (AC table 0) */
    hdrgm_jpg_put_byte(c, 0xFFu); hdrgm_jpg_put_byte(c, 0xC4u);
    hdrgm_jpg_put_byte(c, 0x00u); hdrgm_jpg_put_byte(c, 181u);
    hdrgm_jpg_put_byte(c, 0x10u); /* Tc=1, Th=0 */
    for (uint32_t i = 0u; i < 16u; ++i)  hdrgm_jpg_put_byte(c, k_hdrgm_ac_bits[i]);
    for (uint32_t i = 0u; i < 162u; ++i) hdrgm_jpg_put_byte(c, k_hdrgm_ac_vals[i]);

    /* 8. SOS */
    hdrgm_jpg_put_byte(c, 0xFFu); hdrgm_jpg_put_byte(c, 0xDAu);
    hdrgm_jpg_put_byte(c, 0x00u); hdrgm_jpg_put_byte(c, 8u);
    hdrgm_jpg_put_byte(c, 1u);    /* Ns = 1 */
    hdrgm_jpg_put_byte(c, 1u);    /* Cs = 1 */
    hdrgm_jpg_put_byte(c, 0x00u); /* Td=0, Ta=0 */
    hdrgm_jpg_put_byte(c, 0u);    /* Ss = 0 */
    hdrgm_jpg_put_byte(c, 63u);   /* Se = 63 */
    hdrgm_jpg_put_byte(c, 0u);    /* Ah=0, Al=0 */

    /* 9. Entropy-coded 8x8 MCU loop */
    int32_t prev_dc = 0;
    for (uint32_t by = 0u; by < h; by += 8u) {
        if (abort_flag && *abort_flag) return 0u;
        for (uint32_t bx = 0u; bx < w; bx += 8u) {
            for (uint32_t dy = 0u; dy < 8u; ++dy) {
                uint32_t sy = (by + dy < h) ? (by + dy) : (h - 1u);
                const uint8_t *row = gray + sy * stride;
                int32_t *dst = c->block + dy * 8u;
                for (uint32_t dx = 0u; dx < 8u; ++dx) {
                    uint32_t sx = (bx + dx < w) ? (bx + dx) : (w - 1u);
                    dst[dx] = (int32_t)row[sx] - 128;
                }
            }

            hdrgm_fdct_8x8(c->block);

            /* Quantize in zigzag order (FDCT output is 8x orthonormal) */
            for (uint32_t k = 0u; k < 64u; ++k) {
                uint32_t idx = k_hdrgm_zigzag[k];
                int32_t q = (int32_t)k_hdrgm_dqt_q85[idx] * 8;
                int32_t v = c->block[idx];
                int32_t qv = (v >= 0) ? ((v + (q >> 1)) / q) : -((-v + (q >> 1)) / q);
                if (qv > 1023)  qv = 1023;
                if (qv < -1023) qv = -1023;
                c->zz[k] = (int16_t)qv;
            }

            /* DC coefficient */
            int32_t dc = (int32_t)c->zz[0];
            int32_t diff = dc - prev_dc;
            prev_dc = dc;
            uint32_t cat = hdrgm_jpg_cat(diff);
            hdrgm_jpg_put_bits(c, c->dc_code[cat], c->dc_len[cat]);
            if (cat > 0u) {
                uint32_t bits = (diff < 0) ? (uint32_t)(diff + ((1 << cat) - 1)) : (uint32_t)diff;
                hdrgm_jpg_put_bits(c, bits, cat);
            }

            /* AC coefficients */
            uint32_t run = 0u;
            for (uint32_t k = 1u; k < 64u; ++k) {
                int32_t ac = (int32_t)c->zz[k];
                if (ac == 0) {
                    run++;
                } else {
                    while (run >= 16u) {
                        hdrgm_jpg_put_bits(c, c->ac_code[0xF0u], c->ac_len[0xF0u]); /* ZRL */
                        run -= 16u;
                    }
                    uint32_t acat = hdrgm_jpg_cat(ac);
                    uint8_t sym = (uint8_t)((run << 4) | acat);
                    hdrgm_jpg_put_bits(c, c->ac_code[sym], c->ac_len[sym]);
                    uint32_t bits = (ac < 0) ? (uint32_t)(ac + ((1 << acat) - 1)) : (uint32_t)ac;
                    hdrgm_jpg_put_bits(c, bits, acat);
                    run = 0u;
                }
            }
            if (run > 0u) {
                hdrgm_jpg_put_bits(c, c->ac_code[0x00u], c->ac_len[0x00u]); /* EOB */
            }
            if (c->overflow) return 0u;
        }
    }

    hdrgm_jpg_flush_bits(c);

    /* 10. EOI */
    hdrgm_jpg_put_byte(c, 0xFFu);
    hdrgm_jpg_put_byte(c, 0xD9u);

    return c->overflow ? 0u : c->out_pos;
}

static inline uint32_t hdrgm_encode_gainmap_jpeg(HdrGmJpegEncCtx *c,
                                                 const uint8_t *gray,
                                                 uint32_t w, uint32_t h, uint32_t stride,
                                                 uint8_t max_stops_q2,
                                                 uint8_t *out_buf, uint32_t out_cap) {
    return hdrgm_encode_gainmap_jpeg_ex(c, gray, w, h, stride, max_stops_q2, out_buf, out_cap, 0);
}

#endif /* S5_HDRGM_JPEG_H */
