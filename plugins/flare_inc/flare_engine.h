#ifndef FLARE_ENGINE_H
#define FLARE_ENGINE_H

#include <stdint.h>
#include "flare_math.h"
#include "flare_fft.h"

/* ============================================================================
 * Optical Lens Flare & Chromatic Convolution Bloom Engine for LUMIX DC-S5
 *
 * Hybrid 3-Layer Physically-Inspired Architecture:
 *   Layer 1 (Scene Metering & Highlight Extraction — Decima Auto-Exposure):
 *     - Aspect-preserving downsample (<= 192x160) in linear light (sRGB/V-Log/HLG)
 *     - Geometric log-average scene luminance metering (L_avg) + adaptive threshold
 *     - Smooth Jimenez/Decima quadratic soft-knee extraction + HDR peak boost
 *     - Wide-radius (18-cell) sky-washout suppression: preserves sun discs, lamps,
 *       and specular glints at full brilliance while suppressing flat overcast skies
 *
 *   Layer 2 (Chromatic 256x256 2D FFT Convolution Bloom + Sculpted Anamorphic IIR):
 *     - True 3-channel RGB Point Spread Function (PSF) with Fraunhofer spectral
 *       wavelength dispersion (R: 1.15x, G: 1.00x, B: 0.85x) & interference fringes
 *     - Strictly cosine-windowed within zero-padding margin -> 0.0% wrap-around
 *     - Paired with a sculpted 2-tier non-periodic causal+anti-causal exponential
 *       IIR streak pass (razor-hot pinched spine + long gossamer chromatic tail)
 *
 *   Layer 3 (Decima / Chapman Multi-Scale Defocused Optical Ghosts & Prism Halo):
 *     - Local-prominence-gated soft-bokeh ghost source (0 sky-trapezoid artifacts!)
 *     - Asymmetric cinema lens ghost elements with distinct glass coating hues,
 *       radial chromatic dispersion, cat's-eye vignetting, and creamy post-defocus
 *     - Silky off-axis prismatic chromatic halo arc
 *
 *   Compositing:
 *     - Smooth cubic-weighted upsampling -> highlight-preserving filmic shoulder
 *       blending in linear light -> 4x4 ordered Bayer dithering -> BT.601 YCbCr
 * ============================================================================ */

#define FLR_GRID_MAX_W    192u
#define FLR_GRID_MAX_H    160u
#define FLR_GRID_MAX_PIX  (FLR_GRID_MAX_W * FLR_GRID_MAX_H) /* 30,720 */

/* Optical flare modes */
enum {
    FLR_MODE_ANAMORPHIC = 0, /* Panavision / Atlas 2x Anamorphic Streak + Oval Glow + Ghosts */
    FLR_MODE_STARBURST  = 1, /* Zeiss / Leica Fraunhofer Spectral Diffraction Starburst */
    FLR_MODE_DECIMA     = 2, /* Decima Cinema Hybrid: Anamorphic + Micro-Star + Ghosts + Halo */
    FLR_MODE_GHOST_HALO = 3, /* Vintage Multi-Coated Ghosts + Prismatic Ring Halo + Veil */
    FLR_MODE_DREAM      = 4, /* Cinema Halation / Convolution Bloom Dreamy Soft Glow */
    FLR_MODE_CROSS      = 5, /* Glamour 4/8-Point Diagonal Cross-Screen Night Sparkle */
    FLR_MODE_COUNT      = 6,
};

/* Optical lens coating tint presets */
enum {
    FLR_TINT_NATURAL = 0, /* Faithful scene light color */
    FLR_TINT_BLUE    = 1, /* Classic Panavision Anamorphic Cobalt Blue */
    FLR_TINT_AMBER   = 2, /* Cooke / Golden-Hour Warm Amber */
    FLR_TINT_TEAL    = 3, /* Death Stranding / Vision3 Teal-Cyan */
    FLR_TINT_ROSE    = 4, /* Vintage MgF2 Magenta-Rose Coating */
    FLR_TINT_SILVER  = 5, /* Atlas Orion Crisp Neutral Silver */
    FLR_TINT_COUNT   = 6,
};

/* Scene-adaptive luminance auto-exposure modes */
enum {
    FLR_AE_OFF    = 0,
    FLR_AE_STD    = 1,
    FLR_AE_STRONG = 2,
    FLR_AE_COUNT  = 3,
};

static const uint8_t k_flr_blade_rays[4] = { 4u, 6u, 8u, 10u };

/* Coating tint RGB multipliers (energy-balanced) */
static const float k_flr_tint_rgb[FLR_TINT_COUNT][3] = {
    { 1.00f, 1.00f, 1.00f }, /* Natural */
    { 0.50f, 0.86f, 1.54f }, /* Anamorphic Blue */
    { 1.44f, 0.94f, 0.48f }, /* Warm Amber */
    { 0.52f, 1.18f, 1.32f }, /* Teal-Cyan */
    { 1.36f, 0.62f, 1.28f }, /* Neon Rose */
    { 0.94f, 1.00f, 1.10f }, /* Pure Silver */
};

typedef struct {
    int32_t mode;          /* FLR_MODE_* (0..5) */
    int32_t intensity;     /* 10..200 % (default 100) */
    int32_t tint;          /* FLR_TINT_* (0..5) */
    int32_t threshold;     /* 50..95 % (default 75) */
    int32_t auto_ae;       /* FLR_AE_* (0=Off, 1=Std, 2=Strong) */
    int32_t spread;        /* 40..180 % (default 100) */
    int32_t blades_idx;    /* 0=4, 1=6, 2=8, 3=10 rays */
    int32_t angle_deg;     /* 0..75 deg (step 15) */
    int32_t ghost_pct;     /* 0..150 % (default 75) */
    int32_t chroma_pct;    /* 0..150 % (default 100) */
} FlrParams;

typedef struct {
    uint32_t gw;
    uint32_t gh;
    uint32_t pad_x;
    uint32_t pad_y;
    uint8_t  cs;
    uint8_t  _pad[3];
    /* Scene metering telemetry */
    float    luma_avg;     /* Geometric log-average scene luminance [0..1] */
    float    luma_max;     /* Peak luminance [0..1] */
    float    eff_thresh;   /* Adaptive effective threshold [0..1] */
    float    hi_frac;      /* Fraction of pixels above threshold [0..1] */
    float    energy_scale; /* Final optical flare scale factor */
} FlrFramePlan;

typedef struct {
    uint32_t valid;
    uint32_t gw;
    uint32_t gh;
    int32_t  mode;
    int32_t  tint;
    int32_t  spread;
    int32_t  blades_idx;
    int32_t  angle_deg;
    int32_t  chroma_pct;
} FlrPsfKey;

/* Single contiguous 64B-aligned heap slab (~2.36 MiB / 2,479,424 B; fits in PB3 4.53 MiB fallback).
 * fft_im[0..2] doubles as scratch for box blurs & ghost rendering outside FFT passes! */
typedef struct __attribute__((aligned(64))) {
    FlrFftTables fft_tbl;
    FlrTfLut     tf;
    FlrPsfKey    psf_key;
    float        fft_re[3][FLR_FFT_PIXELS] __attribute__((aligned(64))); /* 768 KiB */
    float        fft_im[3][FLR_FFT_PIXELS] __attribute__((aligned(64))); /* 768 KiB */
    float        psf_hat[3][FLR_FFT_HSPEC] __attribute__((aligned(64))); /* 387 KiB */
    float        bright[3][FLR_GRID_MAX_PIX] __attribute__((aligned(64))); /* 360 KiB */
    float        luma_grid[FLR_GRID_MAX_PIX] __attribute__((aligned(64))); /* 120 KiB */
} FlrHeapSlab;

static inline void flr_slab_init(FlrHeapSlab *s) {
    flr_fft_tables_init(&s->fft_tbl);
    s->tf.cs = 0xFFu;
    s->psf_key.valid = 0u;
}

static inline void flr_ensure_tf(FlrHeapSlab *s, uint8_t cs) {
    if (s->tf.cs != cs)
        flr_tf_lut_build(&s->tf, cs);
}

static inline void flr_compute_grid(uint32_t full_w, uint32_t full_h,
                                    uint32_t *out_gw, uint32_t *out_gh) {
    if (full_w == 0u || full_h == 0u) {
        *out_gw = 192u;
        *out_gh = 128u;
        return;
    }
    /* Downscale huge dimensions before 32-bit cross-multiplication to guarantee zero overflow */
    while (full_w > 65535u || full_h > 65535u) {
        full_w >>= 1;
        full_h >>= 1;
    }
    if (full_w == 0u) full_w = 1u;
    if (full_h == 0u) full_h = 1u;
    uint32_t gw, gh;
    if (full_w * FLR_GRID_MAX_H >= full_h * FLR_GRID_MAX_W) {
        gw = FLR_GRID_MAX_W;
        gh = (full_h * gw + (full_w >> 1)) / full_w;
    } else {
        gh = FLR_GRID_MAX_H;
        gw = (full_w * gh + (full_h >> 1)) / full_h;
    }
    if (gw < 32u) gw = 32u;
    if (gh < 32u) gh = 32u;
    if (gw > FLR_GRID_MAX_W) gw = FLR_GRID_MAX_W;
    if (gh > FLR_GRID_MAX_H) gh = FLR_GRID_MAX_H;
    gw &= ~1u;
    gh &= ~1u;
    *out_gw = gw;
    *out_gh = gh;
}

static inline int flr_psf_key_matches(const FlrPsfKey *k, uint32_t gw, uint32_t gh,
                                      const FlrParams *p) {
    return (k->valid != 0u &&
            k->gw == gw && k->gh == gh &&
            k->mode == p->mode &&
            k->tint == p->tint &&
            k->spread == p->spread &&
            k->blades_idx == p->blades_idx &&
            k->angle_deg == p->angle_deg &&
            k->chroma_pct == p->chroma_pct);
}

