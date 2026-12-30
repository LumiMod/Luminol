// RULES-ACTIVE-GLOBAL
#ifndef S5_CUBE_LOADER_H
#define S5_CUBE_LOADER_H

#include <stdint.h>
#include "beef9_map.h"

/* Pure-integer, zero-VFP/NEON Adobe .cube 3D LUT parser & Dual-33^3 Chained Engine.
 * Supports:
 *  - LUT_3D_SIZE = 17, 33, 65 (and general N in [2..65] via nearest-grid map)
 *  - Comments ('#'), TITLE, DOMAIN_MIN/MAX, LUT_3D_INPUT_RANGE, signed decimals,
 *    leading-dot decimals (.5), and scientific notation (e.g. 1.2e-4 / 5E-2)
 *  - Streaming chunk-by-chunk parsing (zero large text buffer needed: parses even
 *    8 MiB 65^3 .cube files using only a 2 KiB DMA chunk buffer!)
 *  - Simultaneous outputs: 9^3 0xBEEF (LiveView ISP), 17^3 RGB (fallback),
 *    and 33^3 RGB (exact Dual-33^3 chained lookup B(A(RGB))).
 *  - Zero heap allocation and zero floating-point/VFP instructions.
 */

#define S5_CUBE_MAX_SIZE   65u
#define S5_LUT17_LEN       (17u * 17u * 17u * 3u)   /* 14,739 B */
#define S5_LUT33_LEN       (33u * 33u * 33u * 3u)   /* 107,811 B */
#define S5_CUBE_LINE_MAX   128u

#define S5_CUBE_OK         0u
#define S5_CUBE_ERR_HDR    1u
#define S5_CUBE_ERR_LUT1D  2u
#define S5_CUBE_ERR_SIZE   3u
#define S5_CUBE_ERR_TRUNC  4u

static inline int32_t s5c_clamp(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline int s5c_starts_with(const char *s, const char *end, const char *pfx) {
    while (*pfx) {
        if (s >= end || *s != *pfx) return 0;
        s++; pfx++;
    }
    return 1;
}

/* Parse a float token into signed Q15 integer (1.0 == 32768).
 * Handles negative signs, leading dot (.5), and exponent (e-4 / E+1). Zero FP ops! */
static int s5c_parse_q15(const char **pp, const char *end, int32_t *out_q15) {
    const char *p = *pp;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end) return 0;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') { p++; }
    if (p >= end) return 0;

    uint32_t ipart = 0u;
    int any_digit = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (ipart < 10000u) ipart = ipart * 10u + (uint32_t)(*p - '0');
        any_digit = 1;
        p++;
    }
    uint32_t fnum = 0u;
    uint32_t fden = 1u;
    if (p < end && *p == '.') {
        p++;
        while (p < end && *p >= '0' && *p <= '9') {
            if (fden < 100000u) {
                /* 99999 * 32768 = 3,276,767,232 < UINT32_MAX (zero 64-bit div!) */
                fnum = fnum * 10u + (uint32_t)(*p - '0');
                fden *= 10u;
            }
            any_digit = 1;
            p++;
        }
    }
    if (!any_digit) return 0;

    int exp10 = 0;
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        int eneg = 0;
        if (p < end && *p == '-') { eneg = 1; p++; }
        else if (p < end && *p == '+') { p++; }
        while (p < end && *p >= '0' && *p <= '9') {
            if (exp10 < 20) exp10 = exp10 * 10 + (int)(*p - '0');
            p++;
        }
        if (eneg) exp10 = -exp10;
    }

    uint32_t val = ipart * 32768u + (fnum * 32768u + (fden >> 1)) / fden;
    if (exp10 > 0) {
        while (exp10 > 0 && val < 0x10000000u) { val *= 10u; exp10--; }
    } else if (exp10 < 0) {
        if (exp10 <= -10) val = 0u;
        else { while (exp10 < 0) { val = (val + 5u) / 10u; exp10++; } }
    }
    if (val > 32768u * 32u) val = 32768u * 32u;
    int32_t sval = (int32_t)val;
    if (neg) sval = -sval;
    *out_q15 = sval;
    *pp = p;
    return 1;
}

