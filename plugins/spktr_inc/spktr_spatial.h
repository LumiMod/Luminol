#ifndef SPKTR_SPATIAL_H
#define SPKTR_SPATIAL_H

#include <stdint.h>
#include "spktr_math.h"
#include "spktr_engine.h"

/* ============================================================================
 * 24MP Physical Linear-Irradiance Optics & Spatial Film FX for Lumix DC-S5
 * Full Physical Parity with upstream andreavolpato/spektrafilm
 * (Zero-libc, Zero-libm, Zero-Malloc, Stack <= 512 B per call!)
 *
 * Pre-LUT Linear Emulsion-Space Optical Pipeline:
 *   1. Camera Linear RGB -> Film Emulsion Raw via film_raw_mat (3x3, >= 0)
 *   2. Exact upstream highlight reconstruction (boost_highlights:
 *      boost_range=0.3, protect_ev=4.0, midgray=0.184)
 *   3. Optical Diffusion Filters (all 4 upstream families verbatim,
 *      exact 3-Gaussian exponential mixture surrogate + reflect boundary,
 *      tight core < 0.45 cells promoted to full-res symmetric 5-tap HF!)
 *   4. In-Emulsion Scatter (core Gaussian + 3-Gaussian exponential tail;
 *      sub-cell components in full-res 5-tap HF, >= 0.45 cells in LR pyramid)
 *   5. Physical 3-Bounce Film Halation (rho=0.5 -> [4/7, 2/7, 1/7], exact
 *      energy-conserving renormalization 1 / (1 + a_tot))
 *   6. Exact Algebraic Factorization with 100.00% DC Energy Conservation:
 *        E_out[c] = direct_m[c] * E[c](x)
 *                 + hf_k[c][0] * E[c](x)
 *                 + hf_k[c][1] * (E[c](x-1) + E[c](x+1))
 *                 + hf_k[c][2] * (E[c](x-2) + E[c](x+2))
 *                 + bilinear(opt_acc[c])
 *      where (direct_m[c] + hf_sum[c]) + sum_lr_w[c] == 1.0f exactly,
 *      followed by Film Raw -> Camera Linear RGB via film_raw_inv!
 *
 * Post-LUT Spatial Film FX (Stateless, Race-Free, Zero Strip Seams):
 *   7. Symmetric Scanner Unsharp Mask (3x3 Gaussian [1,2,1;2,4,2;1,2,1]/16
 *      when up_y & dn_y provided, else symmetric 5-tap [1,4,6,4,1]/16)
 *   8. Deterministic Coordinate-Hashed Silver-Halide Dye-Cloud Grain
 *      driven by physical Q4 per-luma tables (grain_y_sig/cb_sig/cr_sig)
 *      with symmetric 3x3 dye-cloud blur on Y, Cb, and Cr!
 * ============================================================================ */

#define SPK_OPT_MAX_W     420u
#define SPK_OPT_MAX_H     280u
#define SPK_OPT_MAX_PIX   (SPK_OPT_MAX_W * SPK_OPT_MAX_H) /* 117,600 floats/plane */
#define SPK_OPT_MAX_DIM   420u
#define SPK_MAX_ROW_W     6144u
#define SPK_GRAIN_RING_W  (SPK_MAX_ROW_W + 16u)        /* 6160 B per luma hash row */
#define SPK_GRAIN_RING_CW ((SPK_MAX_ROW_W >> 1) + 16u) /* 3088 B per chroma hash row */

/* Per-worker 3-row rolling hash ring buffer for 100% bit-exact 3x3 dye-cloud grain
 * (eliminates 2/3 redundant vertical hashing across consecutive rows in a strip!) */
typedef struct __attribute__((aligned(64))) {
    uint32_t y_seed;
    uint32_t y_w;
    uint32_t y_row_id[3];
    uint8_t  y_valid[3];
    uint8_t  y_pad[5];
    int8_t   y_buf[3][SPK_GRAIN_RING_W];

    uint32_t c_seed;
    uint32_t c_w;
    uint32_t c_row_id[3];
    uint8_t  c_valid[3];
    uint8_t  c_pad[5];
    int8_t   cb_buf[3][SPK_GRAIN_RING_CW];
    int8_t   cr_buf[3][SPK_GRAIN_RING_CW];
} SpkGrainRing;

static inline void spk_grain_ring_reset(SpkGrainRing *ring) {
    if (!ring) return;
    ring->y_valid[0] = ring->y_valid[1] = ring->y_valid[2] = 0u;
    ring->c_valid[0] = ring->c_valid[1] = ring->c_valid[2] = 0u;
}

/* Per-worker 64B-aligned scratchpad for NEON optics & HSP10 HF windows.
 * Keeps Panasonic's 2 KiB CDU CH0/CH1 task stacks well under 750 B total depth! */
struct SpkOptPlan;
typedef struct __attribute__((aligned(64))) {
    float prev_a[3][4];
    float cur_a[3][4];
    float nxt_a[3][4];
    float prev_b[3][4];
    float cur_b[3][4];
    float nxt_b[3][4];
    float io[3][4];
    float ap_a[3][2];
    float ap_b[3][2];
    float pra[3][2];
    float prb[3][2];
    float wa[6][3];
    float wb[6][3];
    /* 8-bit NEON decode/encode row-invariant context pointers (cuts stack arg bloat!) */
    const struct SpkOptPlan *plan;
    const float      *acc_r;
    const float      *acc_g;
    const float      *acc_b;
    const float      *dec_u8;
    const float      *enc_srgb;
} SpkOptScratch;

static inline void spk_dcache_clean_inv_span(uint32_t addr, uint32_t span) {
#if defined(__ARM_ARCH) && (__ARM_ARCH >= 7)
    /* Cortex-A7 L1 data cache line size is 64 bytes (CTR.DminLine = 4 => 64 B) */
    uint32_t p = addr & ~63u;
    uint32_t end = (addr + span + 63u) & ~63u;
    for (; p + 256u <= end; p += 256u) {
        uint32_t p1 = p + 64u, p2 = p + 128u, p3 = p + 192u;
        __asm__ volatile(
            "mcr p15, 0, %0, c7, c14, 1\n\t"
            "mcr p15, 0, %1, c7, c14, 1\n\t"
            "mcr p15, 0, %2, c7, c14, 1\n\t"
            "mcr p15, 0, %3, c7, c14, 1"
            :: "r"(p), "r"(p1), "r"(p2), "r"(p3) : "memory");
    }
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
#else
    (void)addr; (void)span;
#endif
}

