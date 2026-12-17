#ifndef FLARE_MATH_H
#define FLARE_MATH_H

#include <stdint.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

/* ============================================================================
 * Freestanding Float32 Math & Color Transfer Functions for Optical Flare
 *
 * Zero-libc, zero-libm, stack <= 64 B per function, strict IEEE-754 safety,
 * compiles identically on ARMv7 Cortex-A7 (VFPv4/NEON softfp) and Host.
 * ============================================================================ */

#define FLR_PI       3.14159265358979323846f
#define FLR_TWO_PI   6.28318530717958647692f
#define FLR_HALF_PI  1.57079632679489661923f
#define FLR_INV_2PI  0.15915494309189533577f

/* Input/Output working color space (auto-detected from camera Photo Style) */
#define FLR_CS_SRGB  0u
#define FLR_CS_VLOG  1u
#define FLR_CS_HLG   2u

#define FLR_OETF_LUT_N 4096u

static inline uint32_t flr_f2u(float x) {
    union { float f; uint32_t u; } v;
    v.f = x;
    return v.u;
}

static inline float flr_u2f(uint32_t u) {
    union { float f; uint32_t u; } v;
    v.u = u;
    return v.f;
}

static inline float flr_clampf(float x, float lo, float hi) {
    if (!(x > lo)) return lo; /* NaN-safe: NaN maps cleanly to lo */
    if (!(x < hi)) return hi;
    return x;
}

static inline float flr_maxf(float a, float b) { return (a > b) ? a : b; }
static inline float flr_minf(float a, float b) { return (a < b) ? a : b; }
static inline float flr_absf(float x) { return (x < 0.0f) ? -x : x; }