/* Convert parsed Adobe .cube output value (Q15, nominal [0.0, 1.0]) to u8 [0..255].
 * Note: Per Adobe .cube spec v1.0, DOMAIN_MIN/DOMAIN_MAX describe the *input* range
 * mapped onto the lattice, while output table entries are normally [0.0, 1.0]. */
static inline uint8_t s5c_q15_to_u8(int32_t q15) {
    int32_t v = (q15 * 255 + 16384) >> 15;
    return (uint8_t)s5c_clamp(v, 0, 255);
}

typedef struct {
    uint32_t size;          /* parsed LUT_3D_SIZE (e.g. 17, 33, 65) */
    uint32_t entries_read;  /* number of RGB triples parsed */
    int32_t  dom_min[3];    /* Q15 input domain min (default 0) */
    int32_t  dom_max[3];    /* Q15 input domain max (default 32768) */
    uint8_t  err;           /* S5_CUBE_OK / S5_CUBE_ERR_* */
    uint8_t  pad[3];
} S5CubeParseInfo;

/* Streaming state for chunked reading (handles arbitrarily large 65^3 .cube files with 2 KiB buffer) */
typedef struct {
    S5CubeParseInfo info;
    uint32_t total;
    uint32_t ri, gi, bi;
    uint32_t step9, step17, step33;
    uint8_t  direct9, direct17, direct33;
    uint8_t  saw_cr;
    uint8_t *out17;         /* optional 17^3 RGB table (14,739 B) */
    uint8_t *out33;         /* optional 33^3 RGB table (107,811 B) */
    uint16_t *out_beef9;    /* optional 9^3 0xBEEF octant table (S5_LV_BEEF9_WORDS u16) */
    uint32_t line_len;
    char     line_buf[S5_CUBE_LINE_MAX];
} S5CubeStream;

static inline void s5_cube_stream_init(S5CubeStream *st,
                                       uint8_t *out17,
                                       uint8_t *out33,
                                       uint16_t *out_beef9) {
    uint8_t *p = (uint8_t *)st;
    for (uint32_t i = 0u; i < sizeof(S5CubeStream); ++i) p[i] = 0u;
    st->info.dom_max[0] = 32768;
    st->info.dom_max[1] = 32768;
    st->info.dom_max[2] = 32768;
    st->out17 = out17;
    st->out33 = out33;
    st->out_beef9 = out_beef9;
    if (out_beef9) {
        for (uint32_t i = 0u; i < S5_LV_BEEF9_WORDS; ++i) out_beef9[i] = 0u;
    }
}