static inline void spk_dsb_sy(void) {
#if defined(__ARM_ARCH) && (__ARM_ARCH >= 7)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

#define SPK_DIFF_OFF          0
#define SPK_DIFF_GLIMMERGLASS 1
#define SPK_DIFF_BPM          2
#define SPK_DIFF_PRO_MIST     3
#define SPK_DIFF_CINEBLOOM    4

typedef struct {
    float core_lambda_um;   /* spread=1.5, n=2 */
    float halo_lambda_um;   /* spread=2.0, n=3 */
    float bloom_lambda_um;  /* spread=2.5, n=4 */
    float bloom_alpha;
    float w_c;
    float w_h;
    float w_b;
    float warmth_base;
    float total_gain;
} SpkDiffFamilySpec;

/* Verbatim upstream spektrafilm/model/diffusion.py _DIFFUSION_FILTER_SHAPES & _TOTAL_GAIN */
static const SpkDiffFamilySpec SPK_DIFF_FAMILIES[4] = {
    /* 1: Glimmerglass */
    { 10.0f,  50.0f,  260.0f, 3.2f, 0.60f, 0.30f, 0.10f, 0.00f, 0.65f },
    /* 2: Black Pro-Mist */
    { 16.0f,  95.0f,  380.0f, 3.5f, 0.40f, 0.47f, 0.13f, 0.65f, 0.75f },
    /* 3: Classic Pro-Mist */
    { 14.0f, 150.0f,  650.0f, 2.9f, 0.28f, 0.42f, 0.30f, 0.40f, 1.05f },
    /* 4: CineBloom */
    { 20.0f, 200.0f, 1000.0f, 2.5f, 0.22f, 0.30f, 0.48f, 0.85f, 1.00f },
};

/* Commercial stops: 0=1/8, 1=1/4, 2=1/2, 3=1, 4=2 (verbatim _DIFFUSION_STRENGTH_TOTAL_FRACTION) */
static const float SPK_DIFF_BASE_FRAC[5] = { 0.10f, 0.20f, 0.35f, 0.55f, 0.75f };

/* Precomputed per-frame optical solver state (passed cleanly to all 3 SMP cores) */
typedef struct SpkOptPlan {
    uint32_t opt_w;
    uint32_t opt_h;
    uint8_t  eff_cs;          /* 0=V-Log, 1=sRGB/709, 2=HLG */
    uint8_t  diff_active;
    uint8_t  scatter_active;
    uint8_t  hal_active;
    uint8_t  boost_active;
    uint8_t  hf_active;
    uint8_t  use_raw_mat;
    uint8_t  lr_active;

    float    film_format_mm;  /* Configurable format width in mm [8..120], def 35.0 */
    float    px_um;           /* Full-res pixel pitch in um: film_format_mm * 1000 / max_dim */
    float    cell_um_x;       /* Physical um per horizontal optical cell */
    float    cell_um_y;       /* Physical um per vertical optical cell */

    float    p_s;             /* Diffusion deflected photon fraction in [0, 0.99] */
    float    s_amount;        /* In-emulsion scatter fraction in [0, 1.0] */
    float    hal_a[3];        /* Per-channel a_tot = hal_rgb[c] * hal_amount */
    float    hal_sigma_um;    /* First bounce sigma_h in um (50 or 65) */

    /* Exact energy-conserving full-res + LR partition per channel:
     *   (direct_m[c] + hf_k[c][0] + 2*hf_k[c][1] + 2*hf_k[c][2]) + sum_lr_w[c] == 1.0f */
    float    direct_m[3];     /* Delta weight: (1 - s) * (1 - p_s) / (1 + hal_a[c]) */
    float    hf_k[3][3];      /* Full-res 5-tap HF weights {center, +-1, +-2} per channel */
    float    hf_sum[3];       /* hf_k[c][0] + 2*hf_k[c][1] + 2*hf_k[c][2] */
    float    sum_lr_w[3];     /* Exact DC weight carried by opt_acc[c] */

    /* Exact upstream highlight boost state (initialized by spk_opt_prepare_boost) */
    float    boost_ev;
    float    boost_raw_x0;
    float    boost_a;
    float    boost_scale;
    float    boost_inv_max;

    /* Camera Linear RGB <-> Film Emulsion Raw 3x3 row-major matrices */
    float    film_raw_mat[9];
    float    film_raw_inv[9];

    /* Expanded diffusion filter LR Gaussian components (up to 27: 9 exp x 3 Gaussians) */
    uint32_t n_diff_g;
    float    diff_sig_x[27];  /* sigma in opt_w cells (>= 0.45f) */
    float    diff_sig_y[27];  /* sigma in opt_h cells */
    float    diff_w[3][27];   /* Per-channel LR weights summing to diff_lr_sum[c] */
    float    diff_lr_sum[3];

    /* In-emulsion scatter LR Gaussian components (up to 4 per ch: core + 3-Gaussian tail) */
    uint32_t n_scat_g[3];
    float    scat_sig_x[3][4];
    float    scat_sig_y[3][4];
    float    scat_w[3][4];    /* Per-channel LR scatter weights summing to scat_lr_sum[c] */
    float    scat_lr_sum[3];
} SpkOptPlan;

static inline uint8_t spk_clamp_u8_i32(int32_t v) {
#if defined(__ARM_ARCH) && (__ARM_ARCH >= 6)
    uint32_t out;
    __asm__("usat %0, #8, %1" : "=r"(out) : "r"(v));
    return (uint8_t)out;
#else
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
#endif
}

static inline int8_t spk_clamp_s8_i32(int32_t v) {
    if (v < -128) return (int8_t)-128;
    if (v > 127)  return (int8_t)127;
    return (int8_t)v;
}

static inline void spk_mat3_mul_clamp0(const float m[9], float r, float g, float b,
                                       float *o0, float *o1, float *o2) {
    float x0 = m[0] * r + m[1] * g + m[2] * b;
    float x1 = m[3] * r + m[4] * g + m[5] * b;
    float x2 = m[6] * r + m[7] * g + m[8] * b;
    *o0 = (x0 > 0.0f) ? x0 : 0.0f;
    *o1 = (x1 > 0.0f) ? x1 : 0.0f;
    *o2 = (x2 > 0.0f) ? x2 : 0.0f;
}

static inline float spk_diff_compute_ps(int32_t family, int32_t strength_idx) {
    if (family < 1 || family > 4) return 0.0f;
    if (strength_idx < 0) strength_idx = 0;
    if (strength_idx > 4) strength_idx = 4;
    float ps = SPK_DIFF_BASE_FRAC[strength_idx] * SPK_DIFF_FAMILIES[family - 1].total_gain;
    return spk_clampf(ps, 0.0f, 0.99f);
}

static inline float spk_diff_effective_warmth(int32_t family, int32_t warmth_pct) {
    if (family < 1 || family > 4) return 0.0f;
    float w = SPK_DIFF_FAMILIES[family - 1].warmth_base + (float)warmth_pct * 0.01f;
    return spk_clampf(w, -1.5f, 1.5f);
}

/* Precompute fast 1D decode/encode LUTs for linear-irradiance optical stage */
static void spk_opt_build_tf_luts(uint8_t eff_cs,
                                  float dec_u8[256],
                                  float enc_srgb_sqrt[513],
                                  float dec_u10[1024]) {
    for (uint32_t i = 0u; i < 256u; ++i) {
        float v = (float)i * (1.0f / 255.0f);
        if (eff_cs == 0u)      dec_u8[i] = spk_decode_vlog(v);
        else if (eff_cs == 2u) dec_u8[i] = spk_decode_hlg(v);
        else                   dec_u8[i] = spk_decode_srgb(v);
    }
    if (enc_srgb_sqrt) {
        for (uint32_t i = 0u; i <= 512u; ++i) {
            float s = (float)i * (1.0f / 512.0f);
            enc_srgb_sqrt[i] = spk_encode_srgb(s * s) * 255.0f;
        }
    }
    if (dec_u10) {
        for (uint32_t i = 0u; i < 1024u; ++i) {
            dec_u10[i] = spk_decode_hlg((float)i * (1.0f / 1023.0f));
        }
    }
}

/* Fast exact linear -> [0..255] encoder for the 24MP hot loop */
static inline float spk_opt_encode_u8(float lin, uint8_t eff_cs, const float enc_srgb_sqrt[513]) {
    if (eff_cs == 1u) {
        if (lin <= 0.0f) return 0.0f;
        if (lin >= 1.0f) return 255.0f;
        float pos = spk_sqrtf(lin) * 512.0f;
        uint32_t idx = (uint32_t)pos;
        if (idx >= 512u) return 255.0f;
        float f = pos - (float)idx;
        return enc_srgb_sqrt[idx] + (enc_srgb_sqrt[idx + 1u] - enc_srgb_sqrt[idx]) * f;
    }
    if (eff_cs == 0u)
        return spk_encode_vlog(lin) * 255.0f;
    return spk_encode_hlg(lin) * 255.0f;
}

/* Accumulate a unit-normalized symmetric 5-tap Gaussian (weights {0, +-1, +-2}) scaled by w_comp */
static inline void spk_hf5_accum(float dst[3], float sig_px, float w_comp) {
    if (w_comp <= 1e-8f) return;
    float k0 = 1.0f, k1 = 0.0f, k2 = 0.0f;
    if (sig_px > 0.15f) {
        float inv_2s2 = -0.5f / (sig_px * sig_px);
        k1 = spk_expf(inv_2s2);
        k2 = spk_expf(4.0f * inv_2s2);
    }
    float inv_sum = w_comp / (k0 + 2.0f * (k1 + k2));
    dst[0] += k0 * inv_sum;
    dst[1] += k1 * inv_sum;
    dst[2] += k2 * inv_sum;
}

/* ============================================================================
 * Exact Upstream Highlight Boost (spektrafilm/utils/numba_boost_hightlights.py)
 *   boost_range = 0.3f, protect_ev = 4.0f, midgray = 0.184f
 *   y(x) = x + boost_scale * (exp(a * dx) - a * dx - 1)   for x > raw_x0
 * ============================================================================ */

static inline float spk_boost_scalar(float xv, const SpkOptPlan *plan) {
    if (!plan->boost_active || xv <= plan->boost_raw_x0)
        return xv;
    float dx = (xv - plan->boost_raw_x0) * plan->boost_inv_max;
    float adx = plan->boost_a * dx;
    if (adx > 16.0f) adx = 16.0f; /* guard sub-cell specular spikes from float32 overflow */
    return xv + plan->boost_scale * (spk_expf(adx) - adx - 1.0f);
}

/* Scan extracted opt_src[0..2] to calibrate highlight boost & apply in-place before OPT_SOLVE */
static void spk_opt_prepare_boost(SpkOptPlan *plan,
                                  float *src_r, float *src_g, float *src_b) {
    if (!plan || !plan->boost_active || plan->boost_ev <= 1e-4f) {
        if (plan) plan->boost_active = 0u;
        return;
    }

    uint32_t npix = plan->opt_w * plan->opt_h;
    float max_raw = 0.0f;
    for (uint32_t i = 0u; i < npix; ++i) {
        float r = src_r[i];
        float g = src_g[i];
        float b = src_b[i];
        if (r > max_raw) max_raw = r;
        if (g > max_raw) max_raw = g;
        if (b > max_raw) max_raw = b;
    }

    if (max_raw <= 1e-7f) {
        plan->boost_active = 0u;
        return;
    }

    /* Upstream defaults: midgray=0.184, protect_ev=4.0 -> 0.184 * 2^4 = 2.944, boost_range=0.3 */
    const float raw_thresh = 0.184f * 16.0f; /* midgray * 2^protect_ev */
    float raw_x0 = spk_clampf(raw_thresh, 0.0f, max_raw);
    if (raw_x0 >= max_raw - 1e-7f) {
        plan->boost_active = 0u;
        return;
    }

    float a = spk_powf(28.0f, 0.7f); /* 28^(1 - 0.3) */
    float x0 = raw_x0 / max_raw;
    float u = a * (1.0f - x0);
    float denom = spk_expf(u) - u - 1.0f;
    if (denom <= 1e-9f) {
        plan->boost_active = 0u;
        return;
    }

    float k = (spk_exp2f(plan->boost_ev) - 1.0f) / denom;
    plan->boost_raw_x0  = raw_x0;
    plan->boost_a       = a;
    plan->boost_inv_max = 1.0f / max_raw;
    plan->boost_scale   = k * max_raw;
    plan->boost_active  = 1u;

    for (uint32_t i = 0u; i < npix; ++i) {
        src_r[i] = spk_boost_scalar(src_r[i], plan);
        src_g[i] = spk_boost_scalar(src_g[i], plan);
        src_b[i] = spk_boost_scalar(src_b[i], plan);
    }
}

/* Build complete physical Diffusion + In-Emulsion Scatter + Halation + Boost plan
 * for a frame of size (w, h) in true Film Emulsion Raw space. */
static void spk_opt_build_plan(SpkOptPlan *plan,
                               uint32_t w, uint32_t h, uint8_t eff_cs,
                               float film_format_mm,
                               int32_t diff_family, int32_t diff_strength,
                               int32_t diff_scale_pct, int32_t diff_warmth_pct,
                               int32_t scatter_pct,
                               const float scatter_core_um[3],
                               const float scatter_tail_um[3],
                               const float scatter_tail_w[3],
                               int32_t hal_pct,
                               const float hal_rgb[3], float hal_sigma_um,
                               int32_t boost_ev_x10,
                               const float film_raw_mat[9],
                               const float film_raw_inv[9]) {
    /* Upstream fast_gaussian_filter.py 3-Gaussian exponential fit (exact unit-sum normalized) */
    static const float EXP_AMP[3]    = { 0.16331633f, 0.64966497f, 0.18701870f };
    static const float EXP_RATIO[3]  = { 0.5360f, 1.5236f, 2.7684f };
    static const float WARM_AXIS[3]  = { +1.30f, +0.15f, -1.45f };
    static const float G_GRAD[3]     = { -1.0f, 0.0f, +1.0f };
    static const float DEF_CORE[3]   = { 2.2f, 2.0f, 1.6f };
    static const float DEF_TAIL[3]   = { 9.3f, 9.7f, 9.1f };
    static const float DEF_TW[3]     = { 0.78f, 0.65f, 0.67f };
    static const float IDENT_M[9]    = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f
    };

    /* Pick aspect-preserving optical grid inside SPK_OPT_MAX_W x SPK_OPT_MAX_H */
    uint32_t ow = w, oh = h;
    if (ow > SPK_OPT_MAX_W || oh > SPK_OPT_MAX_H) {
        float sx = (float)SPK_OPT_MAX_W / (float)w;
        float sy = (float)SPK_OPT_MAX_H / (float)h;
        float sc = (sx < sy) ? sx : sy;
        ow = (uint32_t)((float)w * sc + 0.5f);
        oh = (uint32_t)((float)h * sc + 0.5f);
    }
    if (ow < 8u) ow = 8u;
    if (oh < 8u) oh = 8u;
    if (ow > SPK_OPT_MAX_W) ow = SPK_OPT_MAX_W;
    if (oh > SPK_OPT_MAX_H) oh = SPK_OPT_MAX_H;
    while (ow * oh > SPK_OPT_MAX_PIX) {
        if (ow >= oh) ow--;
        else oh--;
    }

    plan->opt_w  = ow;
    plan->opt_h  = oh;
    plan->eff_cs = eff_cs;

    /* Configurable film format width in mm (default 35mm, clamped [8..120]) */
    float fmt_mm = (film_format_mm > 0.0f) ? spk_clampf(film_format_mm, 8.0f, 120.0f) : 35.0f;
    plan->film_format_mm = fmt_mm;
    float max_dim = (float)((w >= h) ? w : h);
    if (max_dim < 1.0f) max_dim = 1.0f;
    plan->px_um     = fmt_mm * 1000.0f / max_dim;
    plan->cell_um_x = plan->px_um * ((float)w / (float)ow);
    plan->cell_um_y = plan->px_um * ((float)h / (float)oh);

    /* Camera Linear RGB <-> Film Emulsion Raw 3x3 matrices (identity if NULL) */
    plan->use_raw_mat = 0u;
    if (film_raw_mat && film_raw_inv) {
        int non_id = 0;
        for (uint32_t i = 0u; i < 9u; ++i) {
            plan->film_raw_mat[i] = film_raw_mat[i];
            plan->film_raw_inv[i] = film_raw_inv[i];
            if (spk_absf(film_raw_mat[i] - IDENT_M[i]) > 1e-5f)
                non_id = 1;
        }
        plan->use_raw_mat = non_id ? 1u : 0u;
    } else {
        for (uint32_t i = 0u; i < 9u; ++i) {
            plan->film_raw_mat[i] = IDENT_M[i];
            plan->film_raw_inv[i] = IDENT_M[i];
        }
    }

    /* Highlight boost config (calibrated on extracted frame in spk_opt_prepare_boost) */
    plan->boost_ev      = (boost_ev_x10 > 0) ? spk_clampf((float)boost_ev_x10 * 0.1f, 0.0f, 20.0f) : 0.0f;
    plan->boost_active  = (plan->boost_ev > 1e-4f) ? 1u : 0u;
    plan->boost_raw_x0  = 1e30f;
    plan->boost_a       = 0.0f;
    plan->boost_scale   = 0.0f;
    plan->boost_inv_max = 0.0f;

    /* Per-channel full-res HF accumulators (d_hf = p_s * K_diff_HF, s_hf = s * K_scat_HF).
     * Zero via volatile pointers so ARM GCC -nostdlib never synthesizes a libc memset call. */
    float d_hf[3][3];
    float s_hf[3][3];
    {
        volatile float *dp = &d_hf[0][0];
        volatile float *sp = &s_hf[0][0];
        for (uint32_t i = 0u; i < 9u; ++i) {
            dp[i] = 0.0f;
            sp[i] = 0.0f;
        }
    }

    /* 1. Optical Diffusion Filter (exact 3-Gaussian exponential fit, LR/HF split at 0.45 cells) */
    plan->p_s = spk_diff_compute_ps(diff_family, diff_strength);
    plan->diff_active = (plan->p_s > 1e-5f) ? 1u : 0u;
    plan->n_diff_g = 0u;
    plan->diff_lr_sum[0] = plan->diff_lr_sum[1] = plan->diff_lr_sum[2] = 0.0f;

    if (plan->diff_active) {
        const SpkDiffFamilySpec *fam = &SPK_DIFF_FAMILIES[diff_family - 1];
        float sp_scale = spk_clampf((float)diff_scale_pct * 0.01f, 0.25f, 4.0f);
        float eff_warm = spk_diff_effective_warmth(diff_family, diff_warmth_pct);
        float inv_ux   = sp_scale / plan->cell_um_x;
        float inv_uy   = sp_scale / plan->cell_um_y;
        float inv_px   = sp_scale / plan->px_um;
        float ps       = plan->p_s;
        uint32_t ng    = 0u;

        /* 1A. Core group: n=2, spread=1.5, uniform weights [0.5, 0.5] */
        float c_lam[2] = { fam->core_lambda_um / 1.5f, fam->core_lambda_um * 1.5f };
        for (uint32_t k = 0u; k < 2u; ++k) {
            float wk = fam->w_c * 0.5f;
            for (uint32_t m = 0u; m < 3u; ++m) {
                float sx = c_lam[k] * EXP_RATIO[m] * inv_ux;
                float sy = c_lam[k] * EXP_RATIO[m] * inv_uy;
                float w  = wk * EXP_AMP[m];
                if (sx >= 0.45f) {
                    plan->diff_sig_x[ng] = sx;
                    plan->diff_sig_y[ng] = sy;
                    plan->diff_w[0][ng]  = w;
                    plan->diff_w[1][ng]  = w;
                    plan->diff_w[2][ng]  = w;
                    plan->diff_lr_sum[0] += w;
                    plan->diff_lr_sum[1] += w;
                    plan->diff_lr_sum[2] += w;
                    ng++;
                } else {
                    float spx = c_lam[k] * EXP_RATIO[m] * inv_px;
                    spk_hf5_accum(d_hf[0], spx, ps * w);
                    spk_hf5_accum(d_hf[1], spx, ps * w);
                    spk_hf5_accum(d_hf[2], spx, ps * w);
                }
            }
        }

        /* 1B. Halo group: n=3, spread=2.0, energy-conserving per-channel warmth gradient */
        float h_lam[3] = { fam->halo_lambda_um * 0.5f, fam->halo_lambda_um, fam->halo_lambda_um * 2.0f };
        float h_ch_w[3][3];
        for (uint32_t c = 0u; c < 3u; ++c) {
            float sum = 0.0f;
            for (uint32_t k = 0u; k < 3u; ++k) {
                float rw = (1.0f / 3.0f) * (1.0f + eff_warm * WARM_AXIS[c] * G_GRAD[k]);
                if (rw < 0.0f) rw = 0.0f;
                h_ch_w[c][k] = rw;
                sum += rw;
            }
            float norm = (sum > 1e-6f) ? (fam->w_h / sum) : (fam->w_h / 3.0f);
            for (uint32_t k = 0u; k < 3u; ++k)
                h_ch_w[c][k] = (sum > 1e-6f) ? (h_ch_w[c][k] * norm) : norm;
        }
        for (uint32_t k = 0u; k < 3u; ++k) {
            for (uint32_t m = 0u; m < 3u; ++m) {
                float sx = h_lam[k] * EXP_RATIO[m] * inv_ux;
                float sy = h_lam[k] * EXP_RATIO[m] * inv_uy;
                float w0 = h_ch_w[0][k] * EXP_AMP[m];
                float w1 = h_ch_w[1][k] * EXP_AMP[m];
                float w2 = h_ch_w[2][k] * EXP_AMP[m];
                if (sx >= 0.45f) {
                    plan->diff_sig_x[ng] = sx;
                    plan->diff_sig_y[ng] = sy;
                    plan->diff_w[0][ng]  = w0;
                    plan->diff_w[1][ng]  = w1;
                    plan->diff_w[2][ng]  = w2;
                    plan->diff_lr_sum[0] += w0;
                    plan->diff_lr_sum[1] += w1;
                    plan->diff_lr_sum[2] += w2;
                    ng++;
                } else {
                    float spx = h_lam[k] * EXP_RATIO[m] * inv_px;
                    spk_hf5_accum(d_hf[0], spx, ps * w0);
                    spk_hf5_accum(d_hf[1], spx, ps * w1);
                    spk_hf5_accum(d_hf[2], spx, ps * w2);
                }
            }
        }

        /* 1C. Bloom group: n=4, spread=2.5, power-law w_k proportional to lambda_k^(2 - alpha) */
        const float b_step = 1.84201575f; /* 2.5^(2/3) */
        float b_lam[4];
        b_lam[0] = fam->bloom_lambda_um / 2.5f;
        b_lam[1] = b_lam[0] * b_step;
        b_lam[2] = b_lam[1] * b_step;
        b_lam[3] = fam->bloom_lambda_um * 2.5f;
        float b_w[4];
        float b_sum = 0.0f;
        float p_exp = 2.0f - fam->bloom_alpha;
        for (uint32_t k = 0u; k < 4u; ++k) {
            b_w[k] = spk_powf(b_lam[k], p_exp);
            b_sum += b_w[k];
        }
        float b_norm = (b_sum > 1e-12f) ? (fam->w_b / b_sum) : (fam->w_b * 0.25f);
        for (uint32_t k = 0u; k < 4u; ++k) {
            float wk = b_w[k] * b_norm;
            for (uint32_t m = 0u; m < 3u; ++m) {
                float sx = b_lam[k] * EXP_RATIO[m] * inv_ux;
                float sy = b_lam[k] * EXP_RATIO[m] * inv_uy;
                float w  = wk * EXP_AMP[m];
                if (sx >= 0.45f) {
                    plan->diff_sig_x[ng] = sx;
                    plan->diff_sig_y[ng] = sy;
                    plan->diff_w[0][ng]  = w;
                    plan->diff_w[1][ng]  = w;
                    plan->diff_w[2][ng]  = w;
                    plan->diff_lr_sum[0] += w;
                    plan->diff_lr_sum[1] += w;
                    plan->diff_lr_sum[2] += w;
                    ng++;
                } else {
                    float spx = b_lam[k] * EXP_RATIO[m] * inv_px;
                    spk_hf5_accum(d_hf[0], spx, ps * w);
                    spk_hf5_accum(d_hf[1], spx, ps * w);
                    spk_hf5_accum(d_hf[2], spx, ps * w);
                }
            }
        }
        plan->n_diff_g = ng;
    }

    /* 2. In-Emulsion Scatter (core Gaussian + 3-Gaussian exponential tail, LR/HF split at 0.45 cells).
     * 0..100% scales scatter fraction s_amt in [0, 1]; >100% keeps s_amt=1.0 (energy-conserving)
     * and scales physical core/tail scatter radii proportionally up to 2.0x. */
    float s_amt = (scatter_pct > 0) ? spk_clampf((float)scatter_pct * 0.01f, 0.0f, 1.0f) : 0.0f;
    float s_rad_scale = (scatter_pct > 100) ? spk_clampf((float)scatter_pct * 0.01f, 1.0f, 2.0f) : 1.0f;
    plan->s_amount = s_amt;
    plan->scatter_active = (s_amt > 1e-5f) ? 1u : 0u;
    for (uint32_t c = 0u; c < 3u; ++c) {
        plan->n_scat_g[c]   = 0u;
        plan->scat_lr_sum[c] = 0.0f;
    }

    if (plan->scatter_active) {
        const float *sc_core = scatter_core_um ? scatter_core_um : DEF_CORE;
        const float *sc_tail = scatter_tail_um ? scatter_tail_um : DEF_TAIL;
        const float *sc_tw   = scatter_tail_w  ? scatter_tail_w  : DEF_TW;
        float inv_ux = 1.0f / plan->cell_um_x;
        float inv_uy = 1.0f / plan->cell_um_y;
        float inv_px = 1.0f / plan->px_um;

        for (uint32_t c = 0u; c < 3u; ++c) {
            float tw = spk_clampf(sc_tw[c], 0.0f, 1.0f);
            float cw = 1.0f - tw;
            uint32_t ns = 0u;

            /* 2A. Gaussian core */
            if (cw > 1e-7f) {
                float core_um = (sc_core[c] > 0.0f) ? (sc_core[c] * s_rad_scale) : 0.0f;
                float sx = core_um * inv_ux;
                float sy = core_um * inv_uy;
                if (sx >= 0.45f) {
                    plan->scat_sig_x[c][ns] = sx;
                    plan->scat_sig_y[c][ns] = sy;
                    plan->scat_w[c][ns]     = cw;
                    plan->scat_lr_sum[c]   += cw;
                    ns++;
                } else {
                    spk_hf5_accum(s_hf[c], core_um * inv_px, s_amt * cw);
                }
            }

            /* 2B. Exponential tail via exact 3-Gaussian fit */
            if (tw > 1e-7f) {
                float tail_um = (sc_tail[c] > 0.0f) ? (sc_tail[c] * s_rad_scale) : 0.0f;
                for (uint32_t m = 0u; m < 3u; ++m) {
                    float sig_um = tail_um * EXP_RATIO[m];
                    float wm     = tw * EXP_AMP[m];
                    float sx     = sig_um * inv_ux;
                    float sy     = sig_um * inv_uy;
                    if (sx >= 0.45f) {
                        plan->scat_sig_x[c][ns] = sx;
                        plan->scat_sig_y[c][ns] = sy;
                        plan->scat_w[c][ns]     = wm;
                        plan->scat_lr_sum[c]   += wm;
                        ns++;
                    } else {
                        spk_hf5_accum(s_hf[c], sig_um * inv_px, s_amt * wm);
                    }
                }
            }
            plan->n_scat_g[c] = ns;
        }
    }

    /* 3. Physical Halation parameters + Exact Combined Delta / 5-Tap HF / LR Energy Conservation */
    float hal_amt = (hal_pct > 0) ? ((float)hal_pct * 0.01f) : 0.0f;
    plan->hal_sigma_um = (hal_sigma_um > 1.0f) ? hal_sigma_um : 65.0f;
    plan->hal_active = 0u;
    plan->hf_active  = 0u;

    float one_m_ps = 1.0f - plan->p_s;
    float one_m_s  = 1.0f - s_amt;

    for (uint32_t c = 0u; c < 3u; ++c) {
        float a = hal_rgb ? (hal_rgb[c] * hal_amt) : 0.0f;
        if (a < 0.0f) a = 0.0f;
        if (a > 2.0f) a = 2.0f;
        plan->hal_a[c] = a;
        if (a > 1e-5f) plan->hal_active = 1u;

        float inv_1pa = 1.0f / (1.0f + a);

        /* Exact discrete convolution of symmetric 5-tap s_hf[c] * d_hf[c],
         * folding tiny +-3, +-4 tails onto +-2 so DC sum is 100.0000% exact! */
        float a0 = s_hf[c][0], a1 = s_hf[c][1], a2 = s_hf[c][2];
        float b0 = d_hf[c][0], b1 = d_hf[c][1], b2 = d_hf[c][2];
        float c0 = a0 * b0 + 2.0f * (a1 * b1 + a2 * b2);
        float c1 = a0 * b1 + a1 * b0 + a1 * b2 + a2 * b1;
        float c2 = (a0 * b2 + a1 * b1 + a2 * b0) + (a1 * b2 + a2 * b1) + (a2 * b2);

        float hk0 = (one_m_s * b0 + one_m_ps * a0 + c0) * inv_1pa;
        float hk1 = (one_m_s * b1 + one_m_ps * a1 + c1) * inv_1pa;
        float hk2 = (one_m_s * b2 + one_m_ps * a2 + c2) * inv_1pa;

        plan->direct_m[c] = (one_m_s * one_m_ps) * inv_1pa;
        plan->hf_k[c][0]  = hk0;
        plan->hf_k[c][1]  = hk1;
        plan->hf_k[c][2]  = hk2;
        plan->hf_sum[c]   = hk0 + 2.0f * (hk1 + hk2);
        plan->sum_lr_w[c] = 1.0f - (plan->direct_m[c] + plan->hf_sum[c]);
        if (plan->sum_lr_w[c] < 0.0f) plan->sum_lr_w[c] = 0.0f;

        if (hk1 > 1e-7f || hk2 > 1e-7f)
            plan->hf_active = 1u;
    }

    /* If no channel has non-zero off-center HF taps, fold hf_k[c][0] cleanly into direct_m[c] */
    if (!plan->hf_active) {
        for (uint32_t c = 0u; c < 3u; ++c) {
            plan->direct_m[c] += plan->hf_k[c][0];
            plan->hf_k[c][0]   = 0.0f;
            plan->hf_k[c][1]   = 0.0f;
            plan->hf_k[c][2]   = 0.0f;
            plan->hf_sum[c]    = 0.0f;
            plan->sum_lr_w[c]  = 1.0f - plan->direct_m[c];
            if (plan->sum_lr_w[c] < 0.0f) plan->sum_lr_w[c] = 0.0f;
        }
    }

    plan->lr_active = (plan->n_diff_g > 0u ||
                       plan->n_scat_g[0] > 0u || plan->n_scat_g[1] > 0u || plan->n_scat_g[2] > 0u ||
                       plan->hal_active) ? 1u : 0u;
}

/* ============================================================================
 * Separable 2D Gaussian Primitive (Zero-Drift Kovesi 3-Pass Box + Small FIR)
 * Symmetric Reflect Boundary (matches scipy.ndimage mode='reflect')
 * Stack footprint: < 96 B (uses caller's heap scratch opt_line[SPK_OPT_MAX_DIM])
 * ============================================================================ */

static inline int32_t spk_opt_reflect_idx(int32_t i, int32_t n) {
    if (n <= 1) return 0;
    if ((uint32_t)i < (uint32_t)n) return i;
    if (i < 0 && i >= -n) return -i - 1;
    if (i >= n && i < 2 * n) return 2 * n - 1 - i;
    int32_t period = 2 * n;
    i %= period;
    if (i < 0) i += period;
    if (i >= n) i = period - 1 - i;
    return i;
}

/* 1D Gaussian blur of a contiguous or strided vector of length n into dst (may alias src via line) */
static void spk_blur_1d_vec(const float *src, int32_t src_stride,
                            float *dst, int32_t dst_stride,
                            uint32_t n, float sigma, float *line) {
    if (n == 0u) return;
    if (sigma < 0.15f || n == 1u) {
        if (src != dst || src_stride != dst_stride) {
            for (uint32_t i = 0u; i < n; ++i)
                dst[(int32_t)i * dst_stride] = src[(int32_t)i * src_stride];
        }
        return;
    }

    if (sigma < 1.5f) {
        /* Exact small-sigma normalized Gaussian FIR (radius 1..4, <= 9 taps, reflect boundary) */
        int32_t rad = (int32_t)(sigma * 3.0f + 0.5f);
        if (rad < 1) rad = 1;
        if (rad > 4) rad = 4;
        float kern[9];
        float inv_2s2 = -0.5f / (sigma * sigma);
        float ksum = 0.0f;
        for (int32_t k = -rad; k <= rad; ++k) {
            float kv = spk_expf((float)(k * k) * inv_2s2);
            kern[k + rad] = kv;
            ksum += kv;
        }
        float knorm = 1.0f / ksum;
        for (int32_t k = 0; k <= 2 * rad; ++k) kern[k] *= knorm;

        for (uint32_t i = 0u; i < n; ++i)
            line[i] = src[(int32_t)i * src_stride];

        int32_t ni = (int32_t)n;
        for (int32_t i = 0; i < ni; ++i) {
            float acc = 0.0f;
            if (i >= rad && i + rad < ni) {
                for (int32_t k = -rad; k <= rad; ++k)
                    acc += line[i + k] * kern[k + rad];
            } else {
                for (int32_t k = -rad; k <= rad; ++k)
                    acc += line[spk_opt_reflect_idx(i + k, ni)] * kern[k + rad];
            }
            dst[i * dst_stride] = acc;
        }
        return;
    }

    /* Large-sigma path: exact Kovesi 3-pass sliding-window box blur with symmetric reflect boundary */
    float w_ideal = spk_sqrtf(4.0f * sigma * sigma + 1.0f);
    int32_t wl = (int32_t)w_ideal;
    if ((wl & 1) == 0) wl--;
    if (wl < 1) wl = 1;
    int32_t wu = wl + 2;
    float m_f = (12.0f * sigma * sigma - (float)(3 * wl * wl + 12 * wl + 9)) / (float)(-4 * wl - 4);
    int32_t m = (int32_t)(m_f + (m_f >= 0.0f ? 0.5f : -0.5f));
    if (m < 0) m = 0;
    if (m > 3) m = 3;
    int32_t rads[3] = {
        (0 < m) ? ((wl - 1) >> 1) : ((wu - 1) >> 1),
        (1 < m) ? ((wl - 1) >> 1) : ((wu - 1) >> 1),
        (2 < m) ? ((wl - 1) >> 1) : ((wu - 1) >> 1),
    };

    for (uint32_t i = 0u; i < n; ++i)
        dst[(int32_t)i * dst_stride] = src[(int32_t)i * src_stride];

    int32_t ni = (int32_t)n;
    for (uint32_t p = 0u; p < 3u; ++p) {
        int32_t r = rads[p];
        if (r <= 0) continue;
        for (int32_t i = 0; i < ni; ++i)
            line[i] = dst[i * dst_stride];

        float inv = 1.0f / (float)(2 * r + 1);
        float s = 0.0f;
        for (int32_t k = -r; k <= r; ++k)
            s += line[spk_opt_reflect_idx(k, ni)];

        int32_t i_mid0 = r;
        int32_t i_mid1 = ni - r - 1;
        if (i_mid0 < i_mid1) {
            for (int32_t i = 0; i < i_mid0; ++i) {
                dst[i * dst_stride] = s * inv;
                s += line[i + r + 1] - line[spk_opt_reflect_idx(i - r, ni)];
            }
            for (int32_t i = i_mid0; i < i_mid1; ++i) {
                dst[i * dst_stride] = s * inv;
                s += line[i + r + 1] - line[i - r];
            }
            for (int32_t i = i_mid1; i < ni; ++i) {
                dst[i * dst_stride] = s * inv;
                s += line[spk_opt_reflect_idx(i + r + 1, ni)] - line[i - r];
            }
        } else {
            for (int32_t i = 0; i < ni; ++i) {
                dst[i * dst_stride] = s * inv;
                int32_t i_add = spk_opt_reflect_idx(i + r + 1, ni);
                int32_t i_sub = spk_opt_reflect_idx(i - r, ni);
                s += line[i_add] - line[i_sub];
            }
        }
    }
}

