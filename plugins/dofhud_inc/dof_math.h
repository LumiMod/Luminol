#ifndef DOF_MATH_H
#define DOF_MATH_H

#include <stdint.h>

/* Pure numeric helpers shared by dofhud.c and the host test. No libm. */

/* 2^x for x in [0,16]; cubic on the fractional part, exact integer shifts. */
static inline float dof_pow2(float x) {
    if (x <= 0.0f) return 1.0f;
    if (x > 16.0f) x = 16.0f;
    int32_t i = (int32_t)x;
    float t = x - (float)i;
    float p = 1.0f + t * (0.6931472f + t * (0.2402265f + t * 0.0555041f));
    while (i-- > 0) p *= 2.0f;
    return p;
}

/* log2(1+u) for u > 0. Reduce 1+u into [1,2), then use the atanh series
 * in z = (x-1)/(x+1) (|z| <= 1/3). Guarded against non-positive / NaN / huge
 * inputs so the reduction loop is always bounded. */
static inline float dof_log2_1p(float u) {
    if (!(u > 0.0f)) return 0.0f;
    if (u > 1.0e9f) u = 1.0e9f;
    float x = 1.0f + u;
    int32_t k = 0;
    while (x >= 2.0f && k < 64) {
        x *= 0.5f;
        ++k;
    }
    float z  = (x - 1.0f) / (x + 1.0f);
    float z2 = z * z;
    return (float)k + 2.8853901f * z * (1.0f + z2 * (0.3333333f + z2 * 0.2f));
}

/* Menu opacity percentage (20..90) -> 0..255 alpha. */
static inline uint32_t dof_alpha_from_pct(int32_t pct) {
    if (pct < 20) pct = 20;
    if (pct > 90) pct = 90;
    return ((uint32_t)pct * 255u + 50u) / 100u;
}

/* Physical far-limit helper used by the focus-band code and the host test.
 * The DFD code grid tops out at 30. Compute the real far limit until it
 * reaches that ceiling (u ~= 0.99025); clamping earlier at 0.95 would make
 * the band jump from ~19 to 30 codes. */
static inline float dof_df_from_u(float u) {
    if (u >= 1.0f) return 30.0f;
    float df = 4.5f * dof_log2_1p(u / (1.0f - u));
    return (df > 30.0f) ? 30.0f : df;
}

#endif /* DOF_MATH_H */