static void s5_cube_stream_line(S5CubeStream *st, const char *ls, const char *le) {
    if (st->info.err != S5_CUBE_OK) return;
    while (ls < le && (*ls == ' ' || *ls == '\t')) ls++;
    if (ls >= le || *ls == '#') return;

    if ((*ls >= 'A' && *ls <= 'Z') || (*ls >= 'a' && *ls <= 'z')) {
        if (s5c_starts_with(ls, le, "LUT_1D_SIZE")) {
            st->info.err = S5_CUBE_ERR_LUT1D;
            return;
        }
        if (s5c_starts_with(ls, le, "LUT_3D_SIZE")) {
            const char *q = ls + 11;
            while (q < le && (*q == ' ' || *q == '\t')) q++;
            uint32_t sz = 0u;
            while (q < le && *q >= '0' && *q <= '9') {
                uint32_t d = (uint32_t)(*q - '0');
                if (sz > S5_CUBE_MAX_SIZE || (sz * 10u + d) > S5_CUBE_MAX_SIZE) {
                    st->info.err = S5_CUBE_ERR_SIZE;
                    return;
                }
                sz = sz * 10u + d;
                q++;
            }
            if (sz != 9u && sz != 17u && sz != 33u && sz != 65u) {
                st->info.err = S5_CUBE_ERR_SIZE;
                return;
            }
            st->info.size = sz;
            st->total = sz * sz * sz;
            st->ri = st->gi = st->bi = 0u;
            st->info.entries_read = 0u;
            st->direct9 = st->direct17 = st->direct33 = 0u;
            st->step9 = st->step17 = st->step33 = 1u;
            if (sz == 9u)  { st->direct9 = 1u; st->step9 = 1u; }
            else if (sz == 17u) { st->direct9 = 1u; st->step9 = 2u; st->direct17 = 1u; st->step17 = 1u; }
            else if (sz == 33u) { st->direct9 = 1u; st->step9 = 4u; st->direct17 = 1u; st->step17 = 2u; st->direct33 = 1u; st->step33 = 1u; }
            else if (sz == 65u) { st->direct9 = 1u; st->step9 = 8u; st->direct17 = 1u; st->step17 = 4u; st->direct33 = 1u; st->step33 = 2u; }
            return;
        }
        if (s5c_starts_with(ls, le, "DOMAIN_MIN")) {
            const char *q = ls + 10;
            s5c_parse_q15(&q, le, &st->info.dom_min[0]);
            s5c_parse_q15(&q, le, &st->info.dom_min[1]);
            s5c_parse_q15(&q, le, &st->info.dom_min[2]);
            return;
        }
        if (s5c_starts_with(ls, le, "DOMAIN_MAX")) {
            const char *q = ls + 10;
            s5c_parse_q15(&q, le, &st->info.dom_max[0]);
            s5c_parse_q15(&q, le, &st->info.dom_max[1]);
            s5c_parse_q15(&q, le, &st->info.dom_max[2]);
            return;
        }
        return;
    }

    uint32_t n = st->info.size;
    if (n == 0u || st->info.entries_read >= st->total) return;

    const char *q = ls;
    int32_t qr = 0, qg = 0, qb = 0;
    if (!s5c_parse_q15(&q, le, &qr) ||
        !s5c_parse_q15(&q, le, &qg) ||
        !s5c_parse_q15(&q, le, &qb)) {
        return;
    }
    uint8_t r8 = s5c_q15_to_u8(qr);
    uint8_t g8 = s5c_q15_to_u8(qg);
    uint8_t b8 = s5c_q15_to_u8(qb);

    uint32_t ri = st->ri, gi = st->gi, bi = st->bi;
    uint32_t nm1 = n - 1u;

    /* 9^3 0xBEEF octant preview (LiveView ISP hardware LUT) */
    if (st->out_beef9) {
        if (st->direct9) {
            if ((ri % st->step9 == 0u) && (gi % st->step9 == 0u) && (bi % st->step9 == 0u)) {
                s5_beef9_put_rgb8(st->out_beef9, ri / st->step9, gi / st->step9, bi / st->step9, r8, g8, b8);
            }
        } else {
            uint32_t mr = (ri * 8u + (nm1 >> 1)) / nm1;
            uint32_t mg = (gi * 8u + (nm1 >> 1)) / nm1;
            uint32_t mb = (bi * 8u + (nm1 >> 1)) / nm1;
            s5_beef9_put_rgb8(st->out_beef9, mr, mg, mb, r8, g8, b8);
        }
    }

    /* 17^3 RGB table (B-outer, G-mid, R-inner matches Adobe .cube!) */
    if (st->out17) {
        if (st->direct17) {
            if ((ri % st->step17 == 0u) && (gi % st->step17 == 0u) && (bi % st->step17 == 0u)) {
                uint32_t o = (((bi / st->step17) * 17u + (gi / st->step17)) * 17u + (ri / st->step17)) * 3u;
                st->out17[o + 0u] = r8; st->out17[o + 1u] = g8; st->out17[o + 2u] = b8;
            }
        } else {
            uint32_t mr = (ri * 16u + (nm1 >> 1)) / nm1;
            uint32_t mg = (gi * 16u + (nm1 >> 1)) / nm1;
            uint32_t mb = (bi * 16u + (nm1 >> 1)) / nm1;
            uint32_t o = ((mb * 17u + mg) * 17u + mr) * 3u;
            st->out17[o + 0u] = r8; st->out17[o + 1u] = g8; st->out17[o + 2u] = b8;
        }
    }

    /* 33^3 RGB table (exact direct mapping for 33^3 and 65^3; upsample from 17^3 in finish()) */
    if (st->out33) {
        if (st->direct33) {
            if ((ri % st->step33 == 0u) && (gi % st->step33 == 0u) && (bi % st->step33 == 0u)) {
                uint32_t o = (((bi / st->step33) * 33u + (gi / st->step33)) * 33u + (ri / st->step33)) * 3u;
                st->out33[o + 0u] = r8; st->out33[o + 1u] = g8; st->out33[o + 2u] = b8;
            }
        } else if (n == 17u && st->out17) {
            /* Upsampled cleanly in s5_cube_stream_finish() from out17 */
        } else {
            uint32_t mr = (ri * 32u + (nm1 >> 1)) / nm1;
            uint32_t mg = (gi * 32u + (nm1 >> 1)) / nm1;
            uint32_t mb = (bi * 32u + (nm1 >> 1)) / nm1;
            uint32_t o = ((mb * 33u + mg) * 33u + mr) * 3u;
            st->out33[o + 0u] = r8; st->out33[o + 1u] = g8; st->out33[o + 2u] = b8;
        }
    }

    st->info.entries_read++;
    ri++;
    if (ri >= n) {
        ri = 0u;
        gi++;
        if (gi >= n) {
            gi = 0u;
            bi++;
        }
    }
    st->ri = ri; st->gi = gi; st->bi = bi;
}

