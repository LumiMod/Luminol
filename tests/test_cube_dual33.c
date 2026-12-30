// RULES-ACTIVE-GLOBAL
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "s5_cube_loader.h"

/* Host C verification suite for src/s5_cube_loader.h:
 *  - Streaming .cube parser (17^3, 33^3, 65^3, CRLF, comments, TITLE, scientific notation)
 *  - Chunk boundary invariance (feed 17 B / 31 B / 2048 B chunks)
 *  - Rejection of LUT_1D_SIZE and truncated files
 *  - 9^3 0xBEEF octant header + color slot accuracy
 *  - Exact Dual-33^3 chained lookup error vs 17^3 pre-baked reference
 */

static float s5_clampf(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static void ref_lut_a(float r, float g, float b, float *or_, float *og_, float *ob_) {
    /* Realistic V-Log -> Rec.709 steep S-curve + shadow toe (matches real camera LUT A) */
    float xs[3] = { r, g, b };
    float ys[3];
    for (int i = 0; i < 3; ++i) {
        float v = s5_clampf(xs[i]);
        /* Steep logistic-like contrast expansion from mid-gray 0.42 */
        float c = (v - 0.125f) / 0.72f;
        c = s5_clampf(c);
        float s = c * c * (3.0f - 2.0f * c);
        ys[i] = s5_clampf(powf(s, 0.85f));
    }
    /* Slight V-Gamut -> Rec.709 gamut matrix */
    *or_ = s5_clampf(ys[0] * 1.15f - ys[1] * 0.12f - ys[2] * 0.03f);
    *og_ = s5_clampf(-ys[0] * 0.06f + ys[1] * 1.10f - ys[2] * 0.04f);
    *ob_ = s5_clampf(-ys[0] * 0.02f - ys[1] * 0.10f + ys[2] * 1.12f);
}

static void ref_lut_b(float r, float g, float b, float *or_, float *og_, float *ob_) {
    /* Teal/Orange creative look with matrix cross-talk */
    float rr = s5_clampf(r * 1.12f - g * 0.08f + b * 0.02f);
    float gg = s5_clampf(g * 1.03f + r * 0.02f - b * 0.03f);
    float bb = s5_clampf(b * 1.08f - r * 0.12f + g * 0.04f);
    /* Mild S-curve */
    rr = s5_clampf(rr * rr * (3.0f - 2.0f * rr));
    gg = s5_clampf(gg * gg * (3.0f - 2.0f * gg));
    bb = s5_clampf(bb * bb * (3.0f - 2.0f * bb));
    *or_ = rr; *og_ = gg; *ob_ = bb;
}

static char *gen_cube_text(int n, int crlf, int use_sci, int which, uint32_t *out_len) {
    size_t cap = (size_t)n * n * n * 48u + 512u;
    char *buf = (char *)malloc(cap);
    if (!buf) abort();
    const char *nl = crlf ? "\r\n" : "\n";
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos,
        "# Synthetic test LUT%sTITLE \"Test_%d\"%sDOMAIN_MIN 0.0 0.0 0.0%sDOMAIN_MAX 1.0 1.0 1.0%sLUT_3D_SIZE %d%s",
        nl, n, nl, nl, nl, n, nl);
    for (int bi = 0; bi < n; ++bi) {
        float b = (float)bi / (float)(n - 1);
        for (int gi = 0; gi < n; ++gi) {
            float g = (float)gi / (float)(n - 1);
            for (int ri = 0; ri < n; ++ri) {
                float r = (float)ri / (float)(n - 1);
                float ro, go, bo;
                if (which == 0)      ref_lut_a(r, g, b, &ro, &go, &bo);
                else if (which == 1) ref_lut_b(r, g, b, &ro, &go, &bo);
                else if (which == 2) { ro = 1.0f; go = 0.25f; bo = 0.65f; } /* solid pink */
                else {
                    float r1, g1, b1;
                    ref_lut_a(r, g, b, &r1, &g1, &b1);
                    ref_lut_b(r1, g1, b1, &ro, &go, &bo);
                }
                if (use_sci && ((ri + gi + bi) % 7 == 0))
                    pos += (size_t)snprintf(buf + pos, cap - pos, "%.5e %.5e %.5e%s", ro, go, bo, nl);
                else
                    pos += (size_t)snprintf(buf + pos, cap - pos, "%.6f %.6f %.6f%s", ro, go, bo, nl);
            }
        }
    }
    *out_len = (uint32_t)pos;
    return buf;
}