#ifdef __ARM_NEON
/* 4-column NEON vertical 1D Gaussian blur (in-place on tmp + x with stride ow, using line4[n*4]) */
static SPK_HOT_NOINLINE void spk_blur_1d_col4_neon(float *col, int32_t stride, uint32_t n,
                                               float sigma, float *line4) {
    if (n <= 1u || sigma < 0.15f) return;
    int32_t ni = (int32_t)n;

    if (sigma < 1.5f) {
        int32_t rad = (int32_t)(sigma * 3.0f + 0.5f);
        if (rad < 1) rad = 1;
        if (rad > 4) rad = 4;
        float kern[9];
        float inv_2s2 = -0.5f / (sigma * sigma);
        float ksum = 0.0f;
        for (int32_t k = -rad; k <= rad; ++k) {
            float kv = spk_expf((float)(k * k) * inv_2s2);
            kern[k + rad] = kv;
            ksum += kv;
        }
        float knorm = 1.0f / ksum;
        for (int32_t k = 0; k <= 2 * rad; ++k) kern[k] *= knorm;

        for (int32_t i = 0; i < ni; ++i)
            vst1q_f32(line4 + i * 4, vld1q_f32(col + i * stride));

        for (int32_t i = 0; i < ni; ++i) {
            float32x4_t acc = vdupq_n_f32(0.0f);
            if (i >= rad && i + rad < ni) {
                for (int32_t k = -rad; k <= rad; ++k)
                    acc = vmlaq_n_f32(acc, vld1q_f32(line4 + (i + k) * 4), kern[k + rad]);
            } else {
                for (int32_t k = -rad; k <= rad; ++k)
                    acc = vmlaq_n_f32(acc, vld1q_f32(line4 + spk_opt_reflect_idx(i + k, ni) * 4), kern[k + rad]);
            }
            vst1q_f32(col + i * stride, acc);
        }
        return;
    }

    float w_ideal = spk_sqrtf(4.0f * sigma * sigma + 1.0f);
    int32_t wl = (int32_t)w_ideal;
    if ((wl & 1) == 0) wl--;
    if (wl < 1) wl = 1;
    int32_t wu = wl + 2;
    float m_f = (12.0f * sigma * sigma - (float)(3 * wl * wl + 12 * wl + 9)) / (float)(-4 * wl - 4);
    int32_t m = (int32_t)(m_f + (m_f >= 0.0f ? 0.5f : -0.5f));
    if (m < 0) m = 0;
    if (m > 3) m = 3;
    int32_t rads[3] = {
        (0 < m) ? ((wl - 1) >> 1) : ((wu - 1) >> 1),
        (1 < m) ? ((wl - 1) >> 1) : ((wu - 1) >> 1),
        (2 < m) ? ((wl - 1) >> 1) : ((wu - 1) >> 1),
    };

    for (uint32_t p = 0u; p < 3u; ++p) {
        int32_t r = rads[p];
        if (r <= 0) continue;
        for (int32_t i = 0; i < ni; ++i)
            vst1q_f32(line4 + i * 4, vld1q_f32(col + i * stride));

        float inv = 1.0f / (float)(2 * r + 1);
        float32x4_t s = vdupq_n_f32(0.0f);
        for (int32_t k = -r; k <= r; ++k)
            s = vaddq_f32(s, vld1q_f32(line4 + spk_opt_reflect_idx(k, ni) * 4));

        int32_t i_mid0 = r;
        int32_t i_mid1 = ni - r - 1;
        if (i_mid0 < i_mid1) {
            for (int32_t i = 0; i < i_mid0; ++i) {
                vst1q_f32(col + i * stride, vmulq_n_f32(s, inv));
                s = vaddq_f32(s, vsubq_f32(vld1q_f32(line4 + (i + r + 1) * 4),
                                           vld1q_f32(line4 + spk_opt_reflect_idx(i - r, ni) * 4)));
            }
            for (int32_t i = i_mid0; i < i_mid1; ++i) {
                vst1q_f32(col + i * stride, vmulq_n_f32(s, inv));
                s = vaddq_f32(s, vsubq_f32(vld1q_f32(line4 + (i + r + 1) * 4),
                                           vld1q_f32(line4 + (i - r) * 4)));
            }
            for (int32_t i = i_mid1; i < ni; ++i) {
                vst1q_f32(col + i * stride, vmulq_n_f32(s, inv));
                s = vaddq_f32(s, vsubq_f32(vld1q_f32(line4 + spk_opt_reflect_idx(i + r + 1, ni) * 4),
                                           vld1q_f32(line4 + (i - r) * 4)));
            }
        } else {
            for (int32_t i = 0; i < ni; ++i) {
                vst1q_f32(col + i * stride, vmulq_n_f32(s, inv));
                s = vaddq_f32(s, vsubq_f32(vld1q_f32(line4 + spk_opt_reflect_idx(i + r + 1, ni) * 4),
                                           vld1q_f32(line4 + spk_opt_reflect_idx(i - r, ni) * 4)));
            }
        }
    }
}
#endif /* __ARM_NEON */

/* Compute G(sig_x, sig_y) * src and accumulate dst[i] += weight * blur[i] */
static void spk_opt_accum_gaussian(const float *src, float *tmp, float *dst, float *line,
                                   uint32_t ow, uint32_t oh,
                                   float sig_x, float sig_y, float weight) {
    if (weight <= 1e-7f) return;
    uint32_t npix = ow * oh;
    if (sig_x < 0.15f && sig_y < 0.15f) {
        uint32_t i = 0u;
#ifdef __ARM_NEON
        for (; i + 4u <= npix; i += 4u)
            vst1q_f32(dst + i, vmlaq_n_f32(vld1q_f32(dst + i), vld1q_f32(src + i), weight));
#endif
        for (; i < npix; ++i)
            dst[i] += weight * src[i];
        return;
    }
    /* Horizontal pass: src -> tmp */
    for (uint32_t y = 0u; y < oh; ++y) {
        uint32_t row_off = y * ow;
        spk_blur_1d_vec(src + row_off, 1, tmp + row_off, 1, ow, sig_x, line);
    }
    /* Vertical pass: tmp -> tmp (4-column NEON vector blur via line[SPK_OPT_MAX_DIM * 4]!) */
    uint32_t x = 0u;
#ifdef __ARM_NEON
    for (; x + 4u <= ow; x += 4u)
        spk_blur_1d_col4_neon(tmp + x, (int32_t)ow, oh, sig_y, line);
#endif
    for (; x < ow; ++x)
        spk_blur_1d_vec(tmp + x, (int32_t)ow, tmp + x, (int32_t)ow, oh, sig_y, line);

    /* Accumulate into dst */
    uint32_t i = 0u;
#ifdef __ARM_NEON
    for (; i + 4u <= npix; i += 4u)
        vst1q_f32(dst + i, vmlaq_n_f32(vld1q_f32(dst + i), vld1q_f32(tmp + i), weight));
#endif
    for (; i < npix; ++i)
        dst[i] += weight * tmp[i];
}

/* Solve complete LR Diffusion Filter + LR In-Emulsion Scatter + 3-Bounce Halation for channel c.
 * 100% lock-free & independent per channel -> runs on 3 Cortex-A7 cores in parallel!
 * Input src[]: extracted (and boost-adjusted if boost_active) Film Raw irradiance.
 * Output acc[]: exact low-res additive field A_lr[c] satisfying DC conservation == 1.0f! */
static SPK_NOINLINE void spk_opt_solve_channel(const SpkOptPlan *plan, uint32_t c,
                                  float *src, float *tmp, float *acc, float *line) {
    static const float BOUNCE_W[3]    = { 4.0f / 7.0f, 2.0f / 7.0f, 1.0f / 7.0f };
    static const float BOUNCE_SQRT[3] = { 1.0f, 1.41421356f, 1.73205081f };

    uint32_t ow   = plan->opt_w;
    uint32_t oh   = plan->opt_h;
    uint32_t npix = ow * oh;

    for (uint32_t i = 0u; i < npix; ++i) acc[i] = 0.0f;

    float ps      = plan->p_s;
    float s_amt   = plan->s_amount;
    float a       = plan->hal_a[c];
    float inv_1pa = 1.0f / (1.0f + a);
    int   has_dlr = (plan->diff_active && plan->n_diff_g > 0u) ? 1 : 0;
    int   has_slr = (plan->scatter_active && plan->n_scat_g[c] > 0u) ? 1 : 0;
    int   has_hal = (a > 1e-5f) ? 1 : 0;

    if (!has_dlr && !has_slr && !has_hal)
        return;

    /* Stage 1: Optical Diffusion Filter LR components (B_diff_lr = K_diff_LR * E0) */
    if (has_dlr) {
        for (uint32_t g = 0u; g < plan->n_diff_g; ++g) {
            float w = plan->diff_w[c][g];
            if (w <= 1e-7f) continue;
            spk_opt_accum_gaussian(src, tmp, acc, line, ow, oh,
                                   plan->diff_sig_x[g], plan->diff_sig_y[g], w);
        }
        if (has_slr || has_hal) {
            /* Update src -> E1_lr = (1 - ps * W_diff_LR) * E0 + ps * B_diff_lr (exact DC = 1.0!)
             * and keep A1_lr = ps * B_diff_lr in acc[]. */
            float k_id1 = 1.0f - ps * plan->diff_lr_sum[c];
            for (uint32_t i = 0u; i < npix; ++i) {
                float b = acc[i];
                src[i] = k_id1 * src[i] + ps * b;
                acc[i] = ps * b;
            }
        } else {
            for (uint32_t i = 0u; i < npix; ++i)
                acc[i] *= ps;
            return;
        }
    }

    /* Stage 2 + Stage 3: In-Emulsion Scatter LR + Physical 3-Bounce Halation */
    if (has_slr && has_hal && has_dlr) {
        /* Exact zero-extra-buffer triple-stage solve using Gaussian variance addition:
         *   G(sig_h * sqrt(k)) * G(sig_s) == G(sqrt(k * sig_h^2 + sig_s^2))! */
        float k_s     = 1.0f - s_amt * plan->scat_lr_sum[c];
        float base_sx = plan->hal_sigma_um / plan->cell_um_x;
        float base_sy = plan->hal_sigma_um / plan->cell_um_y;

        /* 2A. Scale A1_lr by k_s / (1 + a) and accumulate halation on k_s * E1_lr */
        float a1_scale = k_s * inv_1pa;
        for (uint32_t i = 0u; i < npix; ++i)
            acc[i] *= a1_scale;

        float hal_ks_scale = a * k_s * inv_1pa;
        for (uint32_t k = 0u; k < 3u; ++k) {
            spk_opt_accum_gaussian(src, tmp, acc, line, ow, oh,
                                   base_sx * BOUNCE_SQRT[k],
                                   base_sy * BOUNCE_SQRT[k],
                                   hal_ks_scale * BOUNCE_W[k]);
        }

        /* 2B. Accumulate direct scatter LR + halation-of-scatter-LR via exact variance sum */
        uint32_t ns = plan->n_scat_g[c];
        for (uint32_t g = 0u; g < ns; ++g) {
            float sg_x = plan->scat_sig_x[c][g];
            float sg_y = plan->scat_sig_y[c][g];
            float sw   = s_amt * plan->scat_w[c][g] * inv_1pa;
            spk_opt_accum_gaussian(src, tmp, acc, line, ow, oh, sg_x, sg_y, sw);
            for (uint32_t k = 0u; k < 3u; ++k) {
                float hk_x = base_sx * BOUNCE_SQRT[k];
                float hk_y = base_sy * BOUNCE_SQRT[k];
                float cx   = spk_sqrtf(hk_x * hk_x + sg_x * sg_x);
                float cy   = spk_sqrtf(hk_y * hk_y + sg_y * sg_y);
                spk_opt_accum_gaussian(src, tmp, acc, line, ow, oh,
                                       cx, cy, a * sw * BOUNCE_W[k]);
            }
        }
        return;
    }

    if (has_slr) {
        /* Either (!has_hal) or (!has_dlr): zero buffer conflict! */
        float k_s = 1.0f - s_amt * plan->scat_lr_sum[c];
        if (has_dlr) {
            for (uint32_t i = 0u; i < npix; ++i)
                acc[i] *= k_s;
        }
        uint32_t ns = plan->n_scat_g[c];
        for (uint32_t g = 0u; g < ns; ++g) {
            spk_opt_accum_gaussian(src, tmp, acc, line, ow, oh,
                                   plan->scat_sig_x[c][g], plan->scat_sig_y[c][g],
                                   s_amt * plan->scat_w[c][g]);
        }
        if (!has_hal)
            return;
        /* (!has_dlr && has_hal): acc holds s * B_scat_lr -> update src = E2_lr, scale acc */
        for (uint32_t i = 0u; i < npix; ++i) {
            float sb = acc[i];
            src[i] = k_s * src[i] + sb;
            acc[i] = sb * inv_1pa;
        }
    } else if (has_dlr && has_hal) {
        /* Scale A1_lr by 1 / (1 + a) before adding halation on top */
        for (uint32_t i = 0u; i < npix; ++i)
            acc[i] *= inv_1pa;
    }

    /* Stage 3: Physical 3-Bounce Film Halation (exact upstream N=3, rho=0.5 -> [4/7, 2/7, 1/7]) */
    if (has_hal) {
        float hal_scale = a * inv_1pa;
        float base_sx   = plan->hal_sigma_um / plan->cell_um_x;
        float base_sy   = plan->hal_sigma_um / plan->cell_um_y;
        for (uint32_t k = 0u; k < 3u; ++k) {
            spk_opt_accum_gaussian(src, tmp, acc, line, ow, oh,
                                   base_sx * BOUNCE_SQRT[k],
                                   base_sy * BOUNCE_SQRT[k],
                                   hal_scale * BOUNCE_W[k]);
        }
    }
}

/* ============================================================================
 * Pass 1 (8-bit CDU): Full-Block Linear Irradiance Area-Average Downsample
 * Converts linear camera RGB -> Film Emulsion Raw if plan->use_raw_mat != 0.
 * Parallel across 3 cores (disjoint by ranges [by0..by1) -> zero data race!).
 * ============================================================================ */

static SPK_NOINLINE void spk_opt_extract_rows_u8(const SpkOptPlan *plan,
                                    float *opt_r, float *opt_g, float *opt_b,
                                    uint32_t y_va, uint32_t c_va,
                                    uint32_t w, uint32_t h, uint32_t ys, uint32_t cs,
                                    int is_nv16, int y_cached, int c_cached,
                                    const float dec_u8[256],
                                    uint32_t by0, uint32_t by1) {
    uint32_t ow = plan->opt_w;
    uint32_t oh = plan->opt_h;
    int use_mat = (plan->use_raw_mat != 0u);
    uint32_t step_y = (h / oh >= 4u) ? 2u : 1u;
    uint32_t step_x = 2u; /* aligned to YCbCr 4:2:2 / 4:2:0 chroma pairs */
    uint32_t span   = (w + 31u) & ~31u;

    for (uint32_t by = by0; by < by1 && by < oh; ++by) {
        uint32_t sy0 = (by * h) / oh;
        uint32_t sy1 = ((by + 1u) * h) / oh;
        if (sy1 <= sy0) sy1 = sy0 + 1u;
        if (sy1 > h) sy1 = h;
        uint32_t row_off = by * ow;

        /* Invalidate ONLY the sampled rows for this optical row-band + single DSB */
        if (y_cached || c_cached) {
            uint32_t prev_crow = 0xFFFFFFFFu;
            for (uint32_t sy = sy0; sy < sy1; sy += step_y) {
                if (y_cached) spk_dcache_clean_inv_span(y_va + sy * ys, span);
                if (c_cached) {
                    uint32_t crow = is_nv16 ? sy : (sy >> 1);
                    if (crow != prev_crow) {
                        spk_dcache_clean_inv_span(c_va + crow * cs, span);
                        prev_crow = crow;
                    }
                }
            }
            spk_dsb_sy();
        }

        float *dr = opt_r + row_off;
        float *dg = opt_g + row_off;
        float *db = opt_b + row_off;
        for (uint32_t bx = 0u; bx < ow; ++bx) {
            dr[bx] = 0.0f;
            dg[bx] = 0.0f;
            db[bx] = 0.0f;
        }

        /* Row-major scan: read each sampled Y/C row linearly once (100% cache-friendly!) */
        uint32_t n_sy = 0u;
        for (uint32_t sy = sy0; sy < sy1; sy += step_y) {
            const uint8_t *yr = (const uint8_t *)(uintptr_t)(y_va + sy * ys);
            const int8_t  *cr = (const int8_t  *)(uintptr_t)(c_va + (is_nv16 ? sy : (sy >> 1)) * cs);
            for (uint32_t bx = 0u; bx < ow; ++bx) {
                uint32_t sx0 = ((bx * w) / ow) & ~1u;
                uint32_t sx1 = (((bx + 1u) * w) / ow + 1u) & ~1u;
                if (sx1 <= sx0) sx1 = sx0 + 2u;
                if (sx1 > w) sx1 = w;

                float sr = dr[bx], sg = dg[bx], sb = db[bx];
                for (uint32_t sx = sx0; sx < sx1; sx += step_x) {
                    int32_t yv = (int32_t)yr[sx];
                    int32_t cb = (int32_t)cr[sx];
                    int32_t cv = (int32_t)cr[sx + 1u];
                    uint32_t r = spk_clamp_u8_i32(yv + ((359 * cv + 128) >> 8));
                    uint32_t g = spk_clamp_u8_i32(yv - ((88 * cb + 183 * cv + 128) >> 8));
                    uint32_t b = spk_clamp_u8_i32(yv + ((454 * cb + 128) >> 8));
                    sr += dec_u8[r];
                    sg += dec_u8[g];
                    sb += dec_u8[b];
                }
                dr[bx] = sr;
                dg[bx] = sg;
                db[bx] = sb;
            }
            n_sy++;
        }

        for (uint32_t bx = 0u; bx < ow; ++bx) {
            uint32_t sx0 = ((bx * w) / ow) & ~1u;
            uint32_t sx1 = (((bx + 1u) * w) / ow + 1u) & ~1u;
            if (sx1 <= sx0) sx1 = sx0 + 2u;
            if (sx1 > w) sx1 = w;
            uint32_t n_sx = (sx1 - sx0 + 1u) >> 1;
            uint32_t cnt  = n_sy * n_sx;
            float inv = (cnt > 0u) ? (1.0f / (float)cnt) : 0.0f;
            float r_avg = dr[bx] * inv;
            float g_avg = dg[bx] * inv;
            float b_avg = db[bx] * inv;
            if (use_mat) {
                spk_mat3_mul_clamp0(plan->film_raw_mat, r_avg, g_avg, b_avg,
                                    &r_avg, &g_avg, &b_avg);
            }
            dr[bx] = r_avg;
            dg[bx] = g_avg;
            db[bx] = b_avg;
        }
    }
}

/* ============================================================================
 * Pass 2 (8-bit CDU): Pre-LUT Film-Emulsion-Space Linear Optical Injection
 *   Camera Linear RGB -> Film Raw -> Boost -> (Direct + 5-Tap HF + LR Acc)
 *   -> Film Raw Inv -> OETF Encode!
 *
 * Includes both single-row (NV16 / 4:2:2) and fused row-pair (NV12 / 4:2:0)
 * entry points so NV12 chroma is NEVER corrupted between even and odd rows!
 * ============================================================================ */

static inline void spk_opt_decode_px_u8(int32_t yv, int32_t dr_c, int32_t dg_c, int32_t db_c,
                                        const SpkOptPlan *plan, const float dec_u8[256],
                                        float out_e[3]) {
    float r = dec_u8[spk_clamp_u8_i32(yv + dr_c)];
    float g = dec_u8[spk_clamp_u8_i32(yv - dg_c)];
    float b = dec_u8[spk_clamp_u8_i32(yv + db_c)];
    if (plan->use_raw_mat) {
        spk_mat3_mul_clamp0(plan->film_raw_mat, r, g, b, &r, &g, &b);
    }
    if (plan->boost_active) {
        r = spk_boost_scalar(r, plan);
        g = spk_boost_scalar(g, plan);
        b = spk_boost_scalar(b, plan);
    }
    out_e[0] = r;
    out_e[1] = g;
    out_e[2] = b;
}