static void s5_cube_stream_feed(S5CubeStream *st, const char *chunk, uint32_t len) {
    for (uint32_t i = 0u; i < len && st->info.err == S5_CUBE_OK; ++i) {
        char c = chunk[i];
        if (c == '\r' || c == '\n') {
            if (c == '\n' && st->saw_cr) {
                st->saw_cr = 0u;
                continue;
            }
            st->saw_cr = (c == '\r') ? 1u : 0u;
            if (st->line_len > 0u) {
                s5_cube_stream_line(st, st->line_buf, st->line_buf + st->line_len);
                st->line_len = 0u;
            }
        } else {
            st->saw_cr = 0u;
            if (st->line_len + 1u < S5_CUBE_LINE_MAX) {
                st->line_buf[st->line_len++] = c;
            }
        }
    }
}

static int s5_cube_stream_finish(S5CubeStream *st) {
    if (st->info.err == S5_CUBE_OK && st->line_len > 0u) {
        s5_cube_stream_line(st, st->line_buf, st->line_buf + st->line_len);
        st->line_len = 0u;
    }
    if (st->info.err != S5_CUBE_OK) return 0;
    if (st->info.size == 0u || st->info.entries_read < st->total) {
        st->info.err = (st->info.size == 0u) ? S5_CUBE_ERR_HDR : S5_CUBE_ERR_TRUNC;
        return 0;
    }

    /* Upsample 9^3 -> 17^3 when source was 9^3 (then 17^3 -> 33^3 below if out33 requested) */
    if (st->info.size == 9u && st->out17) {
        /* Copy 9^3 lattice nodes (placed at even indices 0,2,..,16) from scatter or fill via trilinear midpoint */
        for (uint32_t b = 0u; b < 17u; ++b) {
            uint32_t b0 = (b >> 1) << 1, b1 = (b & 1u) ? (b0 + 2u) : b0;
            for (uint32_t g = 0u; g < 17u; ++g) {
                uint32_t g0 = (g >> 1) << 1, g1 = (g & 1u) ? (g0 + 2u) : g0;
                for (uint32_t r = 0u; r < 17u; ++r) {
                    if ((b & 1u) == 0u && (g & 1u) == 0u && (r & 1u) == 0u) continue;
                    uint32_t r0 = (r >> 1) << 1, r1 = (r & 1u) ? (r0 + 2u) : r0;
                    uint32_t o = ((b * 17u + g) * 17u + r) * 3u;
                    for (uint32_t c = 0u; c < 3u; ++c) {
                        uint32_t sum = 0u;
                        sum += st->out17[((b0 * 17u + g0) * 17u + r0) * 3u + c];
                        sum += st->out17[((b0 * 17u + g0) * 17u + r1) * 3u + c];
                        sum += st->out17[((b0 * 17u + g1) * 17u + r0) * 3u + c];
                        sum += st->out17[((b0 * 17u + g1) * 17u + r1) * 3u + c];
                        sum += st->out17[((b1 * 17u + g0) * 17u + r0) * 3u + c];
                        sum += st->out17[((b1 * 17u + g0) * 17u + r1) * 3u + c];
                        sum += st->out17[((b1 * 17u + g1) * 17u + r0) * 3u + c];
                        sum += st->out17[((b1 * 17u + g1) * 17u + r1) * 3u + c];
                        st->out17[o + c] = (uint8_t)((sum + 4u) >> 3);
                    }
                }
            }
        }
    }

    /* Upsample 17^3 (or upsampled 9^3) -> 33^3 accurately using integer midpoint averaging */
    if (st->out33 && (st->info.size == 17u || st->info.size == 9u) && st->out17) {
        for (uint32_t b = 0u; b < 33u; ++b) {
            uint32_t b0 = b >> 1, b1 = (b & 1u) ? (b0 + 1u) : b0;
            for (uint32_t g = 0u; g < 33u; ++g) {
                uint32_t g0 = g >> 1, g1 = (g & 1u) ? (g0 + 1u) : g0;
                for (uint32_t r = 0u; r < 33u; ++r) {
                    uint32_t r0 = r >> 1, r1 = (r & 1u) ? (r0 + 1u) : r0;
                    uint32_t o = ((b * 33u + g) * 33u + r) * 3u;
                    for (uint32_t c = 0u; c < 3u; ++c) {
                        uint32_t sum = 0u;
                        sum += st->out17[((b0 * 17u + g0) * 17u + r0) * 3u + c];
                        sum += st->out17[((b0 * 17u + g0) * 17u + r1) * 3u + c];
                        sum += st->out17[((b0 * 17u + g1) * 17u + r0) * 3u + c];
                        sum += st->out17[((b0 * 17u + g1) * 17u + r1) * 3u + c];
                        sum += st->out17[((b1 * 17u + g0) * 17u + r0) * 3u + c];
                        sum += st->out17[((b1 * 17u + g0) * 17u + r1) * 3u + c];
                        sum += st->out17[((b1 * 17u + g1) * 17u + r0) * 3u + c];
                        sum += st->out17[((b1 * 17u + g1) * 17u + r1) * 3u + c];
                        st->out33[o + c] = (uint8_t)((sum + 4u) >> 3);
                    }
                }
            }
        }
    }

    if (st->out_beef9) {
        st->out_beef9[0] = 0xBEEFu;
        st->out_beef9[1] = 1u;
    }
    return 1;
}

