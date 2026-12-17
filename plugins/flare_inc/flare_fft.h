#ifndef FLARE_FFT_H
#define FLARE_FFT_H

#include <stdint.h>
#include "flare_math.h"

/* ============================================================================
 * Cache-Blocked 256x256 2D Radix-2 FFT & Centrosymmetric Hermitian Convolution
 *
 * Designed specifically for 3-core Cortex-A7 (32 KiB L1D cache per core):
 *   - 16x16 cache-blocked in-place transpose eliminates 1024-byte power-of-2
 *     L1 set-associativity conflict misses during column FFT passes (~5x faster!).
 *   - Centrosymmetric optical PSFs K(-x,-y) = K(x,y) have PURELY REAL 2D DFT
 *     with Hermitian symmetry H(u,v) = H((N-u)%N, (N-v)%N), cutting kernel
 *     memory by 4x (129 * 256 floats = 129 KiB/channel) and complex multiply
 *     cost by 2x!
 *   - Zero heap allocation, zero libm, stack <= 256 B per function.
 * ============================================================================ */

#define FLR_FFT_N       256u
#define FLR_FFT_LOG2    8u
#define FLR_FFT_HALF    129u                  /* (N / 2) + 1 */
#define FLR_FFT_PIXELS  (FLR_FFT_N * FLR_FFT_N)       /* 65,536 */
#define FLR_FFT_HSPEC   (FLR_FFT_N * FLR_FFT_HALF)    /* 33,024 floats = 132,096 B */

typedef struct {
    uint8_t bitrev[FLR_FFT_N];
    float   tw_cos[FLR_FFT_N / 2u];
    float   tw_sin[FLR_FFT_N / 2u]; /* sin(-2*pi*k/N) for forward FFT */
} FlrFftTables;

static inline void flr_fft_tables_init(FlrFftTables *tbl) {
    for (uint32_t i = 0u; i < FLR_FFT_N; ++i) {
        uint32_t x = i;
        uint32_t r = 0u;
        for (uint32_t b = 0u; b < FLR_FFT_LOG2; ++b) {
            r = (r << 1) | (x & 1u);
            x >>= 1;
        }
        tbl->bitrev[i] = (uint8_t)r;
    }
    for (uint32_t k = 0u; k < FLR_FFT_N / 2u; ++k) {
        float ang = -FLR_TWO_PI * (float)k * (1.0f / (float)FLR_FFT_N);
        float s, c;
        flr_sincosf(ang, &s, &c);
        tbl->tw_cos[k] = c;
        tbl->tw_sin[k] = s;
    }
}

/* In-place 1D 256-point Radix-2 Cooley-Tukey FFT on contiguous arrays.
 * inverse == 0: forward DFT (twiddle e^{-i*2*pi*k/N}).
 * inverse != 0: inverse DFT (conjugate twiddle e^{+i*2*pi*k/N}, scaled by 1/256). */