static inline void spk_opt_encode_px_u8(float er, float eg, float eb,
                                        const SpkOptPlan *plan,
                                        const float enc_srgb_sqrt[513],
                                        float *out_r, float *out_g, float *out_b) {
    if (plan->use_raw_mat) {
        spk_mat3_mul_clamp0(plan->film_raw_inv, er, eg, eb, &er, &eg, &eb);
    }
    *out_r = spk_opt_encode_u8(er, plan->eff_cs, enc_srgb_sqrt);
    *out_g = spk_opt_encode_u8(eg, plan->eff_cs, enc_srgb_sqrt);
    *out_b = spk_opt_encode_u8(eb, plan->eff_cs, enc_srgb_sqrt);
}

static inline void spk_opt_sample_acc(uint32_t ow, uint32_t row0_off, uint32_t row1_off,
                                      float wy0, float wy1, float fxc,
                                      const float *acc_r, const float *acc_g, const float *acc_b,
                                      float *ar, float *ag, float *ab) {
    if (fxc < 0.0f) fxc = 0.0f;
    if (fxc > (float)(ow - 1u)) fxc = (float)(ow - 1u);
    uint32_t bx0 = (uint32_t)fxc;
    uint32_t bx1 = (bx0 + 1u < ow) ? (bx0 + 1u) : bx0;
    float wx1 = fxc - (float)bx0;
    float wx0 = 1.0f - wx1;
    uint32_t i00 = row0_off + bx0, i01 = row0_off + bx1;
    uint32_t i10 = row1_off + bx0, i11 = row1_off + bx1;
    float w00 = wx0 * wy0, w01 = wx1 * wy0, w10 = wx0 * wy1, w11 = wx1 * wy1;
    *ar = acc_r[i00] * w00 + acc_r[i01] * w01 + acc_r[i10] * w10 + acc_r[i11] * w11;
    *ag = acc_g[i00] * w00 + acc_g[i01] * w01 + acc_g[i10] * w10 + acc_g[i11] * w11;
    *ab = acc_b[i00] * w00 + acc_b[i01] * w01 + acc_b[i10] * w10 + acc_b[i11] * w11;
}

static inline void spk_opt_calc_y_coord(uint32_t phys_row, uint32_t phys_h,
                                        uint32_t ow, uint32_t oh,
                                        uint32_t *row0_off, uint32_t *row1_off,
                                        float *wy0, float *wy1) {
    float fy = (phys_h > 1u) ? (((float)phys_row + 0.5f) * (float)oh / (float)phys_h - 0.5f) : 0.0f;
    if (fy < 0.0f) fy = 0.0f;
    if (fy > (float)(oh - 1u)) fy = (float)(oh - 1u);
    uint32_t by0 = (uint32_t)fy;
    uint32_t by1 = (by0 + 1u < oh) ? (by0 + 1u) : by0;
    *wy1 = fy - (float)by0;
    *wy0 = 1.0f - (*wy1);
    *row0_off = by0 * ow;
    *row1_off = by1 * ow;
}

#ifdef __ARM_NEON
/* Slow-path 4-lane NEON highlight boost (only entered for specular highlights > 4 EV above midgray) */
static SPK_HOT_NOINLINE void spk_boost4_slow_neon(float v[4], const SpkOptPlan *plan) {
    float32x4_t xv  = vld1q_f32(v);
    float32x4_t x0  = vdupq_n_f32(plan->boost_raw_x0);
    uint32x4_t  gt  = vcgtq_f32(xv, x0);
    float32x4_t dx  = vmulq_n_f32(vsubq_f32(xv, x0), plan->boost_inv_max);
    float32x4_t adx = vminq_f32(vmulq_n_f32(dx, plan->boost_a), vdupq_n_f32(16.0f));
    float32x4_t ex  = spk_expq_f32(adx);
    float32x4_t bst = vmlaq_n_f32(xv, vsubq_f32(vsubq_f32(ex, adx), vdupq_n_f32(1.0f)), plan->boost_scale);
    vst1q_f32(v, vbslq_f32(gt, bst, xv));
}

/* 4-lane NEON highlight boost in-place on out[4] with inline fast skip (3 cycles for non-specular pixels) */
static inline void spk_boost4_buf_neon(float v[4], const SpkOptPlan *plan) {
    float32x4_t xv = vld1q_f32(v);
    float32x4_t x0 = vdupq_n_f32(plan->boost_raw_x0);
    uint32x4_t  gt = vcgtq_f32(xv, x0);
    uint64_t any = vget_lane_u64(vreinterpret_u64_u32(vorr_u32(vget_low_u32(gt), vget_high_u32(gt))), 0);
    if (__builtin_expect(any != 0ULL, 0))
        spk_boost4_slow_neon(v, plan);
}

/* 4-lane NEON highlight boost returning vector (used by 10-bit HSP optics) */
static inline float32x4_t spk_boost4_neon(float32x4_t xv, const SpkOptPlan *plan) {
    float32x4_t x0 = vdupq_n_f32(plan->boost_raw_x0);
    uint32x4_t  gt = vcgtq_f32(xv, x0);
    uint64_t any = vget_lane_u64(vreinterpret_u64_u32(vorr_u32(vget_low_u32(gt), vget_high_u32(gt))), 0);
    if (__builtin_expect(any == 0ULL, 1))
        return xv;
    float tmp[4];
    vst1q_f32(tmp, xv);
    spk_boost4_slow_neon(tmp, plan);
    return vld1q_f32(tmp);
}

/* 4-lane sRGB linear -> [0..255] float32 using single-instruction VFPv4 vsqrt.f32 + 2 KB L1 LUT */
static SPK_HOT_NOINLINE float32x4_t spk_encode_srgb_q_u8f(float32x4_t lin, const float enc_srgb_sqrt[513]) {
    float buf[4];
    vst1q_f32(buf, lin);
    for (uint32_t k = 0u; k < 4u; ++k) {
        float x = buf[k];
        if (x <= 0.0f) { buf[k] = 0.0f; continue; }
        if (x >= 1.0f) { buf[k] = 255.0f; continue; }
        float pos = spk_sqrtf(x) * 512.0f;
        uint32_t idx = (uint32_t)pos;
        if (idx >= 512u) { buf[k] = 255.0f; continue; }
        float f = pos - (float)idx;
        buf[k] = enc_srgb_sqrt[idx] + (enc_srgb_sqrt[idx + 1u] - enc_srgb_sqrt[idx]) * f;
    }
    return vld1q_f32(buf);
}

/* Decode 4 pixels (2 chroma pairs) into Film Emulsion Raw + Boost -> out[3][4] (stack < 128 B!) */
static SPK_HOT_NOINLINE void spk_opt_decode4_u8_neon_buf(const uint8_t *yp, const int8_t *cp,
                                                         const SpkOptPlan *plan, const float dec_u8[256],
                                                         float out[3][4]) {
    int32_t cb0 = (int32_t)cp[0], cr0 = (int32_t)cp[1];
    int32_t cb1 = (int32_t)cp[2], cr1 = (int32_t)cp[3];
    int32_t dr0 = (359 * cr0 + 128) >> 8;
    int32_t dg0 = (88 * cb0 + 183 * cr0 + 128) >> 8;
    int32_t db0 = (454 * cb0 + 128) >> 8;
    int32_t dr1 = (359 * cr1 + 128) >> 8;
    int32_t dg1 = (88 * cb1 + 183 * cr1 + 128) >> 8;
    int32_t db1 = (454 * cb1 + 128) >> 8;

    int32_t y0 = (int32_t)yp[0], y1 = (int32_t)yp[1];
    int32_t y2 = (int32_t)yp[2], y3 = (int32_t)yp[3];

    float32x4_t r = vdupq_n_f32(0.0f), g = vdupq_n_f32(0.0f), b = vdupq_n_f32(0.0f);
    r = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y0 + dr0)], r, 0);
    g = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y0 - dg0)], g, 0);
    b = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y0 + db0)], b, 0);

    r = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y1 + dr0)], r, 1);
    g = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y1 - dg0)], g, 1);
    b = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y1 + db0)], b, 1);

    r = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y2 + dr1)], r, 2);
    g = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y2 - dg1)], g, 2);
    b = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y2 + db1)], b, 2);

    r = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y3 + dr1)], r, 3);
    g = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y3 - dg1)], g, 3);
    b = vld1q_lane_f32(&dec_u8[spk_clamp_u8_i32(y3 + db1)], b, 3);

    if (plan->use_raw_mat) {
        const float *m = plan->film_raw_mat;
        const float32x4_t zero = vdupq_n_f32(0.0f);
        float32x4_t nr = vmaxq_f32(vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(r, m[0]), g, m[1]), b, m[2]), zero);
        float32x4_t ng = vmaxq_f32(vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(r, m[3]), g, m[4]), b, m[5]), zero);
        float32x4_t nb = vmaxq_f32(vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(r, m[6]), g, m[7]), b, m[8]), zero);
        r = nr; g = ng; b = nb;
    }
    vst1q_f32(out[0], r);
    vst1q_f32(out[1], g);
    vst1q_f32(out[2], b);
    if (plan->boost_active) {
        spk_boost4_buf_neon(out[0], plan);
        spk_boost4_buf_neon(out[1], plan);
        spk_boost4_buf_neon(out[2], plan);
    }
}

/* Encode 4 Film Emulsion Raw pixels in[3][4] -> OETF RGB [0..255], write Y[0..3],
 * and optionally return pair-averaged RGB in pair_rgb[3][2] (stack < 160 B!) */
static SPK_HOT_NOINLINE void spk_opt_encode4_u8_neon_buf(const float in[3][4],
                                                         const SpkOptPlan *plan,
                                                         const float enc_srgb_sqrt[513],
                                                         uint8_t *yp,
                                                         float pair_rgb[3][2]) {
    float32x4_t er = vld1q_f32(in[0]);
    float32x4_t eg = vld1q_f32(in[1]);
    float32x4_t eb = vld1q_f32(in[2]);

    if (plan->use_raw_mat) {
        const float *m = plan->film_raw_inv;
        const float32x4_t zero = vdupq_n_f32(0.0f);
        float32x4_t nr = vmaxq_f32(vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(er, m[0]), eg, m[1]), eb, m[2]), zero);
        float32x4_t ng = vmaxq_f32(vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(er, m[3]), eg, m[4]), eb, m[5]), zero);
        float32x4_t nb = vmaxq_f32(vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(er, m[6]), eg, m[7]), eb, m[8]), zero);
        er = nr; eg = ng; eb = nb;
    }
    float32x4_t r, g, b;
    if (plan->eff_cs == 0u) {
        r = spk_encode_vlog_q_u8f(er);
        g = spk_encode_vlog_q_u8f(eg);
        b = spk_encode_vlog_q_u8f(eb);
    } else if (plan->eff_cs == 1u) {
        r = spk_encode_srgb_q_u8f(er, enc_srgb_sqrt);
        g = spk_encode_srgb_q_u8f(eg, enc_srgb_sqrt);
        b = spk_encode_srgb_q_u8f(eb, enc_srgb_sqrt);
    } else {
        r = spk_encode_hlg_q_f32(er, 255.0f);
        g = spk_encode_hlg_q_f32(eg, 255.0f);
        b = spk_encode_hlg_q_f32(eb, 255.0f);
    }

    float32x4_t yf = vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(vdupq_n_f32(0.5f), r, 0.299f), g, 0.587f), b, 0.114f);
    int32x4_t   yi = vcvtq_s32_f32(yf);
    uint8x8_t   yu = vqmovun_s16(vcombine_s16(vqmovn_s32(yi), vdup_n_s16(0)));
    yp[0] = vget_lane_u8(yu, 0);
    yp[1] = vget_lane_u8(yu, 1);
    yp[2] = vget_lane_u8(yu, 2);
    yp[3] = vget_lane_u8(yu, 3);

    if (pair_rgb) {
        vst1_f32(pair_rgb[0], vmul_n_f32(vpadd_f32(vget_low_f32(r), vget_high_f32(r)), 0.5f));
        vst1_f32(pair_rgb[1], vmul_n_f32(vpadd_f32(vget_low_f32(g), vget_high_f32(g)), 0.5f));
        vst1_f32(pair_rgb[2], vmul_n_f32(vpadd_f32(vget_low_f32(b), vget_high_f32(b)), 0.5f));
    }
}

static inline void spk_opt_write_chroma2_neon(int8_t *cp,
                                              float32x2_t rm, float32x2_t gm, float32x2_t bm) {
    const float32x2_t zero = vdup_n_f32(0.0f);
    const float32x2_t hp   = vdup_n_f32(0.5f);
    const float32x2_t hn   = vdup_n_f32(-0.5f);
    float32x2_t cbf = vmla_n_f32(vmla_n_f32(vmul_n_f32(bm, 0.5f), rm, -0.168736f), gm, -0.331264f);
    float32x2_t crf = vmla_n_f32(vmla_n_f32(vmul_n_f32(rm, 0.5f), gm, -0.418688f), bm, -0.081312f);
    cbf = vadd_f32(cbf, vbsl_f32(vcge_f32(cbf, zero), hp, hn));
    crf = vadd_f32(crf, vbsl_f32(vcge_f32(crf, zero), hp, hn));
    int32x4_t ci = vcombine_s32(vcvt_s32_f32(cbf), vcvt_s32_f32(crf));
    int8x8_t  cs = vqmovn_s16(vcombine_s16(vqmovn_s32(ci), vdup_n_s16(0)));
    /* lanes: 0=cb0, 1=cb1, 2=cr0, 3=cr1 */
    cp[0] = vget_lane_s8(cs, 0);
    cp[1] = vget_lane_s8(cs, 2);
    cp[2] = vget_lane_s8(cs, 1);
    cp[3] = vget_lane_s8(cs, 3);
}

static SPK_NOINLINE void spk_opt_apply_row_u8_direct_neon(uint8_t *y_row, int8_t *c_row, int do_chroma,
                                                          uint32_t w_even, uint32_t row0_off, uint32_t row1_off,
                                                          float wy0, float wy1, int do_lr, float dx,
                                                          SpkOptScratch *sc) {
    const SpkOptPlan *plan = sc->plan;
    const float *acc_r = sc->acc_r, *acc_g = sc->acc_g, *acc_b = sc->acc_b;
    const float *dec_u8 = sc->dec_u8, *enc_srgb_sqrt = sc->enc_srgb;
    uint32_t ow = plan->opt_w;
    float fx = dx - 0.5f;
    float c0r = plan->direct_m[0] + plan->hf_k[0][0];
    float c0g = plan->direct_m[1] + plan->hf_k[1][0];
    float c0b = plan->direct_m[2] + plan->hf_k[2][0];
    uint32_t w4 = w_even & ~3u;

    for (uint32_t x = 0u; x < w4; x += 4u) {
        float32x4_t ar = vdupq_n_f32(0.0f), ag = vdupq_n_f32(0.0f), ab = vdupq_n_f32(0.0f);
        if (do_lr) {
            spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][0], &sc->ap_a[1][0], &sc->ap_a[2][0]);
            spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx + dx * 2.0f, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][1], &sc->ap_a[1][1], &sc->ap_a[2][1]);
            ar = vcombine_f32(vdup_n_f32(sc->ap_a[0][0]), vdup_n_f32(sc->ap_a[0][1]));
            ag = vcombine_f32(vdup_n_f32(sc->ap_a[1][0]), vdup_n_f32(sc->ap_a[1][1]));
            ab = vcombine_f32(vdup_n_f32(sc->ap_a[2][0]), vdup_n_f32(sc->ap_a[2][1]));
        }
        fx += dx * 4.0f;

        spk_opt_decode4_u8_neon_buf(y_row + x, c_row + x, plan, dec_u8, sc->io);
        vst1q_f32(sc->io[0], vmlaq_n_f32(ar, vld1q_f32(sc->io[0]), c0r));
        vst1q_f32(sc->io[1], vmlaq_n_f32(ag, vld1q_f32(sc->io[1]), c0g));
        vst1q_f32(sc->io[2], vmlaq_n_f32(ab, vld1q_f32(sc->io[2]), c0b));

        if (do_chroma) {
            spk_opt_encode4_u8_neon_buf(sc->io, plan, enc_srgb_sqrt, y_row + x, sc->pra);
            spk_opt_write_chroma2_neon(c_row + x, vld1_f32(sc->pra[0]), vld1_f32(sc->pra[1]), vld1_f32(sc->pra[2]));
        } else {
            spk_opt_encode4_u8_neon_buf(sc->io, plan, enc_srgb_sqrt, y_row + x, 0);
        }
    }

    for (uint32_t x = w4; x < w_even; x += 2u) {
        float ar = 0.0f, ag = 0.0f, ab = 0.0f;
        if (do_lr)
            spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx, acc_r, acc_g, acc_b, &ar, &ag, &ab);
        fx += dx * 2.0f;
        int32_t cb = (int32_t)c_row[x], cr = (int32_t)c_row[x + 1u];
        int32_t dr_c = (359 * cr + 128) >> 8, dg_c = (88 * cb + 183 * cr + 128) >> 8, db_c = (454 * cb + 128) >> 8;
        float r0, g0, b0, r1, g1, b1;
        spk_opt_decode_px_u8((int32_t)y_row[x], dr_c, dg_c, db_c, plan, dec_u8, sc->wa[0]);
        spk_opt_decode_px_u8((int32_t)y_row[x + 1u], dr_c, dg_c, db_c, plan, dec_u8, sc->wa[1]);
        spk_opt_encode_px_u8(c0r * sc->wa[0][0] + ar, c0g * sc->wa[0][1] + ag, c0b * sc->wa[0][2] + ab, plan, enc_srgb_sqrt, &r0, &g0, &b0);
        spk_opt_encode_px_u8(c0r * sc->wa[1][0] + ar, c0g * sc->wa[1][1] + ag, c0b * sc->wa[1][2] + ab, plan, enc_srgb_sqrt, &r1, &g1, &b1);
        y_row[x]      = spk_clamp_u8_i32((int32_t)(0.299f * r0 + 0.587f * g0 + 0.114f * b0 + 0.5f));
        y_row[x + 1u] = spk_clamp_u8_i32((int32_t)(0.299f * r1 + 0.587f * g1 + 0.114f * b1 + 0.5f));
        if (do_chroma) {
            float rm = 0.5f * (r0 + r1), gm = 0.5f * (g0 + g1), bm = 0.5f * (b0 + b1);
            float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
            float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
            c_row[x]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
            c_row[x + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));
        }
    }
}

static SPK_HOT_NOINLINE void spk_opt_hf5_encode4_neon(const float prev[3][4],
                                                      const float cur[3][4],
                                                      const float nxt[3][4],
                                                      const float acc_pair[3][2],
                                                      int do_lr,
                                                      SpkOptScratch *sc,
                                                      uint8_t *yp,
                                                      float pair_rgb[3][2]) {
    const SpkOptPlan *plan = sc->plan;
    for (uint32_t c = 0u; c < 3u; ++c) {
        float32x4_t vp = vld1q_f32(prev[c]);
        float32x4_t vc = vld1q_f32(cur[c]);
        float32x4_t vn = vld1q_f32(nxt[c]);
        float32x4_t va = do_lr ? vcombine_f32(vdup_n_f32(acc_pair[c][0]), vdup_n_f32(acc_pair[c][1]))
                               : vdupq_n_f32(0.0f);
        float c0 = plan->direct_m[c] + plan->hf_k[c][0];
        float c1 = plan->hf_k[c][1];
        float c2 = plan->hf_k[c][2];
        float32x4_t vo = vmlaq_n_f32(
            vmlaq_n_f32(vmlaq_n_f32(va, vc, c0),
                        vaddq_f32(vextq_f32(vp, vc, 3), vextq_f32(vc, vn, 1)), c1),
            vaddq_f32(vextq_f32(vp, vc, 2), vextq_f32(vc, vn, 2)), c2);
        vst1q_f32(sc->io[c], vo);
    }
    spk_opt_encode4_u8_neon_buf(sc->io, plan, sc->enc_srgb, yp, pair_rgb);
}