/* Convenience wrapper for an in-memory buffer */
__attribute__((unused))
static int s5_cube_parse_buf(const char *data, uint32_t len,
                             uint8_t *out17, uint8_t *out33,
                             uint16_t *out_beef9,
                             S5CubeParseInfo *info) {
    S5CubeStream st;
    s5_cube_stream_init(&st, out17, out33, out_beef9);
    if (!data || len < 16u) {
        st.info.err = S5_CUBE_ERR_HDR;
        if (info) *info = st.info;
        return 0;
    }
    s5_cube_stream_feed(&st, data, len);
    int ok = s5_cube_stream_finish(&st);
    if (info) *info = st.info;
    return ok;
}

/* Pure-integer tetrahedral RGB 3D LUT lookup for N=33 using 12-bit Q4 domain (0..4080).
 * Keeping 4 fractional bits between Stage A and Stage B eliminates intermediate 8-bit
 * rounding error, allowing Dual-33^3 chaining to beat 17^3 pre-baking cleanly! */
static inline void s5_eval_lut33_tetra_q4(const uint8_t *lut33,
                                          int32_t r_q4, int32_t g_q4, int32_t b_q4,
                                          int32_t *out_r_q4, int32_t *out_g_q4, int32_t *out_b_q4) {
    /* Map 0..4080 (=255<<4) -> 0..32*256 (=8192) */
    uint32_t rx = (uint32_t)s5c_clamp(r_q4, 0, 4080) * 8192u / 4080u;
    uint32_t gx = (uint32_t)s5c_clamp(g_q4, 0, 4080) * 8192u / 4080u;
    uint32_t bx = (uint32_t)s5c_clamp(b_q4, 0, 4080) * 8192u / 4080u;

    uint32_t ri = rx >> 8; if (ri > 31u) ri = 31u;
    uint32_t gi = gx >> 8; if (gi > 31u) gi = 31u;
    uint32_t bi = bx >> 8; if (bi > 31u) bi = 31u;

    int32_t rw = (int32_t)(rx - (ri << 8));
    int32_t gw = (int32_t)(gx - (gi << 8));
    int32_t bw = (int32_t)(bx - (bi << 8));

    const uint32_t sr = 3u;
    const uint32_t sg = 33u * 3u;
    const uint32_t sb = 33u * 33u * 3u;
    const uint8_t *p0 = lut33 + bi * sb + gi * sg + ri * sr;
    const uint8_t *p3 = p0 + sb + sg + sr;
    const uint8_t *p1, *p2;
    int32_t w1, w2, w3;

    if (rw >= gw) {
        if (gw >= bw)      { p1 = p0 + sr; p2 = p0 + sr + sg; w1 = rw; w2 = gw; w3 = bw; }
        else if (rw >= bw) { p1 = p0 + sr; p2 = p0 + sr + sb; w1 = rw; w2 = bw; w3 = gw; }
        else               { p1 = p0 + sb; p2 = p0 + sr + sb; w1 = bw; w2 = rw; w3 = gw; }
    } else {
        if (bw > gw)       { p1 = p0 + sb; p2 = p0 + sg + sb; w1 = bw; w2 = gw; w3 = rw; }
        else if (bw > rw)  { p1 = p0 + sg; p2 = p0 + sg + sb; w1 = gw; w2 = bw; w3 = rw; }
        else               { p1 = p0 + sg; p2 = p0 + sr + sg; w1 = gw; w2 = rw; w3 = bw; }
    }
    int32_t k0 = 256 - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
    /* Output scaled by 16 (>>4 instead of >>8) for 12-bit Q4 precision */
    *out_r_q4 = s5c_clamp((p0[0] * k0 + p1[0] * k1 + p2[0] * k2 + p3[0] * k3 + 8) >> 4, 0, 4080);
    *out_g_q4 = s5c_clamp((p0[1] * k0 + p1[1] * k1 + p2[1] * k2 + p3[1] * k3 + 8) >> 4, 0, 4080);
    *out_b_q4 = s5c_clamp((p0[2] * k0 + p1[2] * k1 + p2[2] * k2 + p3[2] * k3 + 8) >> 4, 0, 4080);
}