static uint8_t *alloc_z(size_t n) {
    uint8_t *p = (uint8_t *)calloc(n, 1);
    if (!p) abort();
    return p;
}

int main(void) {
    int fails = 0;
    uint8_t *out17 = alloc_z(S5_LUT17_LEN);
    uint8_t *out33_a = alloc_z(S5_LUT33_LEN);
    uint8_t *out33_b = alloc_z(S5_LUT33_LEN);
    uint8_t *out17_pre = alloc_z(S5_LUT17_LEN);
    uint16_t beef[S5_LV_BEEF9_WORDS];

    /* 1. Test 17^3, 33^3, 65^3 streaming with tricky chunk sizes & CRLF & sci notation */
    int sizes[3] = { 17, 33, 65 };
    uint32_t chunks[3] = { 17, 31, 2048 };
    for (int i = 0; i < 3; ++i) {
        uint32_t len = 0;
        char *txt = gen_cube_text(sizes[i], i == 1, 1, 2, &len);
        S5CubeStream st;
        s5_cube_stream_init(&st, out17, out33_a, beef);
        for (uint32_t off = 0; off < len; off += chunks[i]) {
            uint32_t take = (len - off < chunks[i]) ? (len - off) : chunks[i];
            s5_cube_stream_feed(&st, txt + off, take);
        }
        int ok = s5_cube_stream_finish(&st);
        if (!ok || st.info.size != (uint32_t)sizes[i] || st.info.entries_read != (uint32_t)(sizes[i]*sizes[i]*sizes[i])) {
            printf("[FAIL] size=%d ok=%d parsed_sz=%u entries=%u err=%u\n",
                   sizes[i], ok, st.info.size, st.info.entries_read, st.info.err);
            fails++;
        } else if (beef[0] != 0xBEEFu || beef[1] != 1u || out17[0] != 255u || out33_a[0] != 255u) {
            printf("[FAIL] size=%d pink output mismatch beef=(0x%X,%u) r17=%u r33=%u\n",
                   sizes[i], beef[0], beef[1], out17[0], out33_a[0]);
            fails++;
        } else {
            printf("[PASS] Stream parse %d^3 (chunk=%uB, CRLF=%d, sci=1, len=%uB, beef=0x%X)\n",
                   sizes[i], chunks[i], i == 1, len, beef[0]);
        }
        free(txt);
    }

    /* 2. Test rejection of LUT_1D_SIZE and truncated .cube */
    {
        const char *lut1d = "TITLE \"1D\"\nLUT_1D_SIZE 16\n0.0 0.0 0.0\n";
        S5CubeParseInfo info;
        int ok = s5_cube_parse_buf(lut1d, (uint32_t)strlen(lut1d), out17, NULL, NULL, &info);
        if (ok || info.err != S5_CUBE_ERR_LUT1D) {
            printf("[FAIL] LUT_1D_SIZE not rejected properly (ok=%d err=%u)\n", ok, info.err);
            fails++;
        } else {
            printf("[PASS] Rejected LUT_1D_SIZE (err=%u)\n", info.err);
        }

        const char *trunc = "LUT_3D_SIZE 17\n0.0 0.0 0.0\n0.1 0.2 0.3\n";
        ok = s5_cube_parse_buf(trunc, (uint32_t)strlen(trunc), out17, NULL, NULL, &info);
        if (ok || info.err != S5_CUBE_ERR_TRUNC) {
            printf("[FAIL] Truncated .cube not rejected properly (ok=%d err=%u)\n", ok, info.err);
            fails++;
        } else {
            printf("[PASS] Rejected truncated .cube (err=%u)\n", info.err);
        }
    }

    /* 3. Verify 9^3 0xBEEF octant slot encoding for center gray (4,4,4) */
    {
        uint32_t slot = s5_beef9_slot_off[(4u * 9u + 4u) * 9u + 4u];
        uint16_t w0 = beef[2u + slot * 2u];
        uint16_t w1 = beef[2u + slot * 2u + 1u];
        uint32_t r6 = w0 & 0x3Fu;
        uint32_t b6 = (w0 >> 6) & 0x3Fu;
        uint32_t g6 = ((w0 >> 12) & 0x0Fu) | ((w1 & 0x03u) << 4);
        /* Pink=(255,64,166) -> r6=63, g6=16, b6=41 */
        if (r6 != 63u || g6 < 15u || g6 > 17u || b6 < 40u || b6 > 42u) {
            printf("[FAIL] 0xBEEF octant RGB6 mismatch: r6=%u g6=%u b6=%u\n", r6, g6, b6);
            fails++;
        } else {
            printf("[PASS] 0xBEEF center slot=%u RGB6=(%u,%u,%u)\n", slot, r6, g6, b6);
        }
    }

    /* 4. Accuracy benchmark: Dual-33^3 chained vs 17^3 pre-baked against float32 truth */
    {
        uint32_t len_a = 0, len_b = 0, len_p = 0;
        char *txt_a = gen_cube_text(33, 0, 0, 0, &len_a);
        char *txt_b = gen_cube_text(33, 0, 0, 1, &len_b);
        char *txt_p = gen_cube_text(17, 0, 0, 3, &len_p);
        S5CubeParseInfo ia, ib, ip;
        int ok = s5_cube_parse_buf(txt_a, len_a, NULL, out33_a, NULL, &ia)
              && s5_cube_parse_buf(txt_b, len_b, NULL, out33_b, NULL, &ib)
              && s5_cube_parse_buf(txt_p, len_p, out17_pre, NULL, NULL, &ip);
        if (!ok) { printf("[FAIL] parse benchmark cubes\n"); fails++; }

        double err17_sum = 0.0, err33_sum = 0.0;
        double err17_max = 0.0, err33_max = 0.0;
        int cnt = 0;
        for (int b = 0; b <= 255; b += 11) {
            for (int g = 0; g <= 255; g += 11) {
                for (int r = 0; r <= 255; r += 11) {
                    float r1, g1, b1, rt, gt, bt;
                    ref_lut_a(r / 255.0f, g / 255.0f, b / 255.0f, &r1, &g1, &b1);
                    ref_lut_b(r1, g1, b1, &rt, &gt, &bt);
                    rt *= 255.0f; gt *= 255.0f; bt *= 255.0f;

                    int32_t o17r, o17g, o17b, o33r, o33g, o33b;
                    s5_eval_lut17_rgb_tetra(out17_pre, r, g, b, &o17r, &o17g, &o17b);
                    s5_eval_dual_lut33(out33_a, out33_b, r, g, b, 255, &o33r, &o33g, &o33b);

                    double e17 = (fabs(o17r - rt) + fabs(o17g - gt) + fabs(o17b - bt)) / 3.0;
                    double e33 = (fabs(o33r - rt) + fabs(o33g - gt) + fabs(o33b - bt)) / 3.0;
                    err17_sum += e17; err33_sum += e33;
                    if (e17 > err17_max) err17_max = e17;
                    if (e33 > err33_max) err33_max = e33;
                    cnt++;
                }
            }
        }
        double m17 = err17_sum / cnt, m33 = err33_sum / cnt;
        double red = (1.0 - m33 / m17) * 100.0;
        printf("[BENCH] n=%d | 17^3 pre-baked mean=%.3f max=%.3f | Dual-33^3 mean=%.3f max=%.3f (%.1f%% lower error)\n",
               cnt, m17, err17_max, m33, err33_max, red);
        if (m33 >= m17 * 0.55) {
            printf("[FAIL] Dual-33^3 did not beat 17^3 pre-baked meaningfully!\n");
            fails++;
        } else {
            printf("[PASS] Dual-33^3 chained accuracy verified (Q4 intermediate)\n");
        }
        free(txt_a); free(txt_b); free(txt_p);
    }

    free(out17); free(out33_a); free(out33_b); free(out17_pre);
    if (fails) { printf("FAIL count=%d\n", fails); return 1; }
    printf("ALL CUBE & DUAL-33^3 HOST C TESTS PASSED\n");
    return 0;
}