static SPK_NOINLINE void spk_opt_apply_row_u8_hf_neon(uint8_t *y_row, int8_t *c_row, int do_chroma,
                                                          uint32_t w_even, uint32_t row0_off, uint32_t row1_off,
                                                          float wy0, float wy1, int do_lr, float dx,
                                                          SpkOptScratch *sc) {
    const SpkOptPlan *plan = sc->plan;
    const float *acc_r = sc->acc_r, *acc_g = sc->acc_g, *acc_b = sc->acc_b;
    const float *dec_u8 = sc->dec_u8, *enc_srgb_sqrt = sc->enc_srgb;
    uint32_t ow = plan->opt_w;
    float fx = dx - 0.5f;
    uint32_t w4 = w_even & ~3u;

    spk_opt_decode4_u8_neon_buf(y_row, c_row, plan, dec_u8, sc->cur_a);
    for (uint32_t c = 0u; c < 3u; ++c) {
        sc->prev_a[c][0] = sc->cur_a[c][0]; sc->prev_a[c][1] = sc->cur_a[c][1];
        sc->prev_a[c][2] = sc->cur_a[c][1]; sc->prev_a[c][3] = sc->cur_a[c][0];
    }

    for (uint32_t x = 0u; x < w4; x += 4u) {
        if (x + 4u < w4) {
            spk_opt_decode4_u8_neon_buf(y_row + x + 4u, c_row + x + 4u, plan, dec_u8, sc->nxt_a);
        } else if (x + 4u < w_even) {
            int32_t cb = (int32_t)c_row[w4], cr = (int32_t)c_row[w4 + 1u];
            int32_t dr_c = (359 * cr + 128) >> 8, dg_c = (88 * cb + 183 * cr + 128) >> 8, db_c = (454 * cb + 128) >> 8;
            spk_opt_decode_px_u8((int32_t)y_row[w4],      dr_c, dg_c, db_c, plan, dec_u8, sc->wa[0]);
            spk_opt_decode_px_u8((int32_t)y_row[w4 + 1u], dr_c, dg_c, db_c, plan, dec_u8, sc->wa[1]);
            for (uint32_t c = 0u; c < 3u; ++c) {
                sc->nxt_a[c][0] = sc->wa[0][c]; sc->nxt_a[c][1] = sc->wa[1][c];
                sc->nxt_a[c][2] = sc->wa[1][c]; sc->nxt_a[c][3] = sc->wa[0][c];
            }
        } else {
            for (uint32_t c = 0u; c < 3u; ++c) {
                sc->nxt_a[c][0] = sc->cur_a[c][3]; sc->nxt_a[c][1] = sc->cur_a[c][2];
                sc->nxt_a[c][2] = sc->cur_a[c][2]; sc->nxt_a[c][3] = sc->cur_a[c][3];
            }
        }

        if (do_lr) {
            spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][0], &sc->ap_a[1][0], &sc->ap_a[2][0]);
            spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx + dx * 2.0f, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][1], &sc->ap_a[1][1], &sc->ap_a[2][1]);
        }
        fx += dx * 4.0f;

        if (do_chroma) {
            spk_opt_hf5_encode4_neon(sc->prev_a, sc->cur_a, sc->nxt_a, sc->ap_a, do_lr, sc, y_row + x, sc->pra);
            spk_opt_write_chroma2_neon(c_row + x, vld1_f32(sc->pra[0]), vld1_f32(sc->pra[1]), vld1_f32(sc->pra[2]));
        } else {
            spk_opt_hf5_encode4_neon(sc->prev_a, sc->cur_a, sc->nxt_a, sc->ap_a, do_lr, sc, y_row + x, 0);
        }

        for (uint32_t c = 0u; c < 3u; ++c) {
            vst1q_f32(sc->prev_a[c], vld1q_f32(sc->cur_a[c]));
            vst1q_f32(sc->cur_a[c],  vld1q_f32(sc->nxt_a[c]));
        }
    }

    if (w_even > w4) {
        float ar = 0.0f, ag = 0.0f, ab = 0.0f;
        if (do_lr)
            spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx, acc_r, acc_g, acc_b, &ar, &ag, &ab);
        float c0r = plan->direct_m[0] + plan->hf_k[0][0], c0g = plan->direct_m[1] + plan->hf_k[1][0], c0b = plan->direct_m[2] + plan->hf_k[2][0];
        float c1r = plan->hf_k[0][1], c1g = plan->hf_k[1][1], c1b = plan->hf_k[2][1];
        float c2r = plan->hf_k[0][2], c2g = plan->hf_k[1][2], c2b = plan->hf_k[2][2];
        float r0, g0, b0, r1, g1, b1;
        spk_opt_encode_px_u8(c0r * sc->cur_a[0][0] + c1r * (sc->prev_a[0][3] + sc->cur_a[0][1]) + c2r * (sc->prev_a[0][2] + sc->cur_a[0][2]) + ar,
                             c0g * sc->cur_a[1][0] + c1g * (sc->prev_a[1][3] + sc->cur_a[1][1]) + c2g * (sc->prev_a[1][2] + sc->cur_a[1][2]) + ag,
                             c0b * sc->cur_a[2][0] + c1b * (sc->prev_a[2][3] + sc->cur_a[2][1]) + c2b * (sc->prev_a[2][2] + sc->cur_a[2][2]) + ab,
                             plan, enc_srgb_sqrt, &r0, &g0, &b0);
        spk_opt_encode_px_u8(c0r * sc->cur_a[0][1] + c1r * (sc->cur_a[0][0] + sc->cur_a[0][2]) + c2r * (sc->prev_a[0][3] + sc->cur_a[0][3]) + ar,
                             c0g * sc->cur_a[1][1] + c1g * (sc->cur_a[1][0] + sc->cur_a[1][2]) + c2g * (sc->prev_a[1][3] + sc->cur_a[1][3]) + ag,
                             c0b * sc->cur_a[2][1] + c1b * (sc->cur_a[2][0] + sc->cur_a[2][2]) + c2b * (sc->prev_a[2][3] + sc->cur_a[2][3]) + ab,
                             plan, enc_srgb_sqrt, &r1, &g1, &b1);
        y_row[w4]      = spk_clamp_u8_i32((int32_t)(0.299f * r0 + 0.587f * g0 + 0.114f * b0 + 0.5f));
        y_row[w4 + 1u] = spk_clamp_u8_i32((int32_t)(0.299f * r1 + 0.587f * g1 + 0.114f * b1 + 0.5f));
        if (do_chroma) {
            float rm = 0.5f * (r0 + r1), gm = 0.5f * (g0 + g1), bm = 0.5f * (b0 + b1);
            float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
            float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
            c_row[w4]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
            c_row[w4 + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));
        }
    }
}
#endif /* __ARM_NEON */

static void spk_opt_apply_row_u8(uint8_t *y_row, int8_t *c_row, int do_chroma,
                                 uint32_t w, uint32_t row, uint32_t h,
                                 const SpkOptPlan *plan,
                                 const float *acc_r, const float *acc_g, const float *acc_b,
                                 const float dec_u8[256], const float enc_srgb_sqrt[513],
                                 SpkOptScratch *sc) {
    uint32_t w_even = w & ~1u;
    if (w_even < 2u) return;

    uint32_t ow = plan->opt_w;
    uint32_t oh = plan->opt_h;
    int do_lr = (plan->lr_active && acc_r && acc_g && acc_b) ? 1 : 0;

    uint32_t row0_off = 0u, row1_off = 0u;
    float wy0 = 1.0f, wy1 = 0.0f;
    if (do_lr)
        spk_opt_calc_y_coord(row, h, ow, oh, &row0_off, &row1_off, &wy0, &wy1);

    float dx = (w > 1u) ? ((float)ow / (float)w) : 0.0f;

#ifdef __ARM_NEON
    if (!sc) return;
    sc->plan = plan; sc->acc_r = acc_r; sc->acc_g = acc_g; sc->acc_b = acc_b;
    sc->dec_u8 = dec_u8; sc->enc_srgb = enc_srgb_sqrt;
    if (!plan->hf_active) {
        spk_opt_apply_row_u8_direct_neon(y_row, c_row, do_chroma, w_even,
                                         row0_off, row1_off, wy0, wy1, do_lr, dx, sc);
    } else if (w_even >= 4u) {
        spk_opt_apply_row_u8_hf_neon(y_row, c_row, do_chroma, w_even,
                                     row0_off, row1_off, wy0, wy1, do_lr, dx, sc);
    }
    return;
#else
    (void)sc;
    float fx = dx - 0.5f;

    float c0r = plan->direct_m[0] + plan->hf_k[0][0];
    float c0g = plan->direct_m[1] + plan->hf_k[1][0];
    float c0b = plan->direct_m[2] + plan->hf_k[2][0];

    if (!plan->hf_active) {
        /* Fast direct path (no 5-tap HF neighbors needed) */
        for (uint32_t x = 0u; x < w_even; x += 2u) {
            float ar = 0.0f, ag = 0.0f, ab = 0.0f;
            if (do_lr)
                spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx,
                                   acc_r, acc_g, acc_b, &ar, &ag, &ab);
            fx += dx * 2.0f;

            int32_t cb = (int32_t)c_row[x];
            int32_t cr = (int32_t)c_row[x + 1u];
            int32_t dr_c = (359 * cr + 128) >> 8;
            int32_t dg_c = (88 * cb + 183 * cr + 128) >> 8;
            int32_t db_c = (454 * cb + 128) >> 8;

            float e0[3], e1[3];
            spk_opt_decode_px_u8((int32_t)y_row[x],      dr_c, dg_c, db_c, plan, dec_u8, e0);
            spk_opt_decode_px_u8((int32_t)y_row[x + 1u], dr_c, dg_c, db_c, plan, dec_u8, e1);

            float r0, g0, b0, r1, g1, b1;
            spk_opt_encode_px_u8(c0r * e0[0] + ar, c0g * e0[1] + ag, c0b * e0[2] + ab,
                                 plan, enc_srgb_sqrt, &r0, &g0, &b0);
            spk_opt_encode_px_u8(c0r * e1[0] + ar, c0g * e1[1] + ag, c0b * e1[2] + ab,
                                 plan, enc_srgb_sqrt, &r1, &g1, &b1);

            y_row[x]      = spk_clamp_u8_i32((int32_t)(0.299f * r0 + 0.587f * g0 + 0.114f * b0 + 0.5f));
            y_row[x + 1u] = spk_clamp_u8_i32((int32_t)(0.299f * r1 + 0.587f * g1 + 0.114f * b1 + 0.5f));

            if (do_chroma) {
                float rm = 0.5f * (r0 + r1);
                float gm = 0.5f * (g0 + g1);
                float bm = 0.5f * (b0 + b1);
                float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
                float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
                c_row[x]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
                c_row[x + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));
            }
        }
        return;
    }

    /* Full-res symmetric 5-tap HF rolling register window (1x decode/px, zero heap!) */
    float c1r = plan->hf_k[0][1], c1g = plan->hf_k[1][1], c1b = plan->hf_k[2][1];
    float c2r = plan->hf_k[0][2], c2g = plan->hf_k[1][2], c2b = plan->hf_k[2][2];

    float em2[3], em1[3], e0[3], e1[3], ep2[3], ep3[3];
    {
        int32_t cb = (int32_t)c_row[0];
        int32_t cr = (int32_t)c_row[1];
        int32_t dr_c = (359 * cr + 128) >> 8;
        int32_t dg_c = (88 * cb + 183 * cr + 128) >> 8;
        int32_t db_c = (454 * cb + 128) >> 8;
        spk_opt_decode_px_u8((int32_t)y_row[0], dr_c, dg_c, db_c, plan, dec_u8, e0);
        spk_opt_decode_px_u8((int32_t)y_row[1], dr_c, dg_c, db_c, plan, dec_u8, e1);
        /* Reflect left boundary: reflect(-1)=0 (e0), reflect(-2)=1 (e1) */
        for (uint32_t c = 0u; c < 3u; ++c) { em1[c] = e0[c]; em2[c] = e1[c]; }
    }

    for (uint32_t x = 0u; x < w_even; x += 2u) {
        /* Lookahead decode of unmodified pair (x+2, x+3) BEFORE writing (x, x+1) */
        if (x + 2u < w_even) {
            int32_t cb = (int32_t)c_row[x + 2u];
            int32_t cr = (int32_t)c_row[x + 3u];
            int32_t dr_c = (359 * cr + 128) >> 8;
            int32_t dg_c = (88 * cb + 183 * cr + 128) >> 8;
            int32_t db_c = (454 * cb + 128) >> 8;
            spk_opt_decode_px_u8((int32_t)y_row[x + 2u], dr_c, dg_c, db_c, plan, dec_u8, ep2);
            spk_opt_decode_px_u8((int32_t)y_row[x + 3u], dr_c, dg_c, db_c, plan, dec_u8, ep3);
        } else {
            /* Reflect right boundary: reflect(w)=w-1 (e1), reflect(w+1)=w-2 (e0) */
            for (uint32_t c = 0u; c < 3u; ++c) { ep2[c] = e1[c]; ep3[c] = e0[c]; }
        }

        float ar = 0.0f, ag = 0.0f, ab = 0.0f;
        if (do_lr)
            spk_opt_sample_acc(ow, row0_off, row1_off, wy0, wy1, fx,
                               acc_r, acc_g, acc_b, &ar, &ag, &ab);
        fx += dx * 2.0f;

        float er0 = c0r * e0[0] + c1r * (em1[0] + e1[0]) + c2r * (em2[0] + ep2[0]) + ar;
        float eg0 = c0g * e0[1] + c1g * (em1[1] + e1[1]) + c2g * (em2[1] + ep2[1]) + ag;
        float eb0 = c0b * e0[2] + c1b * (em1[2] + e1[2]) + c2b * (em2[2] + ep2[2]) + ab;

        float er1 = c0r * e1[0] + c1r * (e0[0] + ep2[0]) + c2r * (em1[0] + ep3[0]) + ar;
        float eg1 = c0g * e1[1] + c1g * (e0[1] + ep2[1]) + c2g * (em1[1] + ep3[1]) + ag;
        float eb1 = c0b * e1[2] + c1b * (e0[2] + ep2[2]) + c2b * (em1[2] + ep3[2]) + ab;

        float r0, g0, b0, r1, g1, b1;
        spk_opt_encode_px_u8(er0, eg0, eb0, plan, enc_srgb_sqrt, &r0, &g0, &b0);
        spk_opt_encode_px_u8(er1, eg1, eb1, plan, enc_srgb_sqrt, &r1, &g1, &b1);

        y_row[x]      = spk_clamp_u8_i32((int32_t)(0.299f * r0 + 0.587f * g0 + 0.114f * b0 + 0.5f));
        y_row[x + 1u] = spk_clamp_u8_i32((int32_t)(0.299f * r1 + 0.587f * g1 + 0.114f * b1 + 0.5f));

        if (do_chroma) {
            float rm = 0.5f * (r0 + r1);
            float gm = 0.5f * (g0 + g1);
            float bm = 0.5f * (b0 + b1);
            float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
            float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
            c_row[x]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
            c_row[x + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));
        }

        for (uint32_t c = 0u; c < 3u; ++c) {
            em2[c] = e0[c];
            em1[c] = e1[c];
            e0[c]  = ep2[c];
            e1[c]  = ep3[c];
        }
    }
#endif /* !__ARM_NEON */
}

/* Evaluate 5-tap HF + LR additive field for one 2-pixel pair from rolling window w[6][3]
 * ({em2, em1, e0, e1, ep2, ep3}), write Y outputs, and accumulate encoded RGB sums. */
static SPK_NOINLINE void spk_opt_eval_hf_pair_u8(const SpkOptPlan *plan,
                                                 const float enc_srgb_sqrt[513],
                                                 const float w[6][3],
                                                 float ar, float ag, float ab,
                                                 uint8_t *y_out0, uint8_t *y_out1,
                                                 float *r_sum, float *g_sum, float *b_sum) {
    float c0r = plan->direct_m[0] + plan->hf_k[0][0];
    float c0g = plan->direct_m[1] + plan->hf_k[1][0];
    float c0b = plan->direct_m[2] + plan->hf_k[2][0];
    float c1r = plan->hf_k[0][1], c1g = plan->hf_k[1][1], c1b = plan->hf_k[2][1];
    float c2r = plan->hf_k[0][2], c2g = plan->hf_k[1][2], c2b = plan->hf_k[2][2];

    float r0, g0, b0;
    spk_opt_encode_px_u8(
        c0r * w[2][0] + c1r * (w[1][0] + w[3][0]) + c2r * (w[0][0] + w[4][0]) + ar,
        c0g * w[2][1] + c1g * (w[1][1] + w[3][1]) + c2g * (w[0][1] + w[4][1]) + ag,
        c0b * w[2][2] + c1b * (w[1][2] + w[3][2]) + c2b * (w[0][2] + w[4][2]) + ab,
        plan, enc_srgb_sqrt, &r0, &g0, &b0);
    *y_out0 = spk_clamp_u8_i32((int32_t)(0.299f * r0 + 0.587f * g0 + 0.114f * b0 + 0.5f));
    *r_sum += r0; *g_sum += g0; *b_sum += b0;

    spk_opt_encode_px_u8(
        c0r * w[3][0] + c1r * (w[2][0] + w[4][0]) + c2r * (w[1][0] + w[5][0]) + ar,
        c0g * w[3][1] + c1g * (w[2][1] + w[4][1]) + c2g * (w[1][1] + w[5][1]) + ag,
        c0b * w[3][2] + c1b * (w[2][2] + w[4][2]) + c2b * (w[1][2] + w[5][2]) + ab,
        plan, enc_srgb_sqrt, &r0, &g0, &b0);
    *y_out1 = spk_clamp_u8_i32((int32_t)(0.299f * r0 + 0.587f * g0 + 0.114f * b0 + 0.5f));
    *r_sum += r0; *g_sum += g0; *b_sum += b0;
}

#ifndef __ARM_NEON
static SPK_NOINLINE void spk_opt_apply_rowpair_nv12_hf(uint8_t *y_row0, uint8_t *y_row1, int8_t *c_row,
                                                       uint32_t w_even, uint32_t phys_row0, uint32_t phys_row1,
                                                       uint32_t phys_h,
                                                       const SpkOptPlan *plan,
                                                       const float *acc_r, const float *acc_g, const float *acc_b,
                                                       const float dec_u8[256], const float enc_srgb_sqrt[513]) {
    uint32_t ow = plan->opt_w;
    uint32_t oh = plan->opt_h;
    int do_lr = (plan->lr_active && acc_r && acc_g && acc_b) ? 1 : 0;

    uint32_t r0a = 0u, r1a = 0u, r0b = 0u, r1b = 0u;
    float wy0a = 1.0f, wy1a = 0.0f, wy0b = 1.0f, wy1b = 0.0f;
    if (do_lr) {
        spk_opt_calc_y_coord(phys_row0, phys_h, ow, oh, &r0a, &r1a, &wy0a, &wy1a);
        spk_opt_calc_y_coord(phys_row1, phys_h, ow, oh, &r0b, &r1b, &wy0b, &wy1b);
    }

    float dx = (w_even > 1u) ? ((float)ow / (float)w_even) : 0.0f;
    float fx = dx - 0.5f;

    /* Rolling 6-element windows: [0]=m2, [1]=m1, [2]=e0, [3]=e1, [4]=p2, [5]=p3 */
    float wa[6][3], wb[6][3];
    {
        int32_t cb = (int32_t)c_row[0];
        int32_t cr = (int32_t)c_row[1];
        int32_t dr_c = (359 * cr + 128) >> 8;
        int32_t dg_c = (88 * cb + 183 * cr + 128) >> 8;
        int32_t db_c = (454 * cb + 128) >> 8;
        spk_opt_decode_px_u8((int32_t)y_row0[0], dr_c, dg_c, db_c, plan, dec_u8, wa[2]);
        spk_opt_decode_px_u8((int32_t)y_row0[1], dr_c, dg_c, db_c, plan, dec_u8, wa[3]);
        spk_opt_decode_px_u8((int32_t)y_row1[0], dr_c, dg_c, db_c, plan, dec_u8, wb[2]);
        spk_opt_decode_px_u8((int32_t)y_row1[1], dr_c, dg_c, db_c, plan, dec_u8, wb[3]);
        for (uint32_t c = 0u; c < 3u; ++c) {
            wa[1][c] = wa[2][c]; wa[0][c] = wa[3][c];
            wb[1][c] = wb[2][c]; wb[0][c] = wb[3][c];
        }
    }

    for (uint32_t x = 0u; x < w_even; x += 2u) {
        if (x + 2u < w_even) {
            int32_t cb = (int32_t)c_row[x + 2u];
            int32_t cr = (int32_t)c_row[x + 3u];
            int32_t dr_c = (359 * cr + 128) >> 8;
            int32_t dg_c = (88 * cb + 183 * cr + 128) >> 8;
            int32_t db_c = (454 * cb + 128) >> 8;
            spk_opt_decode_px_u8((int32_t)y_row0[x + 2u], dr_c, dg_c, db_c, plan, dec_u8, wa[4]);
            spk_opt_decode_px_u8((int32_t)y_row0[x + 3u], dr_c, dg_c, db_c, plan, dec_u8, wa[5]);
            spk_opt_decode_px_u8((int32_t)y_row1[x + 2u], dr_c, dg_c, db_c, plan, dec_u8, wb[4]);
            spk_opt_decode_px_u8((int32_t)y_row1[x + 3u], dr_c, dg_c, db_c, plan, dec_u8, wb[5]);
        } else {
            for (uint32_t c = 0u; c < 3u; ++c) {
                wa[4][c] = wa[3][c]; wa[5][c] = wa[2][c];
                wb[4][c] = wb[3][c]; wb[5][c] = wb[2][c];
            }
        }

        float ara = 0.0f, aga = 0.0f, aba = 0.0f;
        float arb = 0.0f, agb = 0.0f, abb = 0.0f;
        if (do_lr) {
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx, acc_r, acc_g, acc_b, &ara, &aga, &aba);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx, acc_r, acc_g, acc_b, &arb, &agb, &abb);
        }
        fx += dx * 2.0f;

        float r_sum = 0.0f, g_sum = 0.0f, b_sum = 0.0f;
        spk_opt_eval_hf_pair_u8(plan, enc_srgb_sqrt, wa, ara, aga, aba,
                                &y_row0[x], &y_row0[x + 1u], &r_sum, &g_sum, &b_sum);
        spk_opt_eval_hf_pair_u8(plan, enc_srgb_sqrt, wb, arb, agb, abb,
                                &y_row1[x], &y_row1[x + 1u], &r_sum, &g_sum, &b_sum);

        float rm = 0.25f * r_sum;
        float gm = 0.25f * g_sum;
        float bm = 0.25f * b_sum;
        float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
        float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
        c_row[x]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
        c_row[x + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));

        for (uint32_t c = 0u; c < 3u; ++c) {
            wa[0][c] = wa[2][c]; wa[1][c] = wa[3][c]; wa[2][c] = wa[4][c]; wa[3][c] = wa[5][c];
            wb[0][c] = wb[2][c]; wb[1][c] = wb[3][c]; wb[2][c] = wb[4][c]; wb[3][c] = wb[5][c];
        }
    }
}
#endif /* !__ARM_NEON */