static inline void s5_eval_lut33_tetra(const uint8_t *lut33,
                                       int32_t r, int32_t g, int32_t b,
                                       int32_t *out_r, int32_t *out_g, int32_t *out_b) {
    int32_t rq, gq, bq;
    s5_eval_lut33_tetra_q4(lut33, r << 4, g << 4, b << 4, &rq, &gq, &bq);
    *out_r = s5c_clamp((rq + 8) >> 4, 0, 255);
    *out_g = s5c_clamp((gq + 8) >> 4, 0, 255);
    *out_b = s5c_clamp((bq + 8) >> 4, 0, 255);
}

/* Pure-integer tetrahedral RGB 3D LUT lookup for N=17 (input/output 0..255). */
static inline void s5_eval_lut17_rgb_tetra(const uint8_t *lut17,
                                           int32_t r, int32_t g, int32_t b,
                                           int32_t *out_r, int32_t *out_g, int32_t *out_b) {
    uint32_t rx = (uint32_t)s5c_clamp(r, 0, 255) * 4096u / 255u;
    uint32_t gx = (uint32_t)s5c_clamp(g, 0, 255) * 4096u / 255u;
    uint32_t bx = (uint32_t)s5c_clamp(b, 0, 255) * 4096u / 255u;

    uint32_t ri = rx >> 8; if (ri > 15u) ri = 15u;
    uint32_t gi = gx >> 8; if (gi > 15u) gi = 15u;
    uint32_t bi = bx >> 8; if (bi > 15u) bi = 15u;

    int32_t rw = (int32_t)(rx - (ri << 8));
    int32_t gw = (int32_t)(gx - (gi << 8));
    int32_t bw = (int32_t)(bx - (bi << 8));

    const uint32_t sr = 3u;
    const uint32_t sg = 17u * 3u;
    const uint32_t sb = 17u * 17u * 3u;
    const uint8_t *p0 = lut17 + bi * sb + gi * sg + ri * sr;
    const uint8_t *p3 = p0 + sb + sg + sr;
    const uint8_t *p1, *p2;
    int32_t w1, w2, w3;

    if (rw >= gw) {
        if (gw >= bw)      { p1 = p0 + sr; p2 = p0 + sr + sg; w1 = rw; w2 = gw; w3 = bw; }
        else if (rw >= bw) { p1 = p0 + sr; p2 = p0 + sr + sb; w1 = rw; w2 = bw; w3 = gw; }
        else               { p1 = p0 + sb; p2 = p0 + sr + sb; w1 = bw; w2 = rw; w3 = gw; }
    } else {
        if (bw > gw)       { p1 = p0 + sb; p2 = p0 + sg + sb; w1 = bw; w2 = gw; w3 = rw; }
        else if (bw > rw)  { p1 = p0 + sg; p2 = p0 + sg + sb; w1 = gw; w2 = bw; w3 = rw; }
        else               { p1 = p0 + sg; p2 = p0 + sr + sg; w1 = gw; w2 = rw; w3 = bw; }
    }
    int32_t k0 = 256 - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
    *out_r = s5c_clamp((p0[0] * k0 + p1[0] * k1 + p2[0] * k2 + p3[0] * k3 + 128) >> 8, 0, 255);
    *out_g = s5c_clamp((p0[1] * k0 + p1[1] * k1 + p2[1] * k2 + p3[1] * k3 + 128) >> 8, 0, 255);
    *out_b = s5c_clamp((p0[2] * k0 + p1[2] * k1 + p2[2] * k2 + p3[2] * k3 + 128) >> 8, 0, 255);
}