/* ============================================================================
 * Stage 1: Downsample + Linearize + Scene Metering + Adaptive Highlight Extract
 * ============================================================================ */

static inline void flr_extract_band(FlrHeapSlab *s,
                                    const uint8_t *y_base, const uint8_t *c_base,
                                    uint32_t src_w, uint32_t slice_h,
                                    uint32_t ys, uint32_t cs,
                                    int is_nv16, uint32_t gw, uint32_t gh,
                                    uint32_t gy0, uint32_t gy1) {
    if (!s || !y_base || !c_base || src_w < 2u || slice_h == 0u ||
        gw == 0u || gh == 0u || gw > FLR_GRID_MAX_W || gh > FLR_GRID_MAX_H)
        return;
    if (gy1 > gh) gy1 = gh;
    if (gy0 >= gy1) return;
    const FlrTfLut *tf = &s->tf;
    const int is_vlog = (tf->cs == FLR_CS_VLOG);
    const float inv_255 = 1.0f / 255.0f;

    for (uint32_t gy = gy0; gy < gy1; ++gy) {
        uint32_t sy0 = ((gy * 2u) * slice_h) / (gh * 2u);
        uint32_t sy1 = ((gy * 2u + 1u) * slice_h) / (gh * 2u);
        if (sy0 >= slice_h) sy0 = slice_h - 1u;
        if (sy1 >= slice_h) sy1 = slice_h - 1u;

        const uint8_t *yp0 = y_base + sy0 * ys;
        const uint8_t *yp1 = y_base + sy1 * ys;
        const uint8_t *cp0 = c_base + (is_nv16 ? sy0 : (sy0 >> 1)) * cs;
        const uint8_t *cp1 = c_base + (is_nv16 ? sy1 : (sy1 >> 1)) * cs;

        uint32_t row_off = gy * gw;
        for (uint32_t gx = 0u; gx < gw; ++gx) {
            uint32_t sx0 = ((gx * 2u) * src_w) / (gw * 2u);
            uint32_t sx1 = ((gx * 2u + 1u) * src_w) / (gw * 2u);
            if (sx0 >= src_w) sx0 = src_w - 1u;
            if (sx1 >= src_w) sx1 = src_w - 1u;

            uint32_t cx0 = sx0 & ~1u;
            uint32_t cx1 = sx1 & ~1u;
            if (cx0 + 1u >= src_w) cx0 = (src_w >= 2u) ? (src_w - 2u) : 0u;
            if (cx1 + 1u >= src_w) cx1 = (src_w >= 2u) ? (src_w - 2u) : 0u;

            float r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
            flr_ycbcr_to_lin_rgb(tf, yp0[sx0], cp0[cx0], cp0[cx0 + 1u], &r0, &g0, &b0);
            flr_ycbcr_to_lin_rgb(tf, yp0[sx1], cp0[cx1], cp0[cx1 + 1u], &r1, &g1, &b1);
            flr_ycbcr_to_lin_rgb(tf, yp1[sx0], cp1[cx0], cp1[cx0 + 1u], &r2, &g2, &b2);
            flr_ycbcr_to_lin_rgb(tf, yp1[sx1], cp1[cx1], cp1[cx1 + 1u], &r3, &g3, &b3);

            float rm = 0.25f * (r0 + r1 + r2 + r3);
            float gm = 0.25f * (g0 + g1 + g2 + g3);
            float bm = 0.25f * (b0 + b1 + b2 + b3);
            float rx = flr_maxf(flr_maxf(r0, r1), flr_maxf(r2, r3));
            float gx_m = flr_maxf(flr_maxf(g0, g1), flr_maxf(g2, g3));
            float bx = flr_maxf(flr_maxf(b0, b1), flr_maxf(b2, b3));

            float r = 0.65f * rm + 0.35f * rx;
            float g = 0.65f * gm + 0.35f * gx_m;
            float b = 0.65f * bm + 0.35f * bx;

            uint32_t idx = row_off + gx;
            s->bright[0][idx] = r;
            s->bright[1][idx] = g;
            s->bright[2][idx] = b;

            float luma;
            if (is_vlog) {
                float ym = 0.25f * ((float)yp0[sx0] + (float)yp0[sx1] +
                                    (float)yp1[sx0] + (float)yp1[sx1]) * inv_255;
                float yx = flr_maxf(flr_maxf((float)yp0[sx0], (float)yp0[sx1]),
                                    flr_maxf((float)yp1[sx0], (float)yp1[sx1])) * inv_255;
                luma = 0.65f * ym + 0.35f * yx;
            } else {
                float lin_l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                luma = flr_sqrtf(flr_clampf(lin_l, 0.0f, 1.0f));
            }
            s->luma_grid[idx] = luma;
        }
    }
}

/* Fast 2-pass separable box blur of a gw x gh float plane (radius rad) */
static inline void flr_box_blur_1ch(const float *src, float *tmp, float *dst,
                                    uint32_t gw, uint32_t gh, uint32_t rad) {
    if (rad == 0u || gw == 0u || gh == 0u) {
        if (dst != src) {
            for (uint32_t i = 0u; i < gw * gh; ++i) dst[i] = src[i];
        }
        return;
    }
    for (uint32_t y = 0u; y < gh; ++y) {
        const float *sr = src + y * gw;
        float       *tr = tmp + y * gw;
        float sum = 0.0f;
        uint32_t cnt = 0u;
        uint32_t x_hi = (rad < gw) ? rad : (gw - 1u);
        for (uint32_t x = 0u; x <= x_hi; ++x) {
            sum += sr[x];
            cnt++;
        }
        for (uint32_t x = 0u; x < gw; ++x) {
            tr[x] = sum / (float)cnt;
            uint32_t add_x = x + rad + 1u;
            if (add_x < gw) {
                sum += sr[add_x];
                cnt++;
            }
            if (x >= rad) {
                sum -= sr[x - rad];
                cnt--;
            }
        }
    }
    for (uint32_t x = 0u; x < gw; ++x) {
        float sum = 0.0f;
        uint32_t cnt = 0u;
        uint32_t y_hi = (rad < gh) ? rad : (gh - 1u);
        for (uint32_t y = 0u; y <= y_hi; ++y) {
            sum += tmp[y * gw + x];
            cnt++;
        }
        for (uint32_t y = 0u; y < gh; ++y) {
            dst[y * gw + x] = sum / (float)cnt;
            uint32_t add_y = y + rad + 1u;
            if (add_y < gh) {
                sum += tmp[add_y * gw + x];
                cnt++;
            }
            if (y >= rad) {
                sum -= tmp[(y - rad) * gw + x];
                cnt--;
            }
        }
    }
}

/* Decima scene-adaptive metering + Jimenez soft-knee extraction + wide-radius
 * (18-cell) sky-washout guard. Uses fft_im[0..1] as temporary scratch. */