#ifdef __ARM_NEON
static SPK_NOINLINE void spk_opt_apply_rowpair_nv12_hf_neon(uint8_t *y_row0, uint8_t *y_row1, int8_t *c_row,
                                                            uint32_t w_even, uint32_t phys_row0, uint32_t phys_row1,
                                                            uint32_t phys_h, SpkOptScratch *sc) {
    const SpkOptPlan *plan = sc->plan;
    const float *acc_r = sc->acc_r, *acc_g = sc->acc_g, *acc_b = sc->acc_b;
    const float *dec_u8 = sc->dec_u8, *enc_srgb_sqrt = sc->enc_srgb;
    uint32_t ow = plan->opt_w;
    uint32_t oh = plan->opt_h;
    int do_lr = (plan->lr_active && acc_r && acc_g && acc_b) ? 1 : 0;

    uint32_t r0a = 0u, r1a = 0u, r0b = 0u, r1b = 0u;
    float wy0a = 1.0f, wy1a = 0.0f, wy0b = 1.0f, wy1b = 0.0f;
    if (do_lr) {
        spk_opt_calc_y_coord(phys_row0, phys_h, ow, oh, &r0a, &r1a, &wy0a, &wy1a);
        spk_opt_calc_y_coord(phys_row1, phys_h, ow, oh, &r0b, &r1b, &wy0b, &wy1b);
    }

    float dx = (w_even > 1u) ? ((float)ow / (float)w_even) : 0.0f;
    float fx = dx - 0.5f;
    uint32_t w4 = w_even & ~3u;

    spk_opt_decode4_u8_neon_buf(y_row0, c_row, plan, dec_u8, sc->cur_a);
    spk_opt_decode4_u8_neon_buf(y_row1, c_row, plan, dec_u8, sc->cur_b);
    for (uint32_t c = 0u; c < 3u; ++c) {
        sc->prev_a[c][0] = sc->cur_a[c][0]; sc->prev_a[c][1] = sc->cur_a[c][1];
        sc->prev_a[c][2] = sc->cur_a[c][1]; sc->prev_a[c][3] = sc->cur_a[c][0];
        sc->prev_b[c][0] = sc->cur_b[c][0]; sc->prev_b[c][1] = sc->cur_b[c][1];
        sc->prev_b[c][2] = sc->cur_b[c][1]; sc->prev_b[c][3] = sc->cur_b[c][0];
    }

    for (uint32_t x = 0u; x < w4; x += 4u) {
        if (x + 4u < w4) {
            spk_opt_decode4_u8_neon_buf(y_row0 + x + 4u, c_row + x + 4u, plan, dec_u8, sc->nxt_a);
            spk_opt_decode4_u8_neon_buf(y_row1 + x + 4u, c_row + x + 4u, plan, dec_u8, sc->nxt_b);
        } else if (x + 4u < w_even) {
            int32_t cb = (int32_t)c_row[w4], cr = (int32_t)c_row[w4 + 1u];
            int32_t dr_c = (359 * cr + 128) >> 8, dg_c = (88 * cb + 183 * cr + 128) >> 8, db_c = (454 * cb + 128) >> 8;
            spk_opt_decode_px_u8((int32_t)y_row0[w4],      dr_c, dg_c, db_c, plan, dec_u8, sc->wa[0]);
            spk_opt_decode_px_u8((int32_t)y_row0[w4 + 1u], dr_c, dg_c, db_c, plan, dec_u8, sc->wa[1]);
            spk_opt_decode_px_u8((int32_t)y_row1[w4],      dr_c, dg_c, db_c, plan, dec_u8, sc->wb[0]);
            spk_opt_decode_px_u8((int32_t)y_row1[w4 + 1u], dr_c, dg_c, db_c, plan, dec_u8, sc->wb[1]);
            for (uint32_t c = 0u; c < 3u; ++c) {
                sc->nxt_a[c][0] = sc->wa[0][c]; sc->nxt_a[c][1] = sc->wa[1][c];
                sc->nxt_a[c][2] = sc->wa[1][c]; sc->nxt_a[c][3] = sc->wa[0][c];
                sc->nxt_b[c][0] = sc->wb[0][c]; sc->nxt_b[c][1] = sc->wb[1][c];
                sc->nxt_b[c][2] = sc->wb[1][c]; sc->nxt_b[c][3] = sc->wb[0][c];
            }
        } else {
            for (uint32_t c = 0u; c < 3u; ++c) {
                sc->nxt_a[c][0] = sc->cur_a[c][3]; sc->nxt_a[c][1] = sc->cur_a[c][2];
                sc->nxt_a[c][2] = sc->cur_a[c][2]; sc->nxt_a[c][3] = sc->cur_a[c][3];
                sc->nxt_b[c][0] = sc->cur_b[c][3]; sc->nxt_b[c][1] = sc->cur_b[c][2];
                sc->nxt_b[c][2] = sc->cur_b[c][2]; sc->nxt_b[c][3] = sc->cur_b[c][3];
            }
        }

        if (do_lr) {
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][0], &sc->ap_a[1][0], &sc->ap_a[2][0]);
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx + dx * 2.0f, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][1], &sc->ap_a[1][1], &sc->ap_a[2][1]);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx, acc_r, acc_g, acc_b,
                               &sc->ap_b[0][0], &sc->ap_b[1][0], &sc->ap_b[2][0]);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx + dx * 2.0f, acc_r, acc_g, acc_b,
                               &sc->ap_b[0][1], &sc->ap_b[1][1], &sc->ap_b[2][1]);
        }
        fx += dx * 4.0f;

        spk_opt_hf5_encode4_neon(sc->prev_a, sc->cur_a, sc->nxt_a, sc->ap_a, do_lr, sc, y_row0 + x, sc->pra);
        spk_opt_hf5_encode4_neon(sc->prev_b, sc->cur_b, sc->nxt_b, sc->ap_b, do_lr, sc, y_row1 + x, sc->prb);
        spk_opt_write_chroma2_neon(c_row + x,
                                   vmul_n_f32(vadd_f32(vld1_f32(sc->pra[0]), vld1_f32(sc->prb[0])), 0.5f),
                                   vmul_n_f32(vadd_f32(vld1_f32(sc->pra[1]), vld1_f32(sc->prb[1])), 0.5f),
                                   vmul_n_f32(vadd_f32(vld1_f32(sc->pra[2]), vld1_f32(sc->prb[2])), 0.5f));

        for (uint32_t c = 0u; c < 3u; ++c) {
            vst1q_f32(sc->prev_a[c], vld1q_f32(sc->cur_a[c])); vst1q_f32(sc->cur_a[c], vld1q_f32(sc->nxt_a[c]));
            vst1q_f32(sc->prev_b[c], vld1q_f32(sc->cur_b[c])); vst1q_f32(sc->cur_b[c], vld1q_f32(sc->nxt_b[c]));
        }
    }

    if (w_even > w4) {
        float ara = 0.0f, aga = 0.0f, aba = 0.0f, arb = 0.0f, agb = 0.0f, abb = 0.0f;
        if (do_lr) {
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx, acc_r, acc_g, acc_b, &ara, &aga, &aba);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx, acc_r, acc_g, acc_b, &arb, &agb, &abb);
        }
        for (uint32_t c = 0u; c < 3u; ++c) {
            sc->wa[0][c] = sc->prev_a[c][2]; sc->wa[1][c] = sc->prev_a[c][3]; sc->wa[2][c] = sc->cur_a[c][0];
            sc->wa[3][c] = sc->cur_a[c][1];  sc->wa[4][c] = sc->cur_a[c][2];  sc->wa[5][c] = sc->cur_a[c][3];
            sc->wb[0][c] = sc->prev_b[c][2]; sc->wb[1][c] = sc->prev_b[c][3]; sc->wb[2][c] = sc->cur_b[c][0];
            sc->wb[3][c] = sc->cur_b[c][1];  sc->wb[4][c] = sc->cur_b[c][2];  sc->wb[5][c] = sc->cur_b[c][3];
        }
        float r_sum = 0.0f, g_sum = 0.0f, b_sum = 0.0f;
        spk_opt_eval_hf_pair_u8(plan, enc_srgb_sqrt, sc->wa, ara, aga, aba, &y_row0[w4], &y_row0[w4 + 1u], &r_sum, &g_sum, &b_sum);
        spk_opt_eval_hf_pair_u8(plan, enc_srgb_sqrt, sc->wb, arb, agb, abb, &y_row1[w4], &y_row1[w4 + 1u], &r_sum, &g_sum, &b_sum);
        float rm = 0.25f * r_sum, gm = 0.25f * g_sum, bm = 0.25f * b_sum;
        float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
        float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
        c_row[w4]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
        c_row[w4 + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));
    }
}

static SPK_NOINLINE void spk_opt_apply_rowpair_nv12_direct_neon(uint8_t *y_row0, uint8_t *y_row1, int8_t *c_row,
                                                                uint32_t w_even, uint32_t phys_row0, uint32_t phys_row1,
                                                                uint32_t phys_h, SpkOptScratch *sc) {
    const SpkOptPlan *plan = sc->plan;
    const float *acc_r = sc->acc_r, *acc_g = sc->acc_g, *acc_b = sc->acc_b;
    const float *dec_u8 = sc->dec_u8, *enc_srgb_sqrt = sc->enc_srgb;
    uint32_t ow = plan->opt_w;
    uint32_t oh = plan->opt_h;
    int do_lr = (plan->lr_active && acc_r && acc_g && acc_b) ? 1 : 0;

    uint32_t r0a = 0u, r1a = 0u, r0b = 0u, r1b = 0u;
    float wy0a = 1.0f, wy1a = 0.0f, wy0b = 1.0f, wy1b = 0.0f;
    if (do_lr) {
        spk_opt_calc_y_coord(phys_row0, phys_h, ow, oh, &r0a, &r1a, &wy0a, &wy1a);
        spk_opt_calc_y_coord(phys_row1, phys_h, ow, oh, &r0b, &r1b, &wy0b, &wy1b);
    }

    float dx = (w_even > 1u) ? ((float)ow / (float)w_even) : 0.0f;
    float fx = dx - 0.5f;
    float c0r = plan->direct_m[0] + plan->hf_k[0][0];
    float c0g = plan->direct_m[1] + plan->hf_k[1][0];
    float c0b = plan->direct_m[2] + plan->hf_k[2][0];
    uint32_t w4 = w_even & ~3u;

    for (uint32_t x = 0u; x < w4; x += 4u) {
        if (do_lr) {
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][0], &sc->ap_a[1][0], &sc->ap_a[2][0]);
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx + dx * 2.0f, acc_r, acc_g, acc_b,
                               &sc->ap_a[0][1], &sc->ap_a[1][1], &sc->ap_a[2][1]);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx, acc_r, acc_g, acc_b,
                               &sc->ap_b[0][0], &sc->ap_b[1][0], &sc->ap_b[2][0]);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx + dx * 2.0f, acc_r, acc_g, acc_b,
                               &sc->ap_b[0][1], &sc->ap_b[1][1], &sc->ap_b[2][1]);
        }
        fx += dx * 4.0f;

        spk_opt_decode4_u8_neon_buf(y_row0 + x, c_row + x, plan, dec_u8, sc->cur_a);
        spk_opt_decode4_u8_neon_buf(y_row1 + x, c_row + x, plan, dec_u8, sc->cur_b);

        float32x4_t ara = do_lr ? vcombine_f32(vdup_n_f32(sc->ap_a[0][0]), vdup_n_f32(sc->ap_a[0][1])) : vdupq_n_f32(0.0f);
        float32x4_t aga = do_lr ? vcombine_f32(vdup_n_f32(sc->ap_a[1][0]), vdup_n_f32(sc->ap_a[1][1])) : vdupq_n_f32(0.0f);
        float32x4_t aba = do_lr ? vcombine_f32(vdup_n_f32(sc->ap_a[2][0]), vdup_n_f32(sc->ap_a[2][1])) : vdupq_n_f32(0.0f);
        vst1q_f32(sc->cur_a[0], vmlaq_n_f32(ara, vld1q_f32(sc->cur_a[0]), c0r));
        vst1q_f32(sc->cur_a[1], vmlaq_n_f32(aga, vld1q_f32(sc->cur_a[1]), c0g));
        vst1q_f32(sc->cur_a[2], vmlaq_n_f32(aba, vld1q_f32(sc->cur_a[2]), c0b));
        spk_opt_encode4_u8_neon_buf(sc->cur_a, plan, enc_srgb_sqrt, y_row0 + x, sc->pra);

        float32x4_t arb = do_lr ? vcombine_f32(vdup_n_f32(sc->ap_b[0][0]), vdup_n_f32(sc->ap_b[0][1])) : vdupq_n_f32(0.0f);
        float32x4_t agb = do_lr ? vcombine_f32(vdup_n_f32(sc->ap_b[1][0]), vdup_n_f32(sc->ap_b[1][1])) : vdupq_n_f32(0.0f);
        float32x4_t abb = do_lr ? vcombine_f32(vdup_n_f32(sc->ap_b[2][0]), vdup_n_f32(sc->ap_b[2][1])) : vdupq_n_f32(0.0f);
        vst1q_f32(sc->cur_b[0], vmlaq_n_f32(arb, vld1q_f32(sc->cur_b[0]), c0r));
        vst1q_f32(sc->cur_b[1], vmlaq_n_f32(agb, vld1q_f32(sc->cur_b[1]), c0g));
        vst1q_f32(sc->cur_b[2], vmlaq_n_f32(abb, vld1q_f32(sc->cur_b[2]), c0b));
        spk_opt_encode4_u8_neon_buf(sc->cur_b, plan, enc_srgb_sqrt, y_row1 + x, sc->prb);

        spk_opt_write_chroma2_neon(c_row + x,
                                   vmul_n_f32(vadd_f32(vld1_f32(sc->pra[0]), vld1_f32(sc->prb[0])), 0.5f),
                                   vmul_n_f32(vadd_f32(vld1_f32(sc->pra[1]), vld1_f32(sc->prb[1])), 0.5f),
                                   vmul_n_f32(vadd_f32(vld1_f32(sc->pra[2]), vld1_f32(sc->prb[2])), 0.5f));
    }

    for (uint32_t x = w4; x < w_even; x += 2u) {
        float ara = 0.0f, aga = 0.0f, aba = 0.0f, arb = 0.0f, agb = 0.0f, abb = 0.0f;
        if (do_lr) {
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx, acc_r, acc_g, acc_b, &ara, &aga, &aba);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx, acc_r, acc_g, acc_b, &arb, &agb, &abb);
        }
        fx += dx * 2.0f;
        int32_t cb = (int32_t)c_row[x], cr = (int32_t)c_row[x + 1u];
        int32_t dr_c = (359 * cr + 128) >> 8, dg_c = (88 * cb + 183 * cr + 128) >> 8, db_c = (454 * cb + 128) >> 8;
        float r_sum = 0.0f, g_sum = 0.0f, b_sum = 0.0f;
        uint8_t *ys[4] = { &y_row0[x], &y_row0[x + 1u], &y_row1[x], &y_row1[x + 1u] };
        for (uint32_t k = 0u; k < 4u; ++k) {
            float ro, go, bo;
            spk_opt_decode_px_u8((int32_t)(*ys[k]), dr_c, dg_c, db_c, plan, dec_u8, sc->wa[0]);
            float ar = (k < 2u) ? ara : arb, ag = (k < 2u) ? aga : agb, ab = (k < 2u) ? aba : abb;
            spk_opt_encode_px_u8(c0r * sc->wa[0][0] + ar, c0g * sc->wa[0][1] + ag, c0b * sc->wa[0][2] + ab, plan, enc_srgb_sqrt, &ro, &go, &bo);
            *ys[k] = spk_clamp_u8_i32((int32_t)(0.299f * ro + 0.587f * go + 0.114f * bo + 0.5f));
            r_sum += ro; g_sum += go; b_sum += bo;
        }
        float rm = 0.25f * r_sum, gm = 0.25f * g_sum, bm = 0.25f * b_sum;
        float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
        float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
        c_row[x]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
        c_row[x + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));
    }
}
#endif /* __ARM_NEON */

/* Fused NV12 (4:2:0) Pre-LUT Optical Injection for a shared-chroma row pair (y_row0, y_row1, c_row).
 * Reads unmodified c_row for BOTH rows, computes exact opted RGB for both rows, writes both Y rows,
 * AND writes updated c_row from the 2x2 average of opted RGB! */
static void spk_opt_apply_rowpair_nv12(uint8_t *y_row0, uint8_t *y_row1, int8_t *c_row,
                                       uint32_t w, uint32_t phys_row0, uint32_t phys_row1,
                                       uint32_t phys_h,
                                       const SpkOptPlan *plan,
                                       const float *acc_r, const float *acc_g, const float *acc_b,
                                       const float dec_u8[256], const float enc_srgb_sqrt[513],
                                       SpkOptScratch *sc) {
    uint32_t w_even = w & ~1u;
    if (w_even < 2u) return;

#ifdef __ARM_NEON
    if (!sc) return;
    sc->plan = plan; sc->acc_r = acc_r; sc->acc_g = acc_g; sc->acc_b = acc_b;
    sc->dec_u8 = dec_u8; sc->enc_srgb = enc_srgb_sqrt;
    if (plan->hf_active) {
        if (w_even >= 4u)
            spk_opt_apply_rowpair_nv12_hf_neon(y_row0, y_row1, c_row, w_even,
                                               phys_row0, phys_row1, phys_h, sc);
    } else {
        spk_opt_apply_rowpair_nv12_direct_neon(y_row0, y_row1, c_row, w_even,
                                               phys_row0, phys_row1, phys_h, sc);
    }
    return;
#else
    (void)sc;
    if (plan->hf_active) {
        spk_opt_apply_rowpair_nv12_hf(y_row0, y_row1, c_row, w_even,
                                      phys_row0, phys_row1, phys_h,
                                      plan, acc_r, acc_g, acc_b, dec_u8, enc_srgb_sqrt);
        return;
    }

    uint32_t ow = plan->opt_w;
    uint32_t oh = plan->opt_h;
    int do_lr = (plan->lr_active && acc_r && acc_g && acc_b) ? 1 : 0;

    uint32_t r0a = 0u, r1a = 0u, r0b = 0u, r1b = 0u;
    float wy0a = 1.0f, wy1a = 0.0f, wy0b = 1.0f, wy1b = 0.0f;
    if (do_lr) {
        spk_opt_calc_y_coord(phys_row0, phys_h, ow, oh, &r0a, &r1a, &wy0a, &wy1a);
        spk_opt_calc_y_coord(phys_row1, phys_h, ow, oh, &r0b, &r1b, &wy0b, &wy1b);
    }

    float dx = (w > 1u) ? ((float)ow / (float)w) : 0.0f;
    float fx = dx - 0.5f;

    float c0r = plan->direct_m[0] + plan->hf_k[0][0];
    float c0g = plan->direct_m[1] + plan->hf_k[1][0];
    float c0b = plan->direct_m[2] + plan->hf_k[2][0];

    for (uint32_t x = 0u; x < w_even; x += 2u) {
        float ara = 0.0f, aga = 0.0f, aba = 0.0f;
        float arb = 0.0f, agb = 0.0f, abb = 0.0f;
        if (do_lr) {
            spk_opt_sample_acc(ow, r0a, r1a, wy0a, wy1a, fx, acc_r, acc_g, acc_b, &ara, &aga, &aba);
            spk_opt_sample_acc(ow, r0b, r1b, wy0b, wy1b, fx, acc_r, acc_g, acc_b, &arb, &agb, &abb);
        }
        fx += dx * 2.0f;

        int32_t cb = (int32_t)c_row[x];
        int32_t cr = (int32_t)c_row[x + 1u];
        int32_t dr_c = (359 * cr + 128) >> 8;
        int32_t dg_c = (88 * cb + 183 * cr + 128) >> 8;
        int32_t db_c = (454 * cb + 128) >> 8;

        float r_sum = 0.0f, g_sum = 0.0f, b_sum = 0.0f;
        uint8_t *ys[4] = { &y_row0[x], &y_row0[x + 1u], &y_row1[x], &y_row1[x + 1u] };
        for (uint32_t k = 0u; k < 4u; ++k) {
            float e[3], ro, go, bo;
            spk_opt_decode_px_u8((int32_t)(*ys[k]), dr_c, dg_c, db_c, plan, dec_u8, e);
            float ar = (k < 2u) ? ara : arb;
            float ag = (k < 2u) ? aga : agb;
            float ab = (k < 2u) ? aba : abb;
            spk_opt_encode_px_u8(c0r * e[0] + ar, c0g * e[1] + ag, c0b * e[2] + ab,
                                 plan, enc_srgb_sqrt, &ro, &go, &bo);
            *ys[k] = spk_clamp_u8_i32((int32_t)(0.299f * ro + 0.587f * go + 0.114f * bo + 0.5f));
            r_sum += ro; g_sum += go; b_sum += bo;
        }

        float rm = 0.25f * r_sum;
        float gm = 0.25f * g_sum;
        float bm = 0.25f * b_sum;
        float cbf = -0.168736f * rm - 0.331264f * gm + 0.5f * bm;
        float crf =  0.5f * rm - 0.418688f * gm - 0.081312f * bm;
        c_row[x]      = spk_clamp_s8_i32((int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f)));
        c_row[x + 1u] = spk_clamp_s8_i32((int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f)));
    }