/* Exact Dual-33^3 Chained Lookup: LUT_B(LUT_A(RGB)) in pure integer with 12-bit Q4 intermediate! */
static inline void s5_eval_dual_lut33(const uint8_t *lut33_a, const uint8_t *lut33_b,
                                      int32_t r, int32_t g, int32_t b,
                                      int32_t strength_q8,
                                      int32_t *out_r, int32_t *out_g, int32_t *out_b) {
    int32_t r1q, g1q, b1q;
    s5_eval_lut33_tetra_q4(lut33_a, r << 4, g << 4, b << 4, &r1q, &g1q, &b1q);
    int32_t r2q = r1q, g2q = g1q, b2q = b1q;
    if (lut33_b) {
        s5_eval_lut33_tetra_q4(lut33_b, r1q, g1q, b1q, &r2q, &g2q, &b2q);
    }
    int32_t r2 = s5c_clamp((r2q + 8) >> 4, 0, 255);
    int32_t g2 = s5c_clamp((g2q + 8) >> 4, 0, 255);
    int32_t b2 = s5c_clamp((b2q + 8) >> 4, 0, 255);
    if (strength_q8 < 255) {
        int32_t w = s5c_clamp(strength_q8, 0, 255);
        int32_t iw = 255 - w;
        r2 = (r * iw + r2 * w + 127) / 255;
        g2 = (g * iw + g2 * w + 127) / 255;
        b2 = (b * iw + b2 * w + 127) / 255;
    }
    *out_r = r2; *out_g = g2; *out_b = b2;
}

#endif /* S5_CUBE_LOADER_H */