static inline void flr_fft1d_256(float *re, float *im,
                                 const FlrFftTables *tbl, int inverse) {
    /* Bit-reversal permutation */
    for (uint32_t i = 0u; i < FLR_FFT_N; ++i) {
        uint32_t j = tbl->bitrev[i];
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }

    /* Stage 1 (m=2, half=1, twiddle == 1+0i): pure add/sub fast path */
    for (uint32_t k = 0u; k < FLR_FFT_N; k += 2u) {
        float ar = re[k],     ai = im[k];
        float br = re[k + 1u], bi = im[k + 1u];
        re[k]      = ar + br;
        im[k]      = ai + bi;
        re[k + 1u] = ar - br;
        im[k + 1u] = ai - bi;
    }

    /* Stage 2 (m=4, half=2, twiddles 1 and +-i): multiplication-free fast path */
    if (!inverse) {
        for (uint32_t k = 0u; k < FLR_FFT_N; k += 4u) {
            float r0 = re[k],      i0 = im[k];
            float r1 = re[k + 1u], i1 = im[k + 1u];
            float r2 = re[k + 2u], i2 = im[k + 2u];
            float r3 = re[k + 3u], i3 = im[k + 3u];
            /* j=0: w = 1 */
            re[k]      = r0 + r2;
            im[k]      = i0 + i2;
            re[k + 2u] = r0 - r2;
            im[k + 2u] = i0 - i2;
            /* j=1: w = -i => w*(r3 + i*i3) = i3 - i*r3 */
            re[k + 1u] = r1 + i3;
            im[k + 1u] = i1 - r3;
            re[k + 3u] = r1 - i3;
            im[k + 3u] = i1 + r3;
        }
    } else {
        for (uint32_t k = 0u; k < FLR_FFT_N; k += 4u) {
            float r0 = re[k],      i0 = im[k];
            float r1 = re[k + 1u], i1 = im[k + 1u];
            float r2 = re[k + 2u], i2 = im[k + 2u];
            float r3 = re[k + 3u], i3 = im[k + 3u];
            re[k]      = r0 + r2;
            im[k]      = i0 + i2;
            re[k + 2u] = r0 - r2;
            im[k + 2u] = i0 - i2;
            /* j=1: w = +i => w*(r3 + i*i3) = -i3 + i*r3 */
            re[k + 1u] = r1 - i3;
            im[k + 1u] = i1 + r3;
            re[k + 3u] = r1 + i3;
            im[k + 3u] = i1 - r3;
        }
    }

    /* Stages 3..8 (m = 8, 16, 32, 64, 128, 256) */
    for (uint32_t stage = 3u; stage <= FLR_FFT_LOG2; ++stage) {
        uint32_t m = 1u << stage;
        uint32_t half = m >> 1;
        uint32_t step = FLR_FFT_N >> stage;
        for (uint32_t k = 0u; k < FLR_FFT_N; k += m) {
            uint32_t tw_idx = 0u;
            for (uint32_t j = 0u; j < half; ++j) {
                float wr = tbl->tw_cos[tw_idx];
                float wi = inverse ? -tbl->tw_sin[tw_idx] : tbl->tw_sin[tw_idx];
                tw_idx += step;

                uint32_t i0 = k + j;
                uint32_t i1 = i0 + half;
                float ur = re[i0], ui = im[i0];
                float vr = re[i1], vi = im[i1];
                float tr = wr * vr - wi * vi;
                float ti = wr * vi + wi * vr;
                re[i0] = ur + tr;
                im[i0] = ui + ti;
                re[i1] = ur - tr;
                im[i1] = ui - ti;
            }
        }
    }

    if (inverse) {
        const float inv_n = 1.0f / (float)FLR_FFT_N;
        for (uint32_t i = 0u; i < FLR_FFT_N; ++i) {
            re[i] *= inv_n;
            im[i] *= inv_n;
        }
    }
}

/* 16x16 cache-blocked in-place transpose of a 256x256 float matrix */
static inline void flr_transpose_256(float *mat) {
    const uint32_t B = 16u;
    for (uint32_t by = 0u; by < FLR_FFT_N; by += B) {
        /* Diagonal block */
        for (uint32_t y = by; y < by + B; ++y) {
            uint32_t row_y = y * FLR_FFT_N;
            for (uint32_t x = y + 1u; x < by + B; ++x) {
                float t = mat[row_y + x];
                mat[row_y + x] = mat[x * FLR_FFT_N + y];
                mat[x * FLR_FFT_N + y] = t;
            }
        }
        /* Upper off-diagonal blocks */
        for (uint32_t bx = by + B; bx < FLR_FFT_N; bx += B) {
            for (uint32_t y = by; y < by + B; ++y) {
                uint32_t row_y = y * FLR_FFT_N;
                for (uint32_t x = bx; x < bx + B; ++x) {
                    float t = mat[row_y + x];
                    mat[row_y + x] = mat[x * FLR_FFT_N + y];
                    mat[x * FLR_FFT_N + y] = t;
                }
            }
        }
    }
}