#endif /* !__ARM_NEON */
}

/* ============================================================================
 * Post-LUT Physical Film Grain & Symmetric Scanner USM (Stateless, Zero Seams)
 * ============================================================================ */

/* Fast deterministic coordinate hash (Murmur3/xxHash-style integer avalanche, zero state) */
static inline uint32_t spk_hash_u32(uint32_t seed, uint32_t x, uint32_t y) {
    uint32_t h = seed ^ (x * 0x9E3779B1u) ^ (y * 0x85EBCA77u);
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}

/* Deterministic zero-mean triangular noise in [-127 .. +127] (std_dev = 52.254) */
static inline int32_t spk_hash_tri(uint32_t seed, uint32_t x, uint32_t y) {
    uint32_t h = spk_hash_u32(seed, x, y);
    return (int32_t)((h & 0x7Fu) + ((h >> 8) & 0x7Fu)) - 127;
}

/* 3-tap vertical [1, 2, 1] column sum at (x, y) for O(1) sliding 3x3 dye-cloud blur */
static inline int32_t spk_hash_col3(uint32_t seed, uint32_t x, uint32_t y) {
    return spk_hash_tri(seed, x, y - 1u)
         + 2 * spk_hash_tri(seed, x, y)
         + spk_hash_tri(seed, x, y + 1u);
}

/* Fallback luma-dependent silver-halide grain envelope (Q8 in 0..256) */
static inline int32_t spk_grain_env_q8(uint32_t y) {
    uint32_t t = (y * (268u - y)) >> 6;
    return (t > 256u) ? 256 : (int32_t)t;
}

#ifdef __ARM_NEON
/* 4-lane NEON deterministic triangular noise in [-127..+127] (100% bit-exact with spk_hash_tri) */
static inline int32x4_t spk_hash_tri4_neon(uint32x4_t base, uint32x4_t vx_mul) {
    uint32x4_t h = veorq_u32(base, vx_mul);
    h = veorq_u32(h, vshrq_n_u32(h, 16));
    h = vmulq_u32(h, vdupq_n_u32(0x7FEB352Du));
    h = veorq_u32(h, vshrq_n_u32(h, 15));
    h = vmulq_u32(h, vdupq_n_u32(0x846CA68Bu));
    h = veorq_u32(h, vshrq_n_u32(h, 16));
    uint32x4_t lo = vandq_u32(h, vdupq_n_u32(0x7Fu));
    uint32x4_t hi = vandq_u32(vshrq_n_u32(h, 8), vdupq_n_u32(0x7Fu));
    return vsubq_s32(vreinterpretq_s32_u32(vaddq_u32(lo, hi)), vdupq_n_s32(127));
}

/* Fill one ring row buf[0..n+1] with hash_tri(seed, x-1, ry) using 8-px NEON hashing */
static SPK_HOT_NOINLINE void spk_grain_fill_row_neon(int8_t *buf, uint32_t seed, uint32_t n, uint32_t ry) {
    buf[0] = (int8_t)spk_hash_tri(seed, 0xFFFFFFFFu, ry);
    uint32x4_t base = vdupq_n_u32(seed ^ (ry * 0x85EBCA77u));
    const uint32_t init_x[4] = { 0u, 0x9E3779B1u, 0x9E3779B1u * 2u, 0x9E3779B1u * 3u };
    uint32x4_t vx0  = vld1q_u32(init_x);
    uint32x4_t step4 = vdupq_n_u32(0x9E3779B1u * 4u);
    uint32_t x = 0u;
    for (; x + 8u <= n; x += 8u) {
        int32x4_t t0 = spk_hash_tri4_neon(base, vx0);
        uint32x4_t vx1 = vaddq_u32(vx0, step4);
        int32x4_t t1 = spk_hash_tri4_neon(base, vx1);
        vx0 = vaddq_u32(vx1, step4);
        int8x8_t packed = vmovn_s16(vcombine_s16(vmovn_s32(t0), vmovn_s32(t1)));
        vst1_s8(buf + 1u + x, packed);
    }
    for (; x < n; ++x)
        buf[1u + x] = (int8_t)spk_hash_tri(seed, x, ry);
    buf[1u + n] = (int8_t)spk_hash_tri(seed, n, ry);
}

/* Ensure rows {ry-1, ry, ry+1} are cached in ring's Y slots and return pointers */
static inline void spk_grain_ring_get_y(SpkGrainRing *ring, uint32_t seed_y,
                                        uint32_t w, uint32_t ry,
                                        const int8_t **r_m1, const int8_t **r_0, const int8_t **r_p1) {
    if (ring->y_seed != seed_y || ring->y_w < w) {
        ring->y_valid[0] = ring->y_valid[1] = ring->y_valid[2] = 0u;
        ring->y_seed = seed_y;
        ring->y_w = w;
    }
    uint32_t ys[3] = { ry - 1u, ry, ry + 1u };
    const int8_t *ptrs[3];
    for (uint32_t k = 0u; k < 3u; ++k) {
        uint32_t yk = ys[k];
        uint32_t slot = (yk + 1u) % 3u;
        if (!ring->y_valid[slot] || ring->y_row_id[slot] != yk) {
            spk_grain_fill_row_neon(ring->y_buf[slot], seed_y, w, yk);
            ring->y_row_id[slot] = yk;
            ring->y_valid[slot]  = 1u;
        }
        ptrs[k] = ring->y_buf[slot];
    }
    *r_m1 = ptrs[0]; *r_0 = ptrs[1]; *r_p1 = ptrs[2];
}

/* Ensure rows {cy-1, cy, cy+1} are cached in ring's Cb/Cr slots and return pointers */
static inline void spk_grain_ring_get_c(SpkGrainRing *ring, uint32_t seed_base,
                                        uint32_t seed_cb, uint32_t seed_cr,
                                        uint32_t n_pairs, uint32_t cy,
                                        const int8_t **cb_m1, const int8_t **cb_0, const int8_t **cb_p1,
                                        const int8_t **cr_m1, const int8_t **cr_0, const int8_t **cr_p1) {
    if (ring->c_seed != seed_base || ring->c_w < n_pairs) {
        ring->c_valid[0] = ring->c_valid[1] = ring->c_valid[2] = 0u;
        ring->c_seed = seed_base;
        ring->c_w = n_pairs;
    }
    uint32_t ys[3] = { cy - 1u, cy, cy + 1u };
    const int8_t *pcb[3], *pcr[3];
    for (uint32_t k = 0u; k < 3u; ++k) {
        uint32_t yk = ys[k];
        uint32_t slot = (yk + 1u) % 3u;
        if (!ring->c_valid[slot] || ring->c_row_id[slot] != yk) {
            spk_grain_fill_row_neon(ring->cb_buf[slot], seed_cb, n_pairs, yk);
            spk_grain_fill_row_neon(ring->cr_buf[slot], seed_cr, n_pairs, yk);
            ring->c_row_id[slot] = yk;
            ring->c_valid[slot]  = 1u;
        }
        pcb[k] = ring->cb_buf[slot];
        pcr[k] = ring->cr_buf[slot];
    }
    *cb_m1 = pcb[0]; *cb_0 = pcb[1]; *cb_p1 = pcb[2];
    *cr_m1 = pcr[0]; *cr_0 = pcr[1]; *cr_p1 = pcr[2];
}

/* 16-pixel NEON 5-tap horizontal Gaussian [1, 4, 6, 4, 1]/16 USM (100% bit-exact with scalar!) */
static SPK_HOT_NOINLINE void spk_usm_5tap_u8_neon(uint8_t *y_row, uint32_t w, int32_t usm_q8) {
    uint32_t w16 = w & ~15u;
    int16_t k_q8 = (int16_t)usm_q8;
    const uint16x8_t v8 = vdupq_n_u16(8u);
    const int32x4_t v128 = vdupq_n_s32(128);

    uint8_t tail_m2 = 0u, tail_m1 = 0u;
    if (w16 < w) {
        tail_m2 = y_row[w16 - 2u];
        tail_m1 = y_row[w16 - 1u];
    }

    uint8x16_t cur = vld1q_u8(y_row);
    uint8x16_t prev = vdupq_n_u8(0u);
    prev = vsetq_lane_u8(y_row[1], prev, 14);
    prev = vsetq_lane_u8(y_row[0], prev, 15);

    for (uint32_t x = 0u; x < w16; x += 16u) {
        uint8x16_t nxt;
        if (x + 32u <= w) {
            nxt = vld1q_u8(y_row + x + 16u);
        } else {
            uint8_t n0 = (x + 16u < w) ? y_row[x + 16u] : y_row[w - 1u];
            uint8_t n1 = (x + 17u < w) ? y_row[x + 17u]
                                       : ((x + 16u < w) ? y_row[w - 1u] : y_row[w - 2u]);
            nxt = vdupq_n_u8(0u);
            nxt = vsetq_lane_u8(n0, nxt, 0);
            nxt = vsetq_lane_u8(n1, nxt, 1);
        }

        uint8x16_t vm2 = vextq_u8(prev, cur, 14);
        uint8x16_t vm1 = vextq_u8(prev, cur, 15);
        uint8x16_t vp1 = vextq_u8(cur, nxt, 1);
        uint8x16_t vp2 = vextq_u8(cur, nxt, 2);

        /* Low 8 pixels */
        uint16x8_t s0_l = vmovl_u8(vget_low_u8(cur));
        uint16x8_t s1_l = vaddl_u8(vget_low_u8(vm1), vget_low_u8(vp1));
        uint16x8_t s2_l = vaddl_u8(vget_low_u8(vm2), vget_low_u8(vp2));
        uint16x8_t bl_l = vshrq_n_u16(vaddq_u16(vaddq_u16(s2_l, vshlq_n_u16(s1_l, 2)),
                                                vmlaq_n_u16(v8, s0_l, 6u)), 4);
        int16x8_t  hp_l = vsubq_s16(vreinterpretq_s16_u16(s0_l), vreinterpretq_s16_u16(bl_l));
        int16x4_t  d_ll = vshrn_n_s32(vaddq_s32(vmull_n_s16(vget_low_s16(hp_l), k_q8), v128), 8);
        int16x4_t  d_lh = vshrn_n_s32(vaddq_s32(vmull_n_s16(vget_high_s16(hp_l), k_q8), v128), 8);
        uint8x8_t  ou_l = vqmovun_s16(vaddq_s16(vreinterpretq_s16_u16(s0_l), vcombine_s16(d_ll, d_lh)));

        /* High 8 pixels */
        uint16x8_t s0_h = vmovl_u8(vget_high_u8(cur));
        uint16x8_t s1_h = vaddl_u8(vget_high_u8(vm1), vget_high_u8(vp1));
        uint16x8_t s2_h = vaddl_u8(vget_high_u8(vm2), vget_high_u8(vp2));
        uint16x8_t bl_h = vshrq_n_u16(vaddq_u16(vaddq_u16(s2_h, vshlq_n_u16(s1_h, 2)),
                                                vmlaq_n_u16(v8, s0_h, 6u)), 4);
        int16x8_t  hp_h = vsubq_s16(vreinterpretq_s16_u16(s0_h), vreinterpretq_s16_u16(bl_h));
        int16x4_t  d_hl = vshrn_n_s32(vaddq_s32(vmull_n_s16(vget_low_s16(hp_h), k_q8), v128), 8);
        int16x4_t  d_hh = vshrn_n_s32(vaddq_s32(vmull_n_s16(vget_high_s16(hp_h), k_q8), v128), 8);
        uint8x8_t  ou_h = vqmovun_s16(vaddq_s16(vreinterpretq_s16_u16(s0_h), vcombine_s16(d_hl, d_hh)));

        vst1q_u8(y_row + x, vcombine_u8(ou_l, ou_h));
        prev = cur;
        cur  = nxt;
    }

    if (w16 < w) {
        int32_t ym2 = (int32_t)tail_m2;
        int32_t ym1 = (int32_t)tail_m1;
        int32_t y0  = (int32_t)y_row[w16];
        int32_t yp1 = (w16 + 1u < w) ? (int32_t)y_row[w16 + 1u] : y0;
        for (uint32_t x = w16; x < w; ++x) {
            int32_t yp2;
            if (x + 2u < w)      yp2 = (int32_t)y_row[x + 2u];
            else if (x + 1u < w) yp2 = yp1;
            else { yp1 = y0; yp2 = ym1; }
            int32_t blur = (ym2 + 4 * ym1 + 6 * y0 + 4 * yp1 + yp2 + 8) >> 4;
            int32_t out  = y0 + (((y0 - blur) * usm_q8 + 128) >> 8);
            y_row[x]     = spk_clamp_u8_i32(out);
            ym2 = ym1; ym1 = y0; y0 = yp1; yp1 = yp2;
        }
    }
}

/* 8-pixel NEON 3x3 dye-cloud grain on Y row from 3 ring rows (100% bit-exact!) */
static SPK_HOT_NOINLINE void spk_grain_y_3x3_neon(uint8_t *y_row, uint32_t w,
                                              const int8_t *r_m1, const int8_t *r_0, const int8_t *r_p1,
                                              const uint8_t *grain_y_sig, int32_t scale_k) {
    const int32x4_t vhalf = vdupq_n_s32(524288);
    const int32x4_t vsk   = vdupq_n_s32(scale_k);
    uint32_t w8 = w & ~7u;
    uint32_t x = 0u;
    for (; x < w8; x += 8u) {
        /* Compute vertical [1, 2, 1] columns for 10 positions [x .. x+9] */
        int16x8_t cm1 = vaddq_s16(vaddl_s8(vld1_s8(r_m1 + x),      vld1_s8(r_p1 + x)),
                                  vshll_n_s8(vld1_s8(r_0 + x), 1));
        int16x8_t c0  = vaddq_s16(vaddl_s8(vld1_s8(r_m1 + x + 1u), vld1_s8(r_p1 + x + 1u)),
                                  vshll_n_s8(vld1_s8(r_0 + x + 1u), 1));
        int16x8_t cp1 = vaddq_s16(vaddl_s8(vld1_s8(r_m1 + x + 2u), vld1_s8(r_p1 + x + 2u)),
                                  vshll_n_s8(vld1_s8(r_0 + x + 2u), 1));
        int16x8_t g   = vaddq_s16(vaddq_s16(cm1, cp1), vshlq_n_s16(c0, 1));

        uint8x8_t yv = vld1_u8(y_row + x);
        int16_t sig[8];
        if (grain_y_sig) {
            for (uint32_t k = 0u; k < 8u; ++k) sig[k] = (int16_t)grain_y_sig[y_row[x + k]];
        } else {
            for (uint32_t k = 0u; k < 8u; ++k) sig[k] = (int16_t)((spk_grain_env_q8(y_row[x + k]) * 100) >> 8);
        }
        int16x8_t vsig = vld1q_s16(sig);
        int32x4_t p_lo = vmulq_s32(vmull_s16(vget_low_s16(g),  vget_low_s16(vsig)),  vsk);
        int32x4_t p_hi = vmulq_s32(vmull_s16(vget_high_s16(g), vget_high_s16(vsig)), vsk);
        int16x4_t d_lo = vmovn_s32(vshrq_n_s32(vaddq_s32(p_lo, vhalf), 20));
        int16x4_t d_hi = vmovn_s32(vshrq_n_s32(vaddq_s32(p_hi, vhalf), 20));
        int16x8_t out  = vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(yv)), vcombine_s16(d_lo, d_hi));
        vst1_u8(y_row + x, vqmovun_s16(out));
    }
    for (; x < w; ++x) {
        int32_t cm1 = (int32_t)r_m1[x]      + 2 * (int32_t)r_0[x]      + (int32_t)r_p1[x];
        int32_t c0  = (int32_t)r_m1[x + 1u] + 2 * (int32_t)r_0[x + 1u] + (int32_t)r_p1[x + 1u];
        int32_t cp1 = (int32_t)r_m1[x + 2u] + 2 * (int32_t)r_0[x + 2u] + (int32_t)r_p1[x + 2u];
        int32_t g   = cm1 + 2 * c0 + cp1;
        uint32_t yv = (uint32_t)y_row[x];
        int32_t sig_y = grain_y_sig ? (int32_t)grain_y_sig[yv] : ((spk_grain_env_q8(yv) * 100) >> 8);
        int32_t dy  = (g * sig_y * scale_k + 524288) >> 20;
        y_row[x]    = spk_clamp_u8_i32((int32_t)yv + dy);
    }
}

/* 8-pair NEON 3x3 dye-cloud grain on Cb/Cr row from 3 ring rows (100% bit-exact!) */
static SPK_HOT_NOINLINE void spk_grain_c_3x3_neon(const uint8_t *y_row, int8_t *c_row, uint32_t n_pairs,
                                              const int8_t *cb_m1, const int8_t *cb_0, const int8_t *cb_p1,
                                              const int8_t *cr_m1, const int8_t *cr_0, const int8_t *cr_p1,
                                              const uint8_t *grain_cb_sig, const uint8_t *grain_cr_sig,
                                              int32_t scale_k) {
    const int32x4_t vhalf = vdupq_n_s32(524288);
    const int32x4_t vsk   = vdupq_n_s32(scale_k);
    uint32_t n8 = n_pairs & ~7u;
    uint32_t cx = 0u;
    for (; cx < n8; cx += 8u) {
        int16x8_t bm1 = vaddq_s16(vaddl_s8(vld1_s8(cb_m1 + cx),      vld1_s8(cb_p1 + cx)),
                                  vshll_n_s8(vld1_s8(cb_0 + cx), 1));
        int16x8_t b0  = vaddq_s16(vaddl_s8(vld1_s8(cb_m1 + cx + 1u), vld1_s8(cb_p1 + cx + 1u)),
                                  vshll_n_s8(vld1_s8(cb_0 + cx + 1u), 1));
        int16x8_t bp1 = vaddq_s16(vaddl_s8(vld1_s8(cb_m1 + cx + 2u), vld1_s8(cb_p1 + cx + 2u)),
                                  vshll_n_s8(vld1_s8(cb_0 + cx + 2u), 1));
        int16x8_t g_cb = vaddq_s16(vaddq_s16(bm1, bp1), vshlq_n_s16(b0, 1));

        int16x8_t rm1 = vaddq_s16(vaddl_s8(vld1_s8(cr_m1 + cx),      vld1_s8(cr_p1 + cx)),
                                  vshll_n_s8(vld1_s8(cr_0 + cx), 1));
        int16x8_t r0  = vaddq_s16(vaddl_s8(vld1_s8(cr_m1 + cx + 1u), vld1_s8(cr_p1 + cx + 1u)),
                                  vshll_n_s8(vld1_s8(cr_0 + cx + 1u), 1));
        int16x8_t rp1 = vaddq_s16(vaddl_s8(vld1_s8(cr_m1 + cx + 2u), vld1_s8(cr_p1 + cx + 2u)),
                                  vshll_n_s8(vld1_s8(cr_0 + cx + 2u), 1));
        int16x8_t g_cr = vaddq_s16(vaddq_s16(rm1, rp1), vshlq_n_s16(r0, 1));

        int16_t scb[8], scr[8];
        uint32_t x0 = cx << 1;
        for (uint32_t k = 0u; k < 8u; ++k) {
            uint32_t ym = ((uint32_t)y_row[x0 + (k << 1)] + (uint32_t)y_row[x0 + (k << 1) + 1u]) >> 1;
            scb[k] = grain_cb_sig ? (int16_t)grain_cb_sig[ym] : (int16_t)((spk_grain_env_q8(ym) * 32) >> 8);
            scr[k] = grain_cr_sig ? (int16_t)grain_cr_sig[ym] : (int16_t)((spk_grain_env_q8(ym) * 20) >> 8);
        }
        int16x8_t vs_cb = vld1q_s16(scb);
        int16x8_t vs_cr = vld1q_s16(scr);

        int32x4_t b_lo = vmulq_s32(vmull_s16(vget_low_s16(g_cb),  vget_low_s16(vs_cb)),  vsk);
        int32x4_t b_hi = vmulq_s32(vmull_s16(vget_high_s16(g_cb), vget_high_s16(vs_cb)), vsk);
        int16x8_t dcb  = vcombine_s16(vmovn_s32(vshrq_n_s32(vaddq_s32(b_lo, vhalf), 20)),
                                      vmovn_s32(vshrq_n_s32(vaddq_s32(b_hi, vhalf), 20)));

        int32x4_t r_lo = vmulq_s32(vmull_s16(vget_low_s16(g_cr),  vget_low_s16(vs_cr)),  vsk);
        int32x4_t r_hi = vmulq_s32(vmull_s16(vget_high_s16(g_cr), vget_high_s16(vs_cr)), vsk);
        int16x8_t dcr  = vcombine_s16(vmovn_s32(vshrq_n_s32(vaddq_s32(r_lo, vhalf), 20)),
                                      vmovn_s32(vshrq_n_s32(vaddq_s32(r_hi, vhalf), 20)));

        int8x8x2_t cv = vld2_s8(c_row + x0);
        int8x8x2_t co = {{
            vqmovn_s16(vaddq_s16(vmovl_s8(cv.val[0]), dcb)),
            vqmovn_s16(vaddq_s16(vmovl_s8(cv.val[1]), dcr))
        }};
        vst2_s8(c_row + x0, co);
    }
    for (; cx < n_pairs; ++cx) {
        int32_t bm1 = (int32_t)cb_m1[cx]      + 2 * (int32_t)cb_0[cx]      + (int32_t)cb_p1[cx];
        int32_t b0  = (int32_t)cb_m1[cx + 1u] + 2 * (int32_t)cb_0[cx + 1u] + (int32_t)cb_p1[cx + 1u];
        int32_t bp1 = (int32_t)cb_m1[cx + 2u] + 2 * (int32_t)cb_0[cx + 2u] + (int32_t)cb_p1[cx + 2u];
        int32_t rm1 = (int32_t)cr_m1[cx]      + 2 * (int32_t)cr_0[cx]      + (int32_t)cr_p1[cx];
        int32_t r0  = (int32_t)cr_m1[cx + 1u] + 2 * (int32_t)cr_0[cx + 1u] + (int32_t)cr_p1[cx + 1u];
        int32_t rp1 = (int32_t)cr_m1[cx + 2u] + 2 * (int32_t)cr_0[cx + 2u] + (int32_t)cr_p1[cx + 2u];
        uint32_t x = cx << 1;
        uint32_t ym = ((uint32_t)y_row[x] + (uint32_t)y_row[x + 1u]) >> 1;
        int32_t scb = grain_cb_sig ? (int32_t)grain_cb_sig[ym] : ((spk_grain_env_q8(ym) * 32) >> 8);
        int32_t scr = grain_cr_sig ? (int32_t)grain_cr_sig[ym] : ((spk_grain_env_q8(ym) * 20) >> 8);
        c_row[x]      = spk_clamp_s8_i32((int32_t)c_row[x]      + (((bm1 + 2 * b0 + bp1) * scb * scale_k + 524288) >> 20));
        c_row[x + 1u] = spk_clamp_s8_i32((int32_t)c_row[x + 1u] + (((rm1 + 2 * r0 + rp1) * scr * scale_k + 524288) >> 20));
    }
}