static inline void flr_meter_and_threshold(FlrHeapSlab *s, FlrFramePlan *plan,
                                           const FlrParams *p) {
    if (!s || !plan || !p || plan->gw == 0u || plan->gh == 0u ||
        plan->gw > FLR_GRID_MAX_W || plan->gh > FLR_GRID_MAX_H)
        return;
    const uint32_t gw = plan->gw;
    const uint32_t gh = plan->gh;
    const uint32_t npix = gw * gh;

    float *area_buf = s->fft_im[0];
    float *area_tmp = s->fft_im[1];

    /* 1. Geometric log-average scene luminance & peak */
    float log_sum = 0.0f;
    float l_max = 0.0f;
    for (uint32_t i = 0u; i < npix; ++i) {
        float l = s->luma_grid[i];
        if (l > l_max) l_max = l;
        log_sum += flr_log2f(flr_maxf(l, 0.015f));
    }
    float l_avg = flr_exp2f(log_sum / (float)npix);
    plan->luma_avg = l_avg;
    plan->luma_max = l_max;

    /* 2. Decima Scene-Adaptive Threshold */
    float base_t = flr_clampf((float)p->threshold * 0.01f, 0.45f, 0.96f);
    float ae_gain = (p->auto_ae == FLR_AE_STRONG) ? 0.14f
                  : (p->auto_ae == FLR_AE_STD)    ? 0.08f : 0.0f;
    float log_dev = flr_log2f(flr_maxf(l_avg, 0.03f) * (1.0f / 0.36f));
    float eff_t = flr_clampf(base_t + ae_gain * log_dev, 0.42f, 0.96f);
    plan->eff_thresh = eff_t;

    /* 3. Smooth quadratic soft-knee extraction + chromatic preservation */
    const float knee = 0.11f;
    const float inv_4k = 1.0f / (4.0f * knee);
    uint32_t hi_cnt = 0u;
    for (uint32_t i = 0u; i < npix; ++i) {
        float r = s->bright[0][i];
        float g = s->bright[1][i];
        float b = s->bright[2][i];
        float mc = flr_maxf(r, flr_maxf(g, b));
        float mc_p = (s->tf.cs == FLR_CS_VLOG) ? s->luma_grid[i]
                                               : flr_sqrtf(flr_clampf(mc, 0.0f, 1.0f));
        float key_l = 0.65f * s->luma_grid[i] + 0.35f * mc_p;

        float rq = flr_clampf(key_l - eff_t + knee, 0.0f, 2.0f * knee);
        float soft = rq * rq * inv_4k;
        float excess = flr_maxf(key_l - eff_t, soft);
        if (excess <= 1e-5f) {
            s->bright[0][i] = 0.0f;
            s->bright[1][i] = 0.0f;
            s->bright[2][i] = 0.0f;
            area_buf[i]     = 0.0f;
        } else {
            if (key_l >= eff_t) hi_cnt++;
            float denom = flr_maxf(1.0f - eff_t, 0.06f);
            float norm_e = flr_minf(excess / denom, 2.0f);
            /* HDR peak reconstruction knee: intense specular cores sing like HDR */
            float energy = norm_e * (0.65f + 1.25f * norm_e * norm_e);

            float rgb_m = flr_maxf(mc, 1e-4f);
            float inv_m = energy / rgb_m;
            float lum_lin = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            float rs = flr_maxf(lum_lin + 1.22f * (r - lum_lin), 0.0f);
            float gs = flr_maxf(lum_lin + 1.22f * (g - lum_lin), 0.0f);
            float bs = flr_maxf(lum_lin + 1.22f * (b - lum_lin), 0.0f);
            s->bright[0][i] = rs * inv_m;
            s->bright[1][i] = gs * inv_m;
            s->bright[2][i] = bs * inv_m;
            area_buf[i]     = flr_minf(norm_e, 1.0f);
        }
    }
    plan->hi_frac = (float)hi_cnt / (float)npix;

    /* 4. Wide-Radius (18-cell) Sky-Area Density Map:
     *    - Compact sun disc (r ~ 5..7 cells) has loc_area ~ 0.08..0.16 -> FULL energy!
     *    - Giant flat overcast sky (40% of frame) has loc_area ~ 0.75..1.0 -> strongly attenuated!
     *    Store wide loc_area in s->luma_grid so Ghost stage can also suppress flat skies! */
    flr_box_blur_1ch(area_buf, area_tmp, s->luma_grid, gw, gh, 18u);

    float sky_k = (p->mode == FLR_MODE_DREAM)      ? 3.2f
                : (p->mode == FLR_MODE_GHOST_HALO) ? 5.5f
                                                   : 7.5f;
    if (p->auto_ae == FLR_AE_OFF)
        sky_k *= 0.25f;
    else if (p->auto_ae == FLR_AE_STRONG)
        sky_k *= 1.45f;

    /* Global flood limiter only engages when > 20% of the entire frame is clipped sky */
    float global_att = 1.0f / (1.0f + 2.2f * flr_maxf(plan->hi_frac - 0.18f, 0.0f));

    for (uint32_t i = 0u; i < npix; ++i) {
        float cur_a = area_buf[i];
        if (cur_a <= 0.0f) continue;

        float loc_area = s->luma_grid[i];
        /* Cubic sky roll-off: negligible at loc_area < 0.22 (sun!), steep above 0.45 (flat sky!) */
        float sky_excess = flr_maxf(loc_area - 0.18f, 0.0f);
        float prominence = 1.0f / (1.0f + sky_k * sky_excess * sky_excess * (1.0f + 2.5f * sky_excess));
        float edge_pop   = 1.0f + 0.55f * flr_maxf(cur_a - loc_area, 0.0f);
        float w = prominence * edge_pop * global_att;

        s->bright[0][i] *= w;
        s->bright[1][i] *= w;
        s->bright[2][i] *= w;
    }

    plan->energy_scale = flr_clampf((float)p->intensity * 0.01f, 0.05f, 2.5f);
}

/* ============================================================================
 * Stage 2: Physically Synthesized 3-Channel Chromatic Optical PSF (256x256)
 * ============================================================================ */

static inline void flr_synth_psf_channel(FlrHeapSlab *s, uint32_t ch,
                                         uint32_t gw, uint32_t gh,
                                         const FlrParams *p) {
    if (!s || !p || ch >= 3u || gw == 0u || gh == 0u ||
        gw > FLR_GRID_MAX_W || gh > FLR_GRID_MAX_H)
        return;
    float *re = s->fft_re[ch];
    float *im = s->fft_im[ch];

    for (uint32_t i = 0u; i < FLR_FFT_PIXELS; ++i) {
        re[i] = 0.0f;
        im[i] = 0.0f;
    }

    const int32_t max_rx = (int32_t)(FLR_FFT_N - gw) - 2; /* >= 62 */
    const int32_t max_ry = (int32_t)(FLR_FFT_N - gh) - 2; /* >= 94 */
    const float f_max_rx = (float)max_rx;
    const float f_max_ry = (float)max_ry;

    const float spread = flr_clampf((float)p->spread * 0.01f, 0.40f, 1.80f);
    const float chroma = flr_clampf((float)p->chroma_pct * 0.01f, 0.0f, 1.50f);
    const float tint_c = k_flr_tint_rgb[(p->tint >= 0 && p->tint < FLR_TINT_COUNT) ? p->tint : 0][ch];

    /* Physical Fraunhofer wavelength scaling per RGB channel (R > G > B) */
    const float lam_base = (ch == 0u) ? 1.16f : (ch == 1u) ? 1.00f : 0.84f;
    const float lam = 1.0f + (lam_base - 1.0f) * chroma;

    const uint32_t rays = k_flr_blade_rays[(p->blades_idx >= 0 && p->blades_idx < 4) ? p->blades_idx : 1];
    const uint32_t half_rays = rays >> 1;
    const float base_ang = (float)p->angle_deg * (FLR_PI / 180.0f);

    float ax_c[5], ax_s[5];
    float rot_off = (p->mode == FLR_MODE_CROSS) ? (FLR_PI * 0.25f) : 0.0f;
    for (uint32_t k = 0u; k < half_rays; ++k) {
        float theta = base_ang + rot_off + (FLR_PI * (float)k) / (float)half_rays;
        flr_sincosf(theta, &ax_s[k], &ax_c[k]);
    }

    float c_ang, s_ang;
    flr_sincosf(base_ang * 0.25f, &s_ang, &c_ang);

    float sum_k = 0.0f;

    for (int32_t dy = -max_ry; dy <= max_ry; ++dy) {
        uint32_t py = (uint32_t)((dy + (int32_t)FLR_FFT_N) & (int32_t)(FLR_FFT_N - 1u));
        float ty = flr_absf((float)dy) / f_max_ry;
        float wy = (ty <= 0.65f) ? 1.0f : (0.5f * (1.0f + flr_cosf(FLR_PI * (ty - 0.65f) / 0.35f)));
        float *row_re = re + py * FLR_FFT_N;

        for (int32_t dx = -max_rx; dx <= max_rx; ++dx) {
            float tx = flr_absf((float)dx) / f_max_rx;
            float wx = (tx <= 0.65f) ? 1.0f : (0.5f * (1.0f + flr_cosf(FLR_PI * (tx - 0.65f) / 0.35f)));
            float win = wx * wy;
            if (win <= 1e-6f) continue;

            float fx = (float)dx;
            float fy = (float)dy;
            float r2 = fx * fx + fy * fy;
            float r  = flr_sqrtf(r2);
            float val = 0.0f;

            if (p->mode == FLR_MODE_ANAMORPHIC) {
                /* 2:1 vertical-oval cylindrical bokeh halo + tight hourglass core streak */
                float oval_r = flr_sqrtf((fx * 1.20f) * (fx * 1.20f) + (fy * 0.56f) * (fy * 0.56f));
                float core_glow = flr_expf(-oval_r / (3.4f * spread * lam)) * 0.50f
                                + flr_expf(-oval_r / (15.0f * spread * lam)) * 0.14f;
                float rx_t = fx * c_ang + fy * s_ang;
                float ry_t = -fx * s_ang + fy * c_ang;
                float waist_y = 0.72f + 0.018f * flr_absf(rx_t);
                float vy = flr_expf(-(ry_t * ry_t) / (2.0f * waist_y * waist_y));
                float hx = flr_expf(-flr_absf(rx_t) / (20.0f * spread * lam));
                float bead = 1.0f + 0.16f * chroma * flr_cosf(rx_t * (0.40f / lam));
                float local_streak = vy * hx * bead * 0.70f;
                val = (core_glow + local_streak) * tint_c;
            } else if (p->mode == FLR_MODE_STARBURST) {
                /* Crisp Fraunhofer spectral diffraction starburst */
                float ray_len = 25.0f * spread * lam;
                float spike_sum = 0.0f;
                for (uint32_t k = 0u; k < half_rays; ++k) {
                    float along = flr_absf(fx * ax_c[k] + fy * ax_s[k]);
                    float perp  = flr_absf(-fx * ax_s[k] + fy * ax_c[k]);
                    float sigma = 0.55f + 0.013f * along;
                    float prof = flr_expf(-(perp * perp) / (2.0f * sigma * sigma));
                    float rad_dec = (1.0f / (1.0f + flr_powf(along / (4.4f * spread * lam), 1.30f)))
                                  * flr_expf(-along / ray_len);
                    float fringe = 1.0f + 0.24f * chroma * flr_cosf(along * (0.52f / lam));
                    spike_sum += prof * rad_dec * fringe;
                }
                float airy = flr_expf(-r / (2.8f * spread)) * 0.52f
                           + flr_expf(-r / (14.0f * spread * lam)) * 0.10f;
                val = (spike_sum * 1.35f + airy) * tint_c;
            } else if (p->mode == FLR_MODE_DECIMA) {
                /* Decima Cinema Hybrid: anamorphic hourglass + subtle 6-point micro-star + lush veil */
                float rx_t = fx * c_ang + fy * s_ang;
                float ry_t = -fx * s_ang + fy * c_ang;
                float waist_y = 0.88f + 0.018f * flr_absf(rx_t);
                float streak = flr_expf(-(ry_t * ry_t) / (2.0f * waist_y * waist_y))
                             * flr_expf(-flr_absf(rx_t) / (17.0f * spread * lam)) * 0.62f;
                float micro_star = 0.0f;
                for (uint32_t k = 0u; k < half_rays; ++k) {
                    float along = flr_absf(fx * ax_c[k] + fy * ax_s[k]);
                    float perp  = flr_absf(-fx * ax_s[k] + fy * ax_c[k]);
                    float sigma = 0.62f + 0.015f * along;
                    float prof = flr_expf(-(perp * perp) / (2.0f * sigma * sigma));
                    float dec  = flr_expf(-along / (13.0f * spread * lam))
                               / (1.0f + along * 0.14f);
                    micro_star += prof * dec;
                }
                float bloom = flr_expf(-r / (4.5f * spread)) * 0.45f
                            + flr_expf(-r / (20.0f * spread * lam)) * 0.12f;
                val = (streak + micro_star * 0.52f + bloom) * tint_c;
            } else if (p->mode == FLR_MODE_GHOST_HALO) {
                /* Vintage single-coated spherical veiling glare + delicate chromatic ring */
                float core = flr_expf(-r / (4.2f * spread)) * 0.52f;
                float veil = flr_expf(-r / (24.0f * spread * lam)) * 0.18f;
                float ring_r = 12.5f * spread * lam;
                float dr = r - ring_r;
                float ring = flr_expf(-(dr * dr) / (2.0f * (3.0f * spread) * (3.0f * spread))) * 0.11f;
                val = (core + veil + ring) * tint_c;
            } else if (p->mode == FLR_MODE_DREAM) {
                /* Lush Black Pro-Mist / CineBloom multi-tier atmospheric scatter */
                float s_core = 3.0f * spread;
                float s_mid  = 11.5f * spread * (1.0f + 0.08f * (lam - 1.0f));
                float s_wide = 28.0f * spread * lam;
                float g1 = flr_expf(-r / s_core) * 0.56f;
                float g2 = flr_expf(-r / s_mid)  * 0.28f;
                float g3 = flr_expf(-r / s_wide) * 0.15f;
                val = (g1 + g2 + g3) * tint_c;
            } else { /* FLR_MODE_CROSS: Silky 4/8-point glamour cross-screen night sparkle */
                float ray_len = 28.0f * spread * lam;
                float spike_sum = 0.0f;
                uint32_t cross_axes = (half_rays > 4u) ? 4u : half_rays;
                for (uint32_t k = 0u; k < cross_axes; ++k) {
                    float along = flr_absf(fx * ax_c[k] + fy * ax_s[k]);
                    float perp  = flr_absf(-fx * ax_s[k] + fy * ax_c[k]);
                    float sigma = 0.78f + 0.017f * along;
                    float prof = flr_expf(-(perp * perp) / (2.0f * sigma * sigma));
                    float dec  = (1.0f / (1.0f + flr_powf(along / (5.0f * spread * lam), 1.18f)))
                               * flr_expf(-along / ray_len);
                    float shimmer = 1.0f + 0.28f * chroma * flr_cosf(along * (0.46f / lam));
                    spike_sum += prof * dec * shimmer;
                }
                float soft_halo = flr_expf(-r / (5.5f * spread)) * 0.45f
                                + flr_expf(-r / (18.0f * spread * lam)) * 0.13f;
                val = (spike_sum * 1.25f + soft_halo) * tint_c;
            }

            float v_win = val * win;
            uint32_t px = (uint32_t)((dx + (int32_t)FLR_FFT_N) & (int32_t)(FLR_FFT_N - 1u));
            row_re[px] = v_win;
            sum_k += v_win;
        }
    }

    float norm_ref = (sum_k > 1e-6f) ? (sum_k / flr_maxf(tint_c, 0.05f)) : 1.0f;
    float mode_gain = (p->mode == FLR_MODE_ANAMORPHIC) ? 1.18f
                    : (p->mode == FLR_MODE_STARBURST)  ? 1.85f
                    : (p->mode == FLR_MODE_DECIMA)     ? 1.35f
                    : (p->mode == FLR_MODE_GHOST_HALO) ? 1.10f
                    : (p->mode == FLR_MODE_DREAM)      ? 1.95f
                                                       : 1.75f;
    float scale = mode_gain / norm_ref;
    for (uint32_t i = 0u; i < FLR_FFT_PIXELS; ++i)
        re[i] *= scale;

    flr_fft2d_fwd_t_256(re, im, &s->fft_tbl);
    flr_fft2d_pack_psf_real_t(re, s->psf_hat[ch]);
}