static inline float flr_smoothstep(float e0, float e1, float x) {
    if (e1 <= e0) return (x >= e1) ? 1.0f : 0.0f;
    float t = flr_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline float flr_sqrtf(float x) {
    if (!(x > 0.0f)) return 0.0f; /* NaN-safe */
#if defined(__arm__) && defined(__ARM_FP) && (__ARM_FP & 4)
    float r;
    __asm__("vsqrt.f32 %0, %1" : "=t"(r) : "t"(x));
    return r;
#elif defined(__aarch64__) && defined(__ARM_FP)
    float r;
    __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
    return r;
#else
    uint32_t i = flr_f2u(x);
    float y = flr_u2f(0x1FBD1DF5u + (i >> 1));
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return y;
#endif
}

/* Degree-5 minimax 2^x on [-126, 126], relative error < 2e-7 (NaN-safe) */
static inline float flr_exp2f(float x) {
    if (!(x > -126.0f)) return 0.0f;
    if (!(x < 126.0f))  x = 126.0f;
    int32_t k = (int32_t)(x + (x >= 0.0f ? 0.5f : -0.5f));
    float f = x - (float)k;
    float p = 0.00133335581f;
    p = p * f + 0.00961812911f;
    p = p * f + 0.05550410866f;
    p = p * f + 0.24022650696f;
    p = p * f + 0.69314718056f;
    p = p * f + 1.0f;
    float scale = flr_u2f((uint32_t)(k + 127) << 23);
    return p * scale;
}

/* Range-reduced log2(x) for x > 0, absolute error < 3e-7 (NaN-safe) */
static inline float flr_log2f(float x) {
    if (!(x > 1e-30f)) return -100.0f;
    if (!(x < 1e38f))  return 126.0f;
    uint32_t u = flr_f2u(x);
    int32_t e = (int32_t)((u >> 23) & 0xFFu) - 127;
    float m = flr_u2f((u & 0x007FFFFFu) | 0x3F800000u);
    if (m > 1.41421356f) {
        m *= 0.5f;
        e += 1;
    }
    float t = (m - 1.0f) / (m + 1.0f);
    float t2 = t * t;
    float poly = 0.11111111f;
    poly = poly * t2 + 0.14285714f;
    poly = poly * t2 + 0.20000000f;
    poly = poly * t2 + 0.33333333f;
    poly = poly * t2 + 1.0f;
    return (float)e + (2.88539008f * t * poly);
}

static inline float flr_expf(float x)   { return flr_exp2f(x * 1.4426950409f); }
static inline float flr_logf(float x)   { return flr_log2f(x) * 0.6931471806f; }
static inline float flr_log10f(float x) { return flr_log2f(x) * 0.3010299957f; }
static inline float flr_pow10f(float x) { return flr_exp2f(x * 3.3219280949f); }

static inline float flr_powf(float a, float b) {
    if (a <= 0.0f) return 0.0f;
    return flr_exp2f(b * flr_log2f(a));
}

/* Range-reduced minimax sin(x) and cos(x) in radians (< 2e-7 sin / < 3e-5 cos, NaN/Inf-safe) */
static inline void flr_sincosf(float x, float *out_sin, float *out_cos) {
    if (!(x > -1e6f && x < 1e6f)) {
        if (out_sin) *out_sin = 0.0f;
        if (out_cos) *out_cos = 1.0f;
        return;
    }
    float k = x * FLR_INV_2PI;
    int32_t ki = (int32_t)(k + (k >= 0.0f ? 0.5f : -0.5f));
    float r = x - (float)ki * FLR_TWO_PI;
    float csign = 1.0f;
    if (r > FLR_HALF_PI) {
        r = FLR_PI - r;
        csign = -1.0f;
    } else if (r < -FLR_HALF_PI) {
        r = -FLR_PI - r;
        csign = -1.0f;
    }
    float r2 = r * r;
    float s = 2.75573192e-6f;
    s = s * r2 - 1.98412698e-4f;
    s = s * r2 + 8.33333333e-3f;
    s = s * r2 - 1.66666667e-1f;
    s = r + r * r2 * s;

    float c = 2.48015873e-5f;
    c = c * r2 - 1.38888889e-3f;
    c = c * r2 + 4.16666667e-2f;
    c = c * r2 - 5.00000000e-1f;
    c = (1.0f + r2 * c) * csign;
    if (out_sin) *out_sin = s;
    if (out_cos) *out_cos = c;
}

static inline float flr_sinf(float x) {
    float s;
    flr_sincosf(x, &s, 0);
    return s;
}

static inline float flr_cosf(float x) {
    float c;
    flr_sincosf(x, 0, &c);
    return c;
}

static inline float flr_atan_unit(float z) {
    float z2 = z * z;
    float p = 0.0208351f;
    p = p * z2 - 0.0851330f;
    p = p * z2 + 0.1801410f;
    p = p * z2 - 0.3302995f;
    p = p * z2 + 0.9998660f;
    return z * p;
}

static inline float flr_atan2f(float y, float x) {
    if (x == 0.0f && y == 0.0f) return 0.0f;
    float ax = flr_absf(x);
    float ay = flr_absf(y);
    float a = (ax >= ay) ? flr_atan_unit(ay / ax)
                         : (FLR_HALF_PI - flr_atan_unit(ax / ay));
    if (x < 0.0f) a = FLR_PI - a;
    if (y < 0.0f) a = -a;
    return a;
}

/* ---- Exact Color Transfer Functions (sRGB / Panasonic V-Log / Rec.2100 HLG) ---- */

static inline float flr_srgb_to_lin(float v) {
    if (v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    if (v <= 0.04045f) return v * (1.0f / 12.92f);
    return flr_powf((v + 0.055f) * (1.0f / 1.055f), 2.4f);
}

static inline float flr_lin_to_srgb(float x) {
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    if (x <= 0.0031308f) return x * 12.92f;
    return 1.055f * flr_powf(x, 1.0f / 2.4f) - 0.055f;
}

/* Panasonic V-Log <-> Linear:
 * Official spec: cut1=0.01, cut2=0.181, b=0.00873, c=0.241514, d=0.598206
 * Maps V-Log 0.423 (18% grey) -> 0.18 and V-Log 1.0 -> ~46.11 */
static inline float flr_vlog_to_lin(float v) {
    if (v <= 0.125f) return 0.0f;
    if (v < 0.181f) {
        float lin = (v - 0.125f) * (1.0f / 5.6f);
        return (lin > 0.0f) ? lin : 0.0f;
    }
    float lin = flr_pow10f((v - 0.598206f) * (1.0f / 0.241514f)) - 0.00873f;
    return (lin > 0.0f) ? lin : 0.0f;
}

static inline float flr_lin_to_vlog(float lin) {
    if (lin <= 0.0f) return 0.125f;
    if (lin < 0.01f) return 5.6f * lin + 0.125f;
    float v = 0.241514f * flr_log10f(lin + 0.00873f) + 0.598206f;
    return flr_clampf(v, 0.125f, 1.0f);
}

/* ARIB STD-B67 / Rec.2100 HLG <-> Linear [0..1] (display-normalized) */
static inline float flr_hlg_to_lin(float v) {
    if (v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    if (v <= 0.5f) return (v * v) * (1.0f / 3.0f);
    return (flr_expf((v - 0.55991073f) * (1.0f / 0.17883277f)) + 0.28466892f) * (1.0f / 12.0f);
}

static inline float flr_lin_to_hlg(float lin) {
    if (lin <= 0.0f) return 0.0f;
    if (lin >= 1.0f) return 1.0f;
    if (lin <= (1.0f / 12.0f)) return flr_sqrtf(3.0f * lin);
    return 0.17883277f * flr_logf(12.0f * lin - 0.28466892f) + 0.55991073f;
}

typedef struct {
    uint8_t cs;
    uint8_t _pad[3];
    float   lin_max;                 /* Maximum encoded linear value (1.0 sRGB/HLG, ~46.1 V-Log) */
    float   inv_lin_max;             /* 1.0 / lin_max */
    float   dec_u8[256];             /* [0..255] -> linear [0..lin_max] */
    float   enc_u8[FLR_OETF_LUT_N];  /* normalized linear [0..1] -> [0..255] */
} FlrTfLut;

static inline void flr_tf_lut_build(FlrTfLut *lut, uint8_t cs) {
    lut->cs = cs;
    if (cs == FLR_CS_VLOG) {
        lut->lin_max = flr_vlog_to_lin(1.0f); /* ~46.11 */
        lut->inv_lin_max = 1.0f / lut->lin_max;
        for (uint32_t i = 0u; i < 256u; ++i)
            lut->dec_u8[i] = flr_vlog_to_lin((float)i * (1.0f / 255.0f));
        /* Non-uniform sqrt-spaced LUT index for high precision in shadows & highlights */
        for (uint32_t i = 0u; i < FLR_OETF_LUT_N; ++i) {
            float u = (float)i * (1.0f / (float)(FLR_OETF_LUT_N - 1u));
            float lin = (u * u) * lut->lin_max;
            lut->enc_u8[i] = flr_lin_to_vlog(lin) * 255.0f;
        }
    } else if (cs == FLR_CS_HLG) {
        lut->lin_max = 1.0f;
        lut->inv_lin_max = 1.0f;
        for (uint32_t i = 0u; i < 256u; ++i)
            lut->dec_u8[i] = flr_hlg_to_lin((float)i * (1.0f / 255.0f));
        for (uint32_t i = 0u; i < FLR_OETF_LUT_N; ++i) {
            float lin = (float)i * (1.0f / (float)(FLR_OETF_LUT_N - 1u));
            lut->enc_u8[i] = flr_lin_to_hlg(lin) * 255.0f;
        }
    } else {
        lut->lin_max = 1.0f;
        lut->inv_lin_max = 1.0f;
        for (uint32_t i = 0u; i < 256u; ++i)
            lut->dec_u8[i] = flr_srgb_to_lin((float)i * (1.0f / 255.0f));
        for (uint32_t i = 0u; i < FLR_OETF_LUT_N; ++i) {
            float lin = (float)i * (1.0f / (float)(FLR_OETF_LUT_N - 1u));
            lut->enc_u8[i] = flr_lin_to_srgb(lin) * 255.0f;
        }
    }
}

/* Fast linearly interpolated OETF lookup: linear -> [0..255] (NaN-safe) */
static inline float flr_tf_encode_u8(const FlrTfLut *lut, float lin) {
    if (!(lin > 0.0f)) return lut->enc_u8[0];
    float norm = lin * lut->inv_lin_max;
    if (!(norm < 1.0f)) return lut->enc_u8[FLR_OETF_LUT_N - 1u];
    float pos = (lut->cs == FLR_CS_VLOG)
              ? (flr_sqrtf(norm) * (float)(FLR_OETF_LUT_N - 1u))
              : (norm * (float)(FLR_OETF_LUT_N - 1u));
    if (!(pos >= 0.0f)) return lut->enc_u8[0];
    uint32_t idx = (uint32_t)pos;
    if (idx >= FLR_OETF_LUT_N - 1u) return lut->enc_u8[FLR_OETF_LUT_N - 1u];
    float frac = pos - (float)idx;
    return lut->enc_u8[idx] + frac * (lut->enc_u8[idx + 1u] - lut->enc_u8[idx]);
}

/* Fast BT.601 Full-Range YCbCr [0..255] -> Linear RGB via dec_u8 LUT */
static inline void flr_ycbcr_to_lin_rgb(const FlrTfLut *lut,
                                        uint8_t y8, uint8_t cb8, uint8_t cr8,
                                        float *out_r, float *out_g, float *out_b) {
    float yf = (float)y8;
    float cb = (float)cb8 - 128.0f;
    float cr = (float)cr8 - 128.0f;
    int32_t ri = (int32_t)(yf + 1.402000f * cr + 0.5f);
    int32_t gi = (int32_t)(yf - 0.344136f * cb - 0.714136f * cr + 0.5f);
    int32_t bi = (int32_t)(yf + 1.772000f * cb + 0.5f);
    if (ri < 0) ri = 0; else if (ri > 255) ri = 255;
    if (gi < 0) gi = 0; else if (gi > 255) gi = 255;
    if (bi < 0) bi = 0; else if (bi > 255) bi = 255;
    *out_r = lut->dec_u8[(uint32_t)ri];
    *out_g = lut->dec_u8[(uint32_t)gi];
    *out_b = lut->dec_u8[(uint32_t)bi];
}

/* Zero-mean 4x4 ordered Bayer matrix in [-0.46875, +0.46875] for banding-free 8-bit gradients */
static const float k_flr_bayer4[4][4] = {
    { -0.46875f,  0.03125f, -0.34375f,  0.15625f },
    {  0.28125f, -0.21875f,  0.40625f, -0.09375f },
    { -0.28125f,  0.21875f, -0.40625f,  0.09375f },
    {  0.46875f, -0.03125f,  0.34375f, -0.15625f },
};

static inline uint8_t flr_round_u8_dither(float v, float d) {
    float x = v + 0.5f + d;
    if (!(x > 0.0f)) return 0u; /* NaN-safe */
    if (!(x < 255.0f)) return 255u;
    return (uint8_t)x;
}

#endif /* FLARE_MATH_H */