/* 8-pixel NEON fine 1x grain on Y and Cb/Cr (100% bit-exact!) */
static SPK_NOINLINE void spk_grain_1x_u8_neon(uint8_t *y_row, int8_t *c_row, int do_chroma,
                                              uint32_t w, uint32_t phys_row, uint32_t seed_base,
                                              const uint8_t *grain_y_sig,
                                              const uint8_t *grain_cb_sig,
                                              const uint8_t *grain_cr_sig,
                                              int32_t scale_k) {
    const int32x4_t vhalf = vdupq_n_s32(524288);
    const int32x4_t vsk   = vdupq_n_s32(scale_k);
    const uint32_t init_x[4] = { 0u, 0x9E3779B1u, 0x9E3779B1u * 2u, 0x9E3779B1u * 3u };
    const uint32x4_t step4 = vdupq_n_u32(0x9E3779B1u * 4u);

    uint32_t seed_y = seed_base ^ 0x9E3779B9u;
    uint32x4_t base_y = vdupq_n_u32(seed_y ^ (phys_row * 0x85EBCA77u));
    uint32x4_t vx0 = vld1q_u32(init_x);
    uint32_t w8 = w & ~7u, x = 0u;
    for (; x < w8; x += 8u) {
        int32x4_t g0 = spk_hash_tri4_neon(base_y, vx0);
        uint32x4_t vx1 = vaddq_u32(vx0, step4);
        int32x4_t g1 = spk_hash_tri4_neon(base_y, vx1);
        vx0 = vaddq_u32(vx1, step4);

        uint8x8_t yv = vld1_u8(y_row + x);
        int32_t sig[8];
        if (grain_y_sig) {
            for (uint32_t k = 0u; k < 8u; ++k) sig[k] = (int32_t)grain_y_sig[y_row[x + k]];
        } else {
            for (uint32_t k = 0u; k < 8u; ++k) sig[k] = (spk_grain_env_q8(y_row[x + k]) * 100) >> 8;
        }
        int32x4_t p0 = vmulq_s32(vmulq_s32(g0, vld1q_s32(sig)),      vsk);
        int32x4_t p1 = vmulq_s32(vmulq_s32(g1, vld1q_s32(sig + 4u)), vsk);
        int16x8_t dy = vcombine_s16(vmovn_s32(vshrq_n_s32(vaddq_s32(p0, vhalf), 20)),
                                    vmovn_s32(vshrq_n_s32(vaddq_s32(p1, vhalf), 20)));
        vst1_u8(y_row + x, vqmovun_s16(vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(yv)), dy)));
    }
    for (; x < w; ++x) {
        int32_t g = spk_hash_tri(seed_y, x, phys_row);
        uint32_t yv = (uint32_t)y_row[x];
        int32_t sy = grain_y_sig ? (int32_t)grain_y_sig[yv] : ((spk_grain_env_q8(yv) * 100) >> 8);
        y_row[x] = spk_clamp_u8_i32((int32_t)yv + ((g * sy * scale_k + 524288) >> 20));
    }

    if (do_chroma && c_row) {
        uint32_t seed_cb = seed_base ^ 0x51F15E11u;
        uint32_t seed_cr = seed_base ^ 0xA2D37B4Du;
        uint32x4_t base_cb = vdupq_n_u32(seed_cb ^ (phys_row * 0x85EBCA77u));
        uint32x4_t base_cr = vdupq_n_u32(seed_cr ^ (phys_row * 0x85EBCA77u));
        uint32_t n_pairs = w >> 1, n8 = n_pairs & ~7u, cx = 0u;
        vx0 = vld1q_u32(init_x);
        for (; cx < n8; cx += 8u) {
            uint32x4_t vx1 = vaddq_u32(vx0, step4);
            int32x4_t b0 = spk_hash_tri4_neon(base_cb, vx0);
            int32x4_t b1 = spk_hash_tri4_neon(base_cb, vx1);
            int32x4_t r0 = spk_hash_tri4_neon(base_cr, vx0);
            int32x4_t r1 = spk_hash_tri4_neon(base_cr, vx1);
            vx0 = vaddq_u32(vx1, step4);

            int32_t scb[8], scr[8];
            uint32_t x0 = cx << 1;
            for (uint32_t k = 0u; k < 8u; ++k) {
                uint32_t ym = ((uint32_t)y_row[x0 + (k << 1)] + (uint32_t)y_row[x0 + (k << 1) + 1u]) >> 1;
                scb[k] = grain_cb_sig ? (int32_t)grain_cb_sig[ym] : ((spk_grain_env_q8(ym) * 32) >> 8);
                scr[k] = grain_cr_sig ? (int32_t)grain_cr_sig[ym] : ((spk_grain_env_q8(ym) * 20) >> 8);
            }
            int32x4_t pb0 = vmulq_s32(vmulq_s32(b0, vld1q_s32(scb)),      vsk);
            int32x4_t pb1 = vmulq_s32(vmulq_s32(b1, vld1q_s32(scb + 4u)), vsk);
            int32x4_t pr0 = vmulq_s32(vmulq_s32(r0, vld1q_s32(scr)),      vsk);
            int32x4_t pr1 = vmulq_s32(vmulq_s32(r1, vld1q_s32(scr + 4u)), vsk);
            int16x8_t dcb = vcombine_s16(vmovn_s32(vshrq_n_s32(vaddq_s32(pb0, vhalf), 20)),
                                         vmovn_s32(vshrq_n_s32(vaddq_s32(pb1, vhalf), 20)));
            int16x8_t dcr = vcombine_s16(vmovn_s32(vshrq_n_s32(vaddq_s32(pr0, vhalf), 20)),
                                         vmovn_s32(vshrq_n_s32(vaddq_s32(pr1, vhalf), 20)));
            int8x8x2_t cv = vld2_s8(c_row + x0);
            int8x8x2_t co = {{
                vqmovn_s16(vaddq_s16(vmovl_s8(cv.val[0]), dcb)),
                vqmovn_s16(vaddq_s16(vmovl_s8(cv.val[1]), dcr))
            }};
            vst2_s8(c_row + x0, co);
        }
        for (; cx < n_pairs; ++cx) {
            int32_t gb = spk_hash_tri(seed_cb, cx, phys_row);
            int32_t gr = spk_hash_tri(seed_cr, cx, phys_row);
            uint32_t x2 = cx << 1;
            uint32_t ym = ((uint32_t)y_row[x2] + (uint32_t)y_row[x2 + 1u]) >> 1;
            int32_t scb = grain_cb_sig ? (int32_t)grain_cb_sig[ym] : ((spk_grain_env_q8(ym) * 32) >> 8);
            int32_t scr = grain_cr_sig ? (int32_t)grain_cr_sig[ym] : ((spk_grain_env_q8(ym) * 20) >> 8);
            c_row[x2]      = spk_clamp_s8_i32((int32_t)c_row[x2]      + ((gb * scb * scale_k + 524288) >> 20));
            c_row[x2 + 1u] = spk_clamp_s8_i32((int32_t)c_row[x2 + 1u] + ((gr * scr * scale_k + 524288) >> 20));
        }
    }
}
#endif /* __ARM_NEON */

/* Apply symmetric Scanner USM + deterministic physical dye-cloud Film Grain on one 8-bit row.
 *   - grain_y_sig/cb_sig/cr_sig: optional Q4 per-luma physical std-dev tables [256] (NULL = fallback)
 *   - grain_scale_pct: 0..200 (100 = 1.0x physical table std-dev)
 *   - dye_cloud_3x3: 0=fine 1x, 1=exact symmetric 3x3 [1,2,1;2,4,2;1,2,1] dye-cloud blur on Y/Cb/Cr
 *   - usm_q8: (usm_pct * 256) / 100 (70% -> 179, matches upstream ScannerParams (0.7, 0.7))
 *   - up_y, dn_y: optional unmodified neighbor Y rows for symmetric 3x3 USM; if NULL, uses exact
 *     symmetric 5-tap horizontal Gaussian [1, 4, 6, 4, 1]/16 (zero shift, zero strip seam!).
 *   - ring: optional per-worker 3-row rolling hash cache (100% bit-exact, 3x fewer vertical hashes!) */
static SPK_NOINLINE void spk_post_grain_usm_row(uint8_t *y_row, int8_t *c_row, int do_chroma,
                                   uint32_t w, uint32_t phys_row, uint32_t seed_base,
                                   const uint8_t *grain_y_sig,
                                   const uint8_t *grain_cb_sig,
                                   const uint8_t *grain_cr_sig,
                                   int32_t grain_scale_pct, int dye_cloud_3x3,
                                   int32_t usm_q8,
                                   const uint8_t *up_y, const uint8_t *dn_y,
                                   SpkGrainRing *ring) {
    if (w < 2u) return;

    /* 1. Symmetric Linearized Scanner Unsharp Mask (zero shift, zero strip seams!) */
    if (usm_q8 > 0) {
        if (up_y && dn_y) {
            /* Exact symmetric 3x3 Gaussian [1,2,1; 2,4,2; 1,2,1]/16 (sigma = 0.707 px) */
            int32_t y_l  = (int32_t)y_row[0];
            int32_t up_l = (int32_t)up_y[0];
            int32_t dn_l = (int32_t)dn_y[0];
            for (uint32_t x = 0u; x < w; ++x) {
                int32_t y_c  = (int32_t)y_row[x];
                int32_t y_r  = (x + 1u < w) ? (int32_t)y_row[x + 1u] : y_c;
                int32_t up_c = (int32_t)up_y[x];
                int32_t up_r = (x + 1u < w) ? (int32_t)up_y[x + 1u] : up_c;
                int32_t dn_c = (int32_t)dn_y[x];
                int32_t dn_r = (x + 1u < w) ? (int32_t)dn_y[x + 1u] : dn_c;

                int32_t blur = (up_l + 2 * up_c + up_r
                              + 2 * y_l + 4 * y_c + 2 * y_r
                              + dn_l + 2 * dn_c + dn_r + 8) >> 4;
                int32_t hp   = y_c - blur;
                int32_t out  = y_c + ((hp * usm_q8 + 128) >> 8);
                y_row[x]     = spk_clamp_u8_i32(out);

                y_l = y_c; up_l = up_c; dn_l = dn_c;
            }
        }
#ifdef __ARM_NEON
        else if (w >= 16u) {
            spk_usm_5tap_u8_neon(y_row, w, usm_q8);
        }
#endif
        else {
            /* Exact symmetric 5-tap horizontal Gaussian [1, 4, 6, 4, 1]/16 (sigma = 1.0 px) */
            int32_t y0  = (int32_t)y_row[0];
            int32_t yp1 = (int32_t)y_row[1];
            int32_t ym1 = y0;
            int32_t ym2 = yp1;
            for (uint32_t x = 0u; x < w; ++x) {
                int32_t yp2;
                if (x + 2u < w)      yp2 = (int32_t)y_row[x + 2u];
                else if (x + 1u < w) yp2 = yp1;
                else { yp1 = y0; yp2 = ym1; }

                int32_t blur = (ym2 + 4 * ym1 + 6 * y0 + 4 * yp1 + yp2 + 8) >> 4;
                int32_t hp   = y0 - blur;
                int32_t out  = y0 + ((hp * usm_q8 + 128) >> 8);
                y_row[x]     = spk_clamp_u8_i32(out);

                ym2 = ym1; ym1 = y0; y0 = yp1; yp1 = yp2;
            }
        }
    }

    /* 2. Deterministic Physical Silver-Halide Dye-Cloud Film Grain (Y + Cb + Cr) */
    if (grain_scale_pct <= 0) return;
    if (grain_scale_pct > 400) grain_scale_pct = 400;

    /* Exact variance-matched integer scale (>> 20 -> Q4 table sigma_u8 = sig_q4 / 16):
     *   Fine 1x (std_tri = 52.254):   1048576 / (16 * 52.254) = 1254.2 -> 1254 (0.02% err)
     *   3x3 sum (std_sum = 313.524):  1048576 / (16 * 313.524) = 209.04 -> 209 (0.02% err) */
    int32_t scale_k = dye_cloud_3x3
                    ? ((grain_scale_pct * 209 + 50) / 100)
                    : ((grain_scale_pct * 1254 + 50) / 100);

#ifdef __ARM_NEON
    if (dye_cloud_3x3 && ring && w <= SPK_MAX_ROW_W) {
        uint32_t seed_y = seed_base ^ 0x9E3779B9u;
        const int8_t *r_m1, *r_0, *r_p1;
        spk_grain_ring_get_y(ring, seed_y, w, phys_row, &r_m1, &r_0, &r_p1);
        spk_grain_y_3x3_neon(y_row, w, r_m1, r_0, r_p1, grain_y_sig, scale_k);
        if (do_chroma && c_row) {
            uint32_t seed_cb = seed_base ^ 0x51F15E11u;
            uint32_t seed_cr = seed_base ^ 0xA2D37B4Du;
            uint32_t n_pairs = w >> 1;
            const int8_t *cb_m1, *cb_0, *cb_p1, *cr_m1, *cr_0, *cr_p1;
            spk_grain_ring_get_c(ring, seed_base, seed_cb, seed_cr, n_pairs, phys_row,
                                 &cb_m1, &cb_0, &cb_p1, &cr_m1, &cr_0, &cr_p1);
            spk_grain_c_3x3_neon(y_row, c_row, n_pairs,
                                 cb_m1, cb_0, cb_p1, cr_m1, cr_0, cr_p1,
                                 grain_cb_sig, grain_cr_sig, scale_k);
        }
        return;
    }
    if (!dye_cloud_3x3) {
        spk_grain_1x_u8_neon(y_row, c_row, do_chroma, w, phys_row, seed_base,
                             grain_y_sig, grain_cb_sig, grain_cr_sig, scale_k);
        return;
    }
#else
    (void)ring;
#endif

    uint32_t seed_y = seed_base ^ 0x9E3779B9u;
    if (dye_cloud_3x3) {
        int32_t c_m1 = spk_hash_col3(seed_y, 0xFFFFFFFFu, phys_row);
        int32_t c_0  = spk_hash_col3(seed_y, 0u, phys_row);
        for (uint32_t x = 0u; x < w; ++x) {
            int32_t c_p1 = spk_hash_col3(seed_y, x + 1u, phys_row);
            int32_t g    = c_m1 + 2 * c_0 + c_p1;
            c_m1 = c_0; c_0 = c_p1;

            uint32_t yv   = (uint32_t)y_row[x];
            int32_t sig_y = grain_y_sig ? (int32_t)grain_y_sig[yv]
                                        : ((spk_grain_env_q8(yv) * 100) >> 8);
            int32_t dy    = (g * sig_y * scale_k + 524288) >> 20;
            y_row[x]      = spk_clamp_u8_i32((int32_t)yv + dy);
        }
    } else {
        for (uint32_t x = 0u; x < w; ++x) {
            int32_t g     = spk_hash_tri(seed_y, x, phys_row);
            uint32_t yv   = (uint32_t)y_row[x];
            int32_t sig_y = grain_y_sig ? (int32_t)grain_y_sig[yv]
                                        : ((spk_grain_env_q8(yv) * 100) >> 8);
            int32_t dy    = (g * sig_y * scale_k + 524288) >> 20;
            y_row[x]      = spk_clamp_u8_i32((int32_t)yv + dy);
        }
    }

    if (do_chroma && c_row) {
        uint32_t seed_cb = seed_base ^ 0x51F15E11u;
        uint32_t seed_cr = seed_base ^ 0xA2D37B4Du;
        uint32_t n_pairs = w >> 1;
        if (dye_cloud_3x3) {
            int32_t cb_m1 = spk_hash_col3(seed_cb, 0xFFFFFFFFu, phys_row);
            int32_t cb_0  = spk_hash_col3(seed_cb, 0u, phys_row);
            int32_t cr_m1 = spk_hash_col3(seed_cr, 0xFFFFFFFFu, phys_row);
            int32_t cr_0  = spk_hash_col3(seed_cr, 0u, phys_row);
            for (uint32_t cx = 0u; cx < n_pairs; ++cx) {
                int32_t cb_p1 = spk_hash_col3(seed_cb, cx + 1u, phys_row);
                int32_t cr_p1 = spk_hash_col3(seed_cr, cx + 1u, phys_row);
                int32_t g_cb  = cb_m1 + 2 * cb_0 + cb_p1;
                int32_t g_cr  = cr_m1 + 2 * cr_0 + cr_p1;
                cb_m1 = cb_0; cb_0 = cb_p1;
                cr_m1 = cr_0; cr_0 = cr_p1;

                uint32_t x     = cx << 1;
                uint32_t y_mid = ((uint32_t)y_row[x] + (uint32_t)y_row[x + 1u]) >> 1;
                int32_t sig_cb = grain_cb_sig ? (int32_t)grain_cb_sig[y_mid]
                                              : ((spk_grain_env_q8(y_mid) * 32) >> 8);
                int32_t sig_cr = grain_cr_sig ? (int32_t)grain_cr_sig[y_mid]
                                              : ((spk_grain_env_q8(y_mid) * 20) >> 8);
                int32_t dcb = (g_cb * sig_cb * scale_k + 524288) >> 20;
                int32_t dcr = (g_cr * sig_cr * scale_k + 524288) >> 20;
                c_row[x]      = spk_clamp_s8_i32((int32_t)c_row[x] + dcb);
                c_row[x + 1u] = spk_clamp_s8_i32((int32_t)c_row[x + 1u] + dcr);
            }
        } else {
            for (uint32_t cx = 0u; cx < n_pairs; ++cx) {
                int32_t g_cb   = spk_hash_tri(seed_cb, cx, phys_row);
                int32_t g_cr   = spk_hash_tri(seed_cr, cx, phys_row);
                uint32_t x     = cx << 1;
                uint32_t y_mid = ((uint32_t)y_row[x] + (uint32_t)y_row[x + 1u]) >> 1;
                int32_t sig_cb = grain_cb_sig ? (int32_t)grain_cb_sig[y_mid]
                                              : ((spk_grain_env_q8(y_mid) * 32) >> 8);
                int32_t sig_cr = grain_cr_sig ? (int32_t)grain_cr_sig[y_mid]
                                              : ((spk_grain_env_q8(y_mid) * 20) >> 8);
                int32_t dcb = (g_cb * sig_cb * scale_k + 524288) >> 20;
                int32_t dcr = (g_cr * sig_cr * scale_k + 524288) >> 20;
                c_row[x]      = spk_clamp_s8_i32((int32_t)c_row[x] + dcb);
                c_row[x + 1u] = spk_clamp_s8_i32((int32_t)c_row[x + 1u] + dcr);
            }
        }
    }
}

#endif /* SPKTR_SPATIAL_H */