static inline void flr_fft_convolve_channel(FlrHeapSlab *s, uint32_t ch,
                                            uint32_t gw, uint32_t gh) {
    float *re = s->fft_re[ch];
    float *im = s->fft_im[ch];
    const float *src = s->bright[ch];

    for (uint32_t i = 0u; i < FLR_FFT_PIXELS; ++i) {
        re[i] = 0.0f;
        im[i] = 0.0f;
    }
    for (uint32_t y = 0u; y < gh; ++y) {
        const float *sr = src + y * gw;
        float       *dr = re + y * FLR_FFT_N;
        for (uint32_t x = 0u; x < gw; ++x)
            dr[x] = sr[x];
    }

    flr_fft2d_fwd_t_256(re, im, &s->fft_tbl);
    flr_fft2d_mul_psf_real_t(re, im, s->psf_hat[ch]);
    flr_fft2d_inv_t_256(re, im, &s->fft_tbl);

    for (uint32_t y = 0u; y < gh; ++y) {
        float *dr = re + y * FLR_FFT_N;
        for (uint32_t x = 0u; x < gw; ++x) {
            if (dr[x] < 0.0f) dr[x] = 0.0f;
        }
    }
}

/* ============================================================================
 * Stage 2B: Sculpted Non-Periodic Anamorphic Streak Engine
 *
 * Uses vertical peak-pinching so large round sources (like a low sun) produce a
 * sculpted razor-bright central optical spine + silky tapered wings instead of a
 * flat rectangular horizontal ribbon! 0.0% wrap-around across 100% frame width.
 * ============================================================================ */

static inline void flr_add_anamorphic_streak_channel(FlrHeapSlab *s, uint32_t ch,
                                                     uint32_t gw, uint32_t gh,
                                                     const FlrParams *p) {
    if (p->mode != FLR_MODE_ANAMORPHIC && p->mode != FLR_MODE_DECIMA)
        return;

    const float spread = flr_clampf((float)p->spread * 0.01f, 0.40f, 1.80f);
    const float chroma = flr_clampf((float)p->chroma_pct * 0.01f, 0.0f, 1.50f);
    const int32_t tint_idx = (p->tint >= 0 && p->tint < FLR_TINT_COUNT) ? p->tint : 0;
    const float tint_c = k_flr_tint_rgb[tint_idx][ch];

    float len_bias = 1.0f;
    if (tint_idx == FLR_TINT_BLUE || tint_idx == FLR_TINT_TEAL || tint_idx == FLR_TINT_SILVER) {
        len_bias = (ch == 2u) ? 1.22f : (ch == 1u) ? 1.00f : 0.76f;
    } else if (tint_idx == FLR_TINT_AMBER || tint_idx == FLR_TINT_ROSE) {
        len_bias = (ch == 0u) ? 1.22f : (ch == 1u) ? 1.00f : 0.76f;
    } else {
        len_bias = (ch == 0u) ? 1.08f : (ch == 1u) ? 1.00f : 0.92f;
    }
    len_bias = 1.0f + (len_bias - 1.0f) * chroma;

    const float L_short = (p->mode == FLR_MODE_ANAMORPHIC ? 16.0f : 12.0f) * spread * len_bias;
    const float L_long  = (p->mode == FLR_MODE_ANAMORPHIC ? 68.0f : 42.0f) * spread * len_bias;
    const float a_s = flr_expf(-1.0f / flr_maxf(L_short, 2.0f));
    const float a_l = flr_expf(-1.0f / flr_maxf(L_long,  4.0f));
    const float g_s = (1.0f - a_s) * (p->mode == FLR_MODE_ANAMORPHIC ? 1.28f : 0.78f);
    const float g_l = (1.0f - a_l) * (p->mode == FLR_MODE_ANAMORPHIC ? 0.92f : 0.50f);

    const float *src = s->bright[ch];
    float *tmp = s->fft_im[ch];
    float *dst = s->fft_re[ch];

    /* Sculpted vertical peak-pinch: compare each row against its +-3 vertical neighbors
     * so the bright centerline of a sun/lamp gets full spine power while top/bottom edges
     * of large discs taper softly into a sculpted optical needle! */
    for (uint32_t y = 0u; y < gh; ++y) {
        uint32_t y_up = (y >= 3u) ? (y - 3u) : 0u;
        uint32_t y_dn = (y + 3u < gh) ? (y + 3u) : (gh - 1u);
        const float *sr = src + y * gw;
        const float *su = src + y_up * gw;
        const float *sd = src + y_dn * gw;
        float       *tr = tmp + y * gw;

        /* Causal pass (left -> right) */
        float cs = 0.0f, cl = 0.0f;
        for (uint32_t x = 0u; x < gw; ++x) {
            float v = sr[x];
            if (v > 1e-5f) {
                /* Vertical prominence factor: 1.0 for pinpoint lamps, tapered at disc rims */
                float v_nb = 0.5f * (su[x] + sd[x]);
                float pinch = 1.0f / (1.0f + 0.85f * v_nb);
                v *= (0.35f + 0.65f * pinch);
            }
            cs = v + a_s * cs;
            cl = v + a_l * cl;
            tr[x] = g_s * cs + g_l * cl;
        }
        /* Anti-causal pass (right -> left) */
        cs = 0.0f;
        cl = 0.0f;
        for (uint32_t xi = gw; xi > 0u; --xi) {
            uint32_t x = xi - 1u;
            float v = sr[x];
            if (v > 1e-5f) {
                float v_nb = 0.5f * (su[x] + sd[x]);
                float pinch = 1.0f / (1.0f + 0.85f * v_nb);
                v *= (0.35f + 0.65f * pinch);
            }
            cs = v + a_s * cs;
            cl = v + a_l * cl;
            tr[x] += g_s * (cs - v) + g_l * (cl - v);
        }
    }

    /* Sculpted 3-tap vertical optical waist [0.18, 0.64, 0.18] + subtle coating shimmer */
    for (uint32_t y = 0u; y < gh; ++y) {
        uint32_t ym = (y > 0u) ? (y - 1u) : 0u;
        uint32_t yp = (y + 1u < gh) ? (y + 1u) : (gh - 1u);
        const float *rm = tmp + ym * gw;
        const float *r0 = tmp + y  * gw;
        const float *rp = tmp + yp * gw;
        float       *dr = dst + y  * FLR_FFT_N;
        for (uint32_t x = 0u; x < gw; ++x) {
            float v = (0.18f * rm[x] + 0.64f * r0[x] + 0.18f * rp[x]) * tint_c;
            dr[x] += v;
        }
    }
}