/* In-place 2D 256x256 Forward FFT leaving spectrum in TRANSPOSED layout
 * (row u = horizontal freq u, col v = vertical freq v). Saves 2 full matrix
 * transposes per forward+multiply+inverse convolution cycle! */
static inline void flr_fft2d_fwd_t_256(float *re, float *im,
                                       const FlrFftTables *tbl) {
    for (uint32_t y = 0u; y < FLR_FFT_N; ++y) {
        uint32_t off = y * FLR_FFT_N;
        flr_fft1d_256(re + off, im + off, tbl, 0);
    }
    flr_transpose_256(re);
    flr_transpose_256(im);
    for (uint32_t u = 0u; u < FLR_FFT_N; ++u) {
        uint32_t off = u * FLR_FFT_N;
        flr_fft1d_256(re + off, im + off, tbl, 0);
    }
}

/* In-place 2D 256x256 Inverse FFT consuming TRANSPOSED spectrum and returning
 * spatial-domain result in standard row-major layout (row y, col x). */
static inline void flr_fft2d_inv_t_256(float *re, float *im,
                                       const FlrFftTables *tbl) {
    for (uint32_t u = 0u; u < FLR_FFT_N; ++u) {
        uint32_t off = u * FLR_FFT_N;
        flr_fft1d_256(re + off, im + off, tbl, 1);
    }
    flr_transpose_256(re);
    flr_transpose_256(im);
    for (uint32_t y = 0u; y < FLR_FFT_N; ++y) {
        uint32_t off = y * FLR_FFT_N;
        flr_fft1d_256(re + off, im + off, tbl, 1);
    }
}

/* Extract purely real Hermitian half-spectrum (u = 0..128, v = 0..255) from a
 * transposed forward-transformed centrosymmetric PSF in re[256*256]. */
static inline void flr_fft2d_pack_psf_real_t(const float *re_t, float *psf_hat_t) {
    const uint32_t count = FLR_FFT_HALF * FLR_FFT_N; /* First 129 contiguous rows! */
    for (uint32_t i = 0u; i < count; ++i)
        psf_hat_t[i] = re_t[i];
}

/* Multiply transposed 2D complex spectrum (re_t, im_t) in-place by real
 * Hermitian half-spectrum psf_hat_t (stored as u=0..128 contiguous rows of 256).
 * Exploits H(u, v) = H((N - u) & 255, (N - v) & 255) for arbitrary PSF rotation! */
static inline void flr_fft2d_mul_psf_real_t(float *re_t, float *im_t,
                                            const float *psf_hat_t) {
    /* Lower half u = 0..128: 100% contiguous SIMD-friendly multiply */
    const uint32_t lo_count = FLR_FFT_HALF * FLR_FFT_N;
    for (uint32_t i = 0u; i < lo_count; ++i) {
        float h = psf_hat_t[i];
        re_t[i] *= h;
        im_t[i] *= h;
    }
    /* Upper half u = 129..255: exact Hermitian mirror H(256 - u, (256 - v) & 255) */
    for (uint32_t u = FLR_FFT_HALF; u < FLR_FFT_N; ++u) {
        uint32_t u_mir = FLR_FFT_N - u;
        float *rr = re_t + u * FLR_FFT_N;
        float *ri = im_t + u * FLR_FFT_N;
        const float *hm = psf_hat_t + u_mir * FLR_FFT_N;

        /* v = 0 maps to v_mir = 0 */
        float h0 = hm[0];
        rr[0] *= h0;
        ri[0] *= h0;
        /* v = 1..255 maps to v_mir = 256 - v */
        for (uint32_t v = 1u; v < FLR_FFT_N; ++v) {
            float h = hm[FLR_FFT_N - v];
            rr[v] *= h;
            ri[v] *= h;
        }
    }
}

#endif /* FLARE_FFT_H */