/* ============================================================================
 * Stage 3: Decima Multi-Scale Defocused Optical Ghosts & Prismatic Halo Ring
 *
 * Key cinema refinements:
 *   1. Local-prominence gate strips flat overcast skies completely -> 0 sky trapezoids!
 *   2. Double-pass box defocus (r=4 -> quasi-Gaussian bokeh!) turns pinpoint lights
 *      into creamy out-of-focus cinema aperture orbs instead of tiny sharp dots!
 *   3. Asymmetric multi-element reflection spacing + soft post-blur!
 * ============================================================================ */

static inline float flr_sample_uv_zero(const float *buf, uint32_t gw, uint32_t gh,
                                       float u, float v) {
    /* Inverted comparison is NaN-safe: NaN returns 0.0f without float->uint32 UB */
    if (!(u > 0.0f && u < 1.0f && v > 0.0f && v < 1.0f) || gw < 2u || gh < 2u)
        return 0.0f;
    float fx = u * (float)(gw - 1u);
    float fy = v * (float)(gh - 1u);
    uint32_t x0 = (uint32_t)fx;
    uint32_t y0 = (uint32_t)fy;
    uint32_t x1 = (x0 + 1u < gw) ? (x0 + 1u) : x0;
    uint32_t y1 = (y0 + 1u < gh) ? (y0 + 1u) : y0;
    float ax = fx - (float)x0;
    float ay = fy - (float)y0;
    float v00 = buf[y0 * gw + x0];
    float v10 = buf[y0 * gw + x1];
    float v01 = buf[y1 * gw + x0];
    float v11 = buf[y1 * gw + x1];
    float top = v00 + ax * (v10 - v00);
    float bot = v01 + ax * (v11 - v01);
    return top + ay * (bot - top);
}

/* Build creamy bokeh-defocused ghost source into fft_im[0..2] (stride gw).
 * Strictly gates out flat bright sky regions (luma_grid > 0.35) so overcast
 * horizons NEVER project trapezoidal artifacts onto dark foregrounds! */
static inline void flr_prepare_ghost_source(FlrHeapSlab *s, uint32_t gw, uint32_t gh) {
    const uint32_t npix = gw * gh;
    /* Use upper half of fft_im[2] (past npix) as temp scratch when blurring ch 0 & 1,
     * and fft_im[0] past npix when blurring ch 2! Wait: FLR_FFT_PIXELS = 65536 and
     * FLR_GRID_MAX_PIX = 30720, so [32768..63487] inside fft_im[0] is ALWAYS free! */
    float *scratch = s->fft_im[0] + 32768u;
    float *gated   = s->fft_im[1] + 32768u;

    for (uint32_t c = 0u; c < 3u; ++c) {
        const float *src = s->bright[c];
        for (uint32_t i = 0u; i < npix; ++i) {
            /* Smoothly zero out giant flat bright sky regions & horizons (wide density > 0.34;
             * compact sun discs have density ~0.11 so they keep 100% full bokeh ghost energy!) */
            float sky_d = s->luma_grid[i];
            float gate  = 1.0f - flr_smoothstep(0.18f, 0.34f, sky_d);
            gated[i] = src[i] * gate;
        }
        /* Three-pass box blur (radius 2, 3, 3) converges to a circular isotropic Gaussian bokeh orb! */
        flr_box_blur_1ch(gated, scratch, s->fft_im[c], gw, gh, 2u);
        flr_box_blur_1ch(s->fft_im[c], scratch, gated, gw, gh, 3u);
        flr_box_blur_1ch(gated, scratch, s->fft_im[c], gw, gh, 3u);
    }
}

/* Asymmetric cinema lens internal reflection recipe (NOT evenly spaced dots!) */
typedef struct {
    float scale;     /* Coordinate scale around optical center: su = 0.5 + (0.5 - u) * scale */
    float weight;    /* Reflection intensity */
    float ca_shift;  /* Radial chromatic dispersion */
    float tint[3];   /* Lens element AR-coating tint */
} FlrGhostElem;

static const FlrGhostElem k_flr_ghosts[4] = {
    {  0.58f, 0.36f,  0.032f, { 0.68f, 1.12f, 1.38f } }, /* Broad opposite-side cyan-teal orb */
    {  1.15f, 0.32f, -0.040f, { 1.32f, 1.00f, 0.62f } }, /* Warm amber cinema bounce */
    {  1.72f, 0.22f,  0.052f, { 1.16f, 0.74f, 1.34f } }, /* Outer violet-magenta reflection */
    { -0.45f, 0.18f, -0.026f, { 0.80f, 1.26f, 0.94f } }, /* Same-side emerald inner bounce */
};

/* Render Decima defocused optical ghosts + prismatic halo ring for rows [gy0, gy1)
 * directly into s->fft_re[0..2] (stride FLR_FFT_N)! */
static inline void flr_render_ghosts_band(FlrHeapSlab *s,
                                          uint32_t gw, uint32_t gh,
                                          const FlrParams *p,
                                          uint32_t gy0, uint32_t gy1) {
    if (!s || !p || gw < 2u || gh < 2u || gw > FLR_GRID_MAX_W || gh > FLR_GRID_MAX_H)
        return;
    if (gy1 > gh) gy1 = gh;
    if (gy0 >= gy1) return;
    float ghost_gain = flr_clampf((float)p->ghost_pct * 0.01f, 0.0f, 1.50f);
    if (ghost_gain <= 1e-4f)
        return;

    float mode_g_mul = (p->mode == FLR_MODE_GHOST_HALO) ? 1.55f
                     : (p->mode == FLR_MODE_DECIMA)     ? 1.15f
                     : (p->mode == FLR_MODE_ANAMORPHIC) ? 0.75f
                     : (p->mode == FLR_MODE_DREAM)      ? 0.40f
                                                        : 0.45f;
    float mode_h_mul = (p->mode == FLR_MODE_GHOST_HALO) ? 1.50f
                     : (p->mode == FLR_MODE_DECIMA)     ? 1.10f
                     : (p->mode == FLR_MODE_ANAMORPHIC) ? 0.65f
                                                        : 0.30f;

    const float chroma = flr_clampf((float)p->chroma_pct * 0.01f, 0.0f, 1.50f);
    const int32_t tint_idx = (p->tint >= 0 && p->tint < FLR_TINT_COUNT) ? p->tint : 0;
    const float tr = 0.58f + 0.42f * k_flr_tint_rgb[tint_idx][0];
    const float tg = 0.58f + 0.42f * k_flr_tint_rgb[tint_idx][1];
    const float tb = 0.58f + 0.42f * k_flr_tint_rgb[tint_idx][2];
    const float aspect = (float)gw / (float)gh;
    const float inv_aspect = 1.0f / aspect;
    /* Anamorphic lenses stretch internal bokeh into classic vertical ovals */
    const float anam_x = (p->mode == FLR_MODE_ANAMORPHIC) ? 1.28f : 1.0f;
    const float anam_y = (p->mode == FLR_MODE_ANAMORPHIC) ? 0.82f : 1.0f;

    const float *src_r = s->fft_im[0];
    const float *src_g = s->fft_im[1];
    const float *src_b = s->fft_im[2];

    const float inv_gw = 1.0f / (float)(gw - 1u);
    const float inv_gh = 1.0f / (float)(gh - 1u);

    for (uint32_t y = gy0; y < gy1; ++y) {
        float v = (float)y * inv_gh;
        float dv = 0.5f - v;
        float *out_r = s->fft_re[0] + y * FLR_FFT_N;
        float *out_g = s->fft_re[1] + y * FLR_FFT_N;
        float *out_b = s->fft_re[2] + y * FLR_FFT_N;

        for (uint32_t x = 0u; x < gw; ++x) {
            float u = (float)x * inv_gw;
            float du = 0.5f - u;
            float r_ax = flr_sqrtf((du * aspect) * (du * aspect) + dv * dv);

            float g_r = 0.0f, g_g = 0.0f, g_b = 0.0f;

            /* 1) 4 Asymmetric Multi-Element Defocused Cinema Ghosts */
            for (uint32_t k = 0u; k < 4u; ++k) {
                const FlrGhostElem *ge = &k_flr_ghosts[k];
                float su = 0.5f + du * (ge->scale * anam_x);
                float sv = 0.5f + dv * (ge->scale * anam_y);

                float sdx = su - 0.5f;
                float sdy = sv - 0.5f;
                float sr  = flr_sqrtf(sdx * sdx + sdy * sdy);
                /* Smooth cat's-eye edge vignetting */
                float vig = 1.0f - flr_clampf(sr * 1.45f, 0.0f, 1.0f);
                vig = vig * vig;
                if (vig <= 1e-4f) continue;

                float ca = ge->ca_shift * chroma;
                float sr_r = flr_sample_uv_zero(src_r, gw, gh, su + du * ca, sv + dv * ca);
                float sr_g = flr_sample_uv_zero(src_g, gw, gh, su,           sv);
                float sr_b = flr_sample_uv_zero(src_b, gw, gh, su - du * ca, sv - dv * ca);

                float w = ge->weight * vig;
                g_r += sr_r * w * ge->tint[0];
                g_g += sr_g * w * ge->tint[1];
                g_b += sr_b * w * ge->tint[2];
            }

            /* 2) Silky Off-Axis Prismatic Chromatic Halo Arc */
            if (r_ax > 0.05f) {
                float inv_r = 1.0f / r_ax;
                float dir_u = (du * aspect) * inv_r * inv_aspect;
                float dir_v = dv * inv_r;
                const float halo_rad = 0.44f;
                const float halo_ca  = 0.030f * chroma;
                float mu = 1.0f - u;
                float mv = 1.0f - v;

                float dr_h = r_ax - halo_rad;
                float ring_env = flr_expf(-(dr_h * dr_h) / (2.0f * 0.14f * 0.14f));
                float edge_w = 1.0f - flr_smoothstep(0.58f, 0.86f, r_ax);
                float hw = ring_env * edge_w * 0.40f * mode_h_mul;

                if (hw > 1e-4f) {
                    g_r += flr_sample_uv_zero(src_r, gw, gh,
                                              mu + dir_u * (halo_rad + halo_ca),
                                              mv + dir_v * (halo_rad + halo_ca)) * hw * 1.12f;
                    g_g += flr_sample_uv_zero(src_g, gw, gh,
                                              mu + dir_u * halo_rad,
                                              mv + dir_v * halo_rad) * hw * 1.00f;
                    g_b += flr_sample_uv_zero(src_b, gw, gh,
                                              mu + dir_u * (halo_rad - halo_ca),
                                              mv + dir_v * (halo_rad - halo_ca)) * hw * 1.16f;
                }
            }

            float gs = ghost_gain * mode_g_mul;
            out_r[x] += g_r * gs * tr;
            out_g[x] += g_g * gs * tg;
            out_b[x] += g_b * gs * tb;
        }
    }
}

/* ============================================================================
 * Stage 4: Full-Resolution 24MP NV16/NV12 Filmic Compositing + 4x4 Bayer Dither
 * ============================================================================ */

static inline float flr_filmic_add(float base_lin, float flare_lin, int is_vlog) {
    if (flare_lin <= 1e-6f)
        return base_lin;
    if (is_vlog) {
        return base_lin + flare_lin * 1.45f;
    }
    /* Smooth C-infinity filmic soft-shoulder screen-additive blend:
     * preserves rich colored streaks on dark skies & silky incandescent cores! */
    float f_soft = flare_lin / (1.0f + 0.80f * flare_lin);
    float out = base_lin + (1.0f - base_lin) * f_soft;
    out += 0.14f * flare_lin * (1.0f - out);
    return (out > 1.0f) ? 1.0f : out;
}

static inline void flr_composite_rows(const FlrHeapSlab *s,
                                      const FlrFramePlan *plan,
                                      uint8_t *y_base, uint8_t *c_base,
                                      uint32_t full_w, uint32_t phys_h,
                                      uint32_t ys, uint32_t cs,
                                      uint32_t phys_row0, uint32_t phys_step,
                                      int is_nv16,
                                      uint32_t row0, uint32_t row1) {
    if (!s || !plan || !y_base || !c_base || full_w < 2u || phys_h == 0u ||
        plan->gw < 2u || plan->gh < 2u ||
        plan->gw > FLR_GRID_MAX_W || plan->gh > FLR_GRID_MAX_H || row0 >= row1)
        return;

    const FlrTfLut *tf = &s->tf;
    const int is_vlog = (tf->cs == FLR_CS_VLOG);
    const uint32_t gw = plan->gw;
    const uint32_t gh = plan->gh;
    const float escale = plan->energy_scale;

    const float *fr_plane = s->fft_re[0];
    const float *fg_plane = s->fft_re[1];
    const float *fb_plane = s->fft_re[2];

    const float scale_x = (float)(gw - 1u) / (float)(full_w - 1u);
    const float scale_y = (phys_h > 1u) ? ((float)(gh - 1u) / (float)(phys_h - 1u)) : 0.0f;

    if (!is_nv16) {
        /* NV12 (4:2:0) 2-row paired compositing:
         * Reads the original shared CbCr pair ONCE for both even row (r) and odd row (r+1),
         * writes both Y rows without dirty-chroma re-read, and writes the 2x2 averaged
         * chroma once! Eliminates 2-row zipper artifacts completely. */
        for (uint32_t r = row0; r < row1; ) {
            int has_r1 = ((r & 1u) == 0u && (r + 1u) < row1);
            uint32_t pr0 = phys_row0 + r * phys_step;
            if (pr0 >= phys_h) pr0 = phys_h - 1u;
            uint32_t pr1 = has_r1 ? (phys_row0 + (r + 1u) * phys_step) : pr0;
            if (pr1 >= phys_h) pr1 = phys_h - 1u;

            float gy0_f = (float)pr0 * scale_y;
            uint32_t g0a = (uint32_t)gy0_f, g0b = (g0a + 1u < gh) ? (g0a + 1u) : g0a;
            float ay0 = gy0_f - (float)g0a;
            float wy0_1 = ay0 * ay0 * (3.0f - 2.0f * ay0), wy0_0 = 1.0f - wy0_1;

            float gy1_f = (float)pr1 * scale_y;
            uint32_t g1a = (uint32_t)gy1_f, g1b = (g1a + 1u < gh) ? (g1a + 1u) : g1a;
            float ay1 = gy1_f - (float)g1a;
            float wy1_1 = ay1 * ay1 * (3.0f - 2.0f * ay1), wy1_0 = 1.0f - wy1_1;

            uint8_t *yp0 = y_base + r * ys;
            uint8_t *yp1 = has_r1 ? (y_base + (r + 1u) * ys) : yp0;
            uint8_t *cp  = c_base + (r >> 1) * cs;
            const float *bayer0 = k_flr_bayer4[pr0 & 3u];
            const float *bayer1 = k_flr_bayer4[pr1 & 3u];
            const float *bayerc = k_flr_bayer4[(pr0 >> 1) & 3u];

            for (uint32_t x = 0u; x + 1u < full_w; x += 2u) {
                float gx0_f = (float)x * scale_x;
                uint32_t gx0 = (uint32_t)gx0_f, gx0_n = (gx0 + 1u < gw) ? (gx0 + 1u) : gx0;
                float ax0 = gx0_f - (float)gx0;

                float gx1_f = (float)(x + 1u) * scale_x;
                uint32_t gx1 = (uint32_t)gx1_f, gx1_n = (gx1 + 1u < gw) ? (gx1 + 1u) : gx1;
                float ax1 = gx1_f - (float)gx1;

                /* Row 0 flare RGB at x, x+1 */
                float f00_r = ((fr_plane[g0a * FLR_FFT_N + gx0] * wy0_0 + fr_plane[g0b * FLR_FFT_N + gx0] * wy0_1) * (1.0f - ax0) +
                               (fr_plane[g0a * FLR_FFT_N + gx0_n] * wy0_0 + fr_plane[g0b * FLR_FFT_N + gx0_n] * wy0_1) * ax0) * escale;
                float f00_g = ((fg_plane[g0a * FLR_FFT_N + gx0] * wy0_0 + fg_plane[g0b * FLR_FFT_N + gx0] * wy0_1) * (1.0f - ax0) +
                               (fg_plane[g0a * FLR_FFT_N + gx0_n] * wy0_0 + fg_plane[g0b * FLR_FFT_N + gx0_n] * wy0_1) * ax0) * escale;
                float f00_b = ((fb_plane[g0a * FLR_FFT_N + gx0] * wy0_0 + fb_plane[g0b * FLR_FFT_N + gx0] * wy0_1) * (1.0f - ax0) +
                               (fb_plane[g0a * FLR_FFT_N + gx0_n] * wy0_0 + fb_plane[g0b * FLR_FFT_N + gx0_n] * wy0_1) * ax0) * escale;

                float f01_r = ((fr_plane[g0a * FLR_FFT_N + gx1] * wy0_0 + fr_plane[g0b * FLR_FFT_N + gx1] * wy0_1) * (1.0f - ax1) +
                               (fr_plane[g0a * FLR_FFT_N + gx1_n] * wy0_0 + fr_plane[g0b * FLR_FFT_N + gx1_n] * wy0_1) * ax1) * escale;
                float f01_g = ((fg_plane[g0a * FLR_FFT_N + gx1] * wy0_0 + fg_plane[g0b * FLR_FFT_N + gx1] * wy0_1) * (1.0f - ax1) +
                               (fg_plane[g0a * FLR_FFT_N + gx1_n] * wy0_0 + fg_plane[g0b * FLR_FFT_N + gx1_n] * wy0_1) * ax1) * escale;
                float f01_b = ((fb_plane[g0a * FLR_FFT_N + gx1] * wy0_0 + fb_plane[g0b * FLR_FFT_N + gx1] * wy0_1) * (1.0f - ax1) +
                               (fb_plane[g0a * FLR_FFT_N + gx1_n] * wy0_0 + fb_plane[g0b * FLR_FFT_N + gx1_n] * wy0_1) * ax1) * escale;

                /* Row 1 flare RGB at x, x+1 */
                float f10_r = f00_r, f10_g = f00_g, f10_b = f00_b;
                float f11_r = f01_r, f11_g = f01_g, f11_b = f01_b;
                if (has_r1) {
                    f10_r = ((fr_plane[g1a * FLR_FFT_N + gx0] * wy1_0 + fr_plane[g1b * FLR_FFT_N + gx0] * wy1_1) * (1.0f - ax0) +
                             (fr_plane[g1a * FLR_FFT_N + gx0_n] * wy1_0 + fr_plane[g1b * FLR_FFT_N + gx0_n] * wy1_1) * ax0) * escale;
                    f10_g = ((fg_plane[g1a * FLR_FFT_N + gx0] * wy1_0 + fg_plane[g1b * FLR_FFT_N + gx0] * wy1_1) * (1.0f - ax0) +
                             (fg_plane[g1a * FLR_FFT_N + gx0_n] * wy1_0 + fg_plane[g1b * FLR_FFT_N + gx0_n] * wy1_1) * ax0) * escale;
                    f10_b = ((fb_plane[g1a * FLR_FFT_N + gx0] * wy1_0 + fb_plane[g1b * FLR_FFT_N + gx0] * wy1_1) * (1.0f - ax0) +
                             (fb_plane[g1a * FLR_FFT_N + gx0_n] * wy1_0 + fb_plane[g1b * FLR_FFT_N + gx0_n] * wy1_1) * ax0) * escale;

                    f11_r = ((fr_plane[g1a * FLR_FFT_N + gx1] * wy1_0 + fr_plane[g1b * FLR_FFT_N + gx1] * wy1_1) * (1.0f - ax1) +
                             (fr_plane[g1a * FLR_FFT_N + gx1_n] * wy1_0 + fr_plane[g1b * FLR_FFT_N + gx1_n] * wy1_1) * ax1) * escale;
                    f11_g = ((fg_plane[g1a * FLR_FFT_N + gx1] * wy1_0 + fg_plane[g1b * FLR_FFT_N + gx1] * wy1_1) * (1.0f - ax1) +
                             (fg_plane[g1a * FLR_FFT_N + gx1_n] * wy1_0 + fg_plane[g1b * FLR_FFT_N + gx1_n] * wy1_1) * ax1) * escale;
                    f11_b = ((fb_plane[g1a * FLR_FFT_N + gx1] * wy1_0 + fb_plane[g1b * FLR_FFT_N + gx1] * wy1_1) * (1.0f - ax1) +
                             (fb_plane[g1a * FLR_FFT_N + gx1_n] * wy1_0 + fb_plane[g1b * FLR_FFT_N + gx1_n] * wy1_1) * ax1) * escale;
                }

                float fm0 = flr_maxf(flr_maxf(f00_r, f00_g), flr_maxf(f00_b, flr_maxf(f01_r, flr_maxf(f01_g, f01_b))));
                float fm1 = flr_maxf(flr_maxf(f10_r, f10_g), flr_maxf(f10_b, flr_maxf(f11_r, flr_maxf(f11_g, f11_b))));
                if (flr_maxf(fm0, fm1) < 1.5e-4f)
                    continue;

                uint8_t cb8 = cp[x];
                uint8_t cr8 = cp[x + 1u];

                float r00, g00, b00, r01, g01, b01;
                flr_ycbcr_to_lin_rgb(tf, yp0[x],      cb8, cr8, &r00, &g00, &b00);
                flr_ycbcr_to_lin_rgb(tf, yp0[x + 1u], cb8, cr8, &r01, &g01, &b01);
                float er00 = flr_tf_encode_u8(tf, flr_filmic_add(r00, f00_r, is_vlog));
                float eg00 = flr_tf_encode_u8(tf, flr_filmic_add(g00, f00_g, is_vlog));
                float eb00 = flr_tf_encode_u8(tf, flr_filmic_add(b00, f00_b, is_vlog));
                float er01 = flr_tf_encode_u8(tf, flr_filmic_add(r01, f01_r, is_vlog));
                float eg01 = flr_tf_encode_u8(tf, flr_filmic_add(g01, f01_g, is_vlog));
                float eb01 = flr_tf_encode_u8(tf, flr_filmic_add(b01, f01_b, is_vlog));

                yp0[x]      = flr_round_u8_dither(0.299f * er00 + 0.587f * eg00 + 0.114f * eb00, bayer0[x & 3u]);
                yp0[x + 1u] = flr_round_u8_dither(0.299f * er01 + 0.587f * eg01 + 0.114f * eb01, bayer0[(x + 1u) & 3u]);

                float erm, egm, ebm;
                if (has_r1) {
                    float r10, g10, b10, r11, g11, b11;
                    flr_ycbcr_to_lin_rgb(tf, yp1[x],      cb8, cr8, &r10, &g10, &b10);
                    flr_ycbcr_to_lin_rgb(tf, yp1[x + 1u], cb8, cr8, &r11, &g11, &b11);
                    float er10 = flr_tf_encode_u8(tf, flr_filmic_add(r10, f10_r, is_vlog));
                    float eg10 = flr_tf_encode_u8(tf, flr_filmic_add(g10, f10_g, is_vlog));
                    float eb10 = flr_tf_encode_u8(tf, flr_filmic_add(b10, f10_b, is_vlog));
                    float er11 = flr_tf_encode_u8(tf, flr_filmic_add(r11, f11_r, is_vlog));
                    float eg11 = flr_tf_encode_u8(tf, flr_filmic_add(g11, f11_g, is_vlog));
                    float eb11 = flr_tf_encode_u8(tf, flr_filmic_add(b11, f11_b, is_vlog));
                    yp1[x]      = flr_round_u8_dither(0.299f * er10 + 0.587f * eg10 + 0.114f * eb10, bayer1[x & 3u]);
                    yp1[x + 1u] = flr_round_u8_dither(0.299f * er11 + 0.587f * eg11 + 0.114f * eb11, bayer1[(x + 1u) & 3u]);
                    erm = 0.25f * (er00 + er01 + er10 + er11);
                    egm = 0.25f * (eg00 + eg01 + eg10 + eg11);
                    ebm = 0.25f * (eb00 + eb01 + eb10 + eb11);
                } else {
                    erm = 0.5f * (er00 + er01);
                    egm = 0.5f * (eg00 + eg01);
                    ebm = 0.5f * (eb00 + eb01);
                }
                float cb_o = -0.168736f * erm - 0.331264f * egm + 0.500000f * ebm + 128.0f;
                float cr_o =  0.500000f * erm - 0.418688f * egm - 0.081312f * ebm + 128.0f;
                float dc = bayerc[(x >> 1) & 3u];
                cp[x]      = flr_round_u8_dither(cb_o, dc);
                cp[x + 1u] = flr_round_u8_dither(cr_o, -dc);
            }

            /* Odd trailing pixel (if full_w is odd) */
            if ((full_w & 1u) != 0u) {
                uint32_t x = full_w - 1u;
                uint32_t cx = (x >= 2u) ? ((x - 1u) & ~1u) : 0u;
                float gx_f = (float)x * scale_x;
                uint32_t gx = (uint32_t)gx_f, gx_n = (gx + 1u < gw) ? (gx + 1u) : gx;
                float ax = gx_f - (float)gx;
                for (uint32_t sub = 0u; sub < (has_r1 ? 2u : 1u); ++sub) {
                    uint32_t ga = sub ? g1a : g0a, gb = sub ? g1b : g0b;
                    float w0 = sub ? wy1_0 : wy0_0, w1 = sub ? wy1_1 : wy0_1;
                    float fr = ((fr_plane[ga * FLR_FFT_N + gx] * w0 + fr_plane[gb * FLR_FFT_N + gx] * w1) * (1.0f - ax) +
                                (fr_plane[ga * FLR_FFT_N + gx_n] * w0 + fr_plane[gb * FLR_FFT_N + gx_n] * w1) * ax) * escale;
                    float fg = ((fg_plane[ga * FLR_FFT_N + gx] * w0 + fg_plane[gb * FLR_FFT_N + gx] * w1) * (1.0f - ax) +
                                (fg_plane[ga * FLR_FFT_N + gx_n] * w0 + fg_plane[gb * FLR_FFT_N + gx_n] * w1) * ax) * escale;
                    float fb = ((fb_plane[ga * FLR_FFT_N + gx] * w0 + fb_plane[gb * FLR_FFT_N + gx] * w1) * (1.0f - ax) +
                                (fb_plane[ga * FLR_FFT_N + gx_n] * w0 + fb_plane[gb * FLR_FFT_N + gx_n] * w1) * ax) * escale;
                    if (flr_maxf(fr, flr_maxf(fg, fb)) >= 1.5e-4f) {
                        uint8_t *yrow = sub ? yp1 : yp0;
                        const float *brow = sub ? bayer1 : bayer0;
                        float r0, g0, b0;
                        flr_ycbcr_to_lin_rgb(tf, yrow[x], cp[cx], cp[cx + 1u], &r0, &g0, &b0);
                        float er = flr_tf_encode_u8(tf, flr_filmic_add(r0, fr, is_vlog));
                        float eg = flr_tf_encode_u8(tf, flr_filmic_add(g0, fg, is_vlog));
                        float eb = flr_tf_encode_u8(tf, flr_filmic_add(b0, fb, is_vlog));
                        yrow[x] = flr_round_u8_dither(0.299f * er + 0.587f * eg + 0.114f * eb, brow[x & 3u]);
                    }
                }
            }
            r += has_r1 ? 2u : 1u;
        }
        return;
    }

    for (uint32_t r = row0; r < row1; ++r) {
        uint32_t pr = phys_row0 + r * phys_step;
        if (pr >= phys_h) pr = phys_h - 1u;

        float gy_f = (float)pr * scale_y;
        uint32_t gy0 = (uint32_t)gy_f;
        uint32_t gy1 = (gy0 + 1u < gh) ? (gy0 + 1u) : gy0;
        float ay = gy_f - (float)gy0;
        float ay_s = ay * ay * (3.0f - 2.0f * ay);
        float wy0 = 1.0f - ay_s;
        float wy1 = ay_s;

        const float *fr0 = fr_plane + gy0 * FLR_FFT_N;
        const float *fr1 = fr_plane + gy1 * FLR_FFT_N;
        const float *fg0 = fg_plane + gy0 * FLR_FFT_N;
        const float *fg1 = fg_plane + gy1 * FLR_FFT_N;
        const float *fb0 = fb_plane + gy0 * FLR_FFT_N;
        const float *fb1 = fb_plane + gy1 * FLR_FFT_N;

        uint8_t *yp = y_base + r * ys;
        uint8_t *cp = c_base + r * cs;
        const float *bayer_row = k_flr_bayer4[pr & 3u];

        uint32_t x = 0u;
        for (; x + 1u < full_w; x += 2u) {
            float gx0_f = (float)x * scale_x;
            uint32_t gx0 = (uint32_t)gx0_f;
            uint32_t gx0_n = (gx0 + 1u < gw) ? (gx0 + 1u) : gx0;
            float ax0 = gx0_f - (float)gx0;

            float f0_r = ((fr0[gx0] * wy0 + fr1[gx0] * wy1) * (1.0f - ax0) +
                          (fr0[gx0_n] * wy0 + fr1[gx0_n] * wy1) * ax0) * escale;
            float f0_g = ((fg0[gx0] * wy0 + fg1[gx0] * wy1) * (1.0f - ax0) +
                          (fg0[gx0_n] * wy0 + fg1[gx0_n] * wy1) * ax0) * escale;
            float f0_b = ((fb0[gx0] * wy0 + fb1[gx0] * wy1) * (1.0f - ax0) +
                          (fb0[gx0_n] * wy0 + fb1[gx0_n] * wy1) * ax0) * escale;

            float gx1_f = (float)(x + 1u) * scale_x;
            uint32_t gx1 = (uint32_t)gx1_f;
            uint32_t gx1_n = (gx1 + 1u < gw) ? (gx1 + 1u) : gx1;
            float ax1 = gx1_f - (float)gx1;

            float f1_r = ((fr0[gx1] * wy0 + fr1[gx1] * wy1) * (1.0f - ax1) +
                          (fr0[gx1_n] * wy0 + fr1[gx1_n] * wy1) * ax1) * escale;
            float f1_g = ((fg0[gx1] * wy0 + fg1[gx1] * wy1) * (1.0f - ax1) +
                          (fg0[gx1_n] * wy0 + fg1[gx1_n] * wy1) * ax1) * escale;
            float f1_b = ((fb0[gx1] * wy0 + fb1[gx1] * wy1) * (1.0f - ax1) +
                          (fb0[gx1_n] * wy0 + fb1[gx1_n] * wy1) * ax1) * escale;

            float fmax = flr_maxf(flr_maxf(f0_r, f0_g), flr_maxf(f0_b, flr_maxf(f1_r, flr_maxf(f1_g, f1_b))));
            if (fmax < 1.5e-4f)
                continue;

            uint8_t cb8 = cp[x];
            uint8_t cr8 = cp[x + 1u];

            float r0, g0, b0, r1, g1, b1;
            flr_ycbcr_to_lin_rgb(tf, yp[x],      cb8, cr8, &r0, &g0, &b0);
            flr_ycbcr_to_lin_rgb(tf, yp[x + 1u], cb8, cr8, &r1, &g1, &b1);

            r0 = flr_filmic_add(r0, f0_r, is_vlog);
            g0 = flr_filmic_add(g0, f0_g, is_vlog);
            b0 = flr_filmic_add(b0, f0_b, is_vlog);
            r1 = flr_filmic_add(r1, f1_r, is_vlog);
            g1 = flr_filmic_add(g1, f1_g, is_vlog);
            b1 = flr_filmic_add(b1, f1_b, is_vlog);

            float er0 = flr_tf_encode_u8(tf, r0);
            float eg0 = flr_tf_encode_u8(tf, g0);
            float eb0 = flr_tf_encode_u8(tf, b0);
            float er1 = flr_tf_encode_u8(tf, r1);
            float eg1 = flr_tf_encode_u8(tf, g1);
            float eb1 = flr_tf_encode_u8(tf, b1);

            float y0_o = 0.299f * er0 + 0.587f * eg0 + 0.114f * eb0;
            float y1_o = 0.299f * er1 + 0.587f * eg1 + 0.114f * eb1;

            yp[x]      = flr_round_u8_dither(y0_o, bayer_row[x & 3u]);
            yp[x + 1u] = flr_round_u8_dither(y1_o, bayer_row[(x + 1u) & 3u]);

            float erm = 0.5f * (er0 + er1);
            float egm = 0.5f * (eg0 + eg1);
            float ebm = 0.5f * (eb0 + eb1);
            float cb_o = -0.168736f * erm - 0.331264f * egm + 0.500000f * ebm + 128.0f;
            float cr_o =  0.500000f * erm - 0.418688f * egm - 0.081312f * ebm + 128.0f;
            float dc = bayer_row[(x >> 1) & 3u];
            cp[x]      = flr_round_u8_dither(cb_o, dc);
            cp[x + 1u] = flr_round_u8_dither(cr_o, -dc);
        }

        if (x < full_w) {
            float gx_f = (float)x * scale_x;
            uint32_t gx = (uint32_t)gx_f;
            uint32_t gx_n = (gx + 1u < gw) ? (gx + 1u) : gx;
            float ax = gx_f - (float)gx;
            float fr = ((fr0[gx] * wy0 + fr1[gx] * wy1) * (1.0f - ax) +
                        (fr0[gx_n] * wy0 + fr1[gx_n] * wy1) * ax) * escale;
            float fg = ((fg0[gx] * wy0 + fg1[gx] * wy1) * (1.0f - ax) +
                        (fg0[gx_n] * wy0 + fg1[gx_n] * wy1) * ax) * escale;
            float fb = ((fb0[gx] * wy0 + fb1[gx] * wy1) * (1.0f - ax) +
                        (fb0[gx_n] * wy0 + fb1[gx_n] * wy1) * ax) * escale;
            if (flr_maxf(fr, flr_maxf(fg, fb)) >= 1.5e-4f) {
                uint32_t cx = (x >= 2u) ? (x - 1u) : 0u;
                float r0, g0, b0;
                flr_ycbcr_to_lin_rgb(tf, yp[x], cp[cx & ~1u], cp[(cx & ~1u) + 1u], &r0, &g0, &b0);
                r0 = flr_filmic_add(r0, fr, is_vlog);
                g0 = flr_filmic_add(g0, fg, is_vlog);
                b0 = flr_filmic_add(b0, fb, is_vlog);
                float er = flr_tf_encode_u8(tf, r0);
                float eg = flr_tf_encode_u8(tf, g0);
                float eb = flr_tf_encode_u8(tf, b0);
                float yo = 0.299f * er + 0.587f * eg + 0.114f * eb;
                yp[x] = flr_round_u8_dither(yo, bayer_row[x & 3u]);
            }
        }
    }
}

static inline void flr_process_frame_st(FlrHeapSlab *s, FlrFramePlan *plan,
                                        const FlrParams *p, uint8_t cs,
                                        uint8_t *y_buf, uint8_t *c_buf,
                                        uint32_t w, uint32_t h,
                                        uint32_t ys, uint32_t cs_stride,
                                        int is_nv16) {
    flr_ensure_tf(s, cs);
    plan->cs = cs;
    flr_compute_grid(w, h, &plan->gw, &plan->gh);
    plan->pad_x = FLR_FFT_N - plan->gw;
    plan->pad_y = FLR_FFT_N - plan->gh;

    flr_extract_band(s, y_buf, c_buf, w, h, ys, cs_stride, is_nv16,
                     plan->gw, plan->gh, 0u, plan->gh);
    flr_meter_and_threshold(s, plan, p);

    if (!flr_psf_key_matches(&s->psf_key, plan->gw, plan->gh, p)) {
        for (uint32_t ch = 0u; ch < 3u; ++ch)
            flr_synth_psf_channel(s, ch, plan->gw, plan->gh, p);
        s->psf_key.valid      = 1u;
        s->psf_key.gw         = plan->gw;
        s->psf_key.gh         = plan->gh;
        s->psf_key.mode       = p->mode;
        s->psf_key.tint       = p->tint;
        s->psf_key.spread     = p->spread;
        s->psf_key.blades_idx = p->blades_idx;
        s->psf_key.angle_deg  = p->angle_deg;
        s->psf_key.chroma_pct = p->chroma_pct;
    }

    for (uint32_t ch = 0u; ch < 3u; ++ch) {
        flr_fft_convolve_channel(s, ch, plan->gw, plan->gh);
        flr_add_anamorphic_streak_channel(s, ch, plan->gw, plan->gh, p);
    }

    if (p->ghost_pct > 0) {
        flr_prepare_ghost_source(s, plan->gw, plan->gh);
        flr_render_ghosts_band(s, plan->gw, plan->gh, p, 0u, plan->gh);
    }

    flr_composite_rows(s, plan, y_buf, c_buf, w, h, ys, cs_stride, 0u, 1u, is_nv16, 0u, h);
}

#endif /* FLARE_ENGINE_H */
