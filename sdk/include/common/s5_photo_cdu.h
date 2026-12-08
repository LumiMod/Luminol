#ifndef S5_COMMON_PHOTO_CDU_H
#define S5_COMMON_PHOTO_CDU_H

/* ============================================================================
 * Panasonic Lumix DC-S5 (MC801 V2.9) Public Photo Processing Pipeline SDK (v2)
 * Header-only, freestanding, Zero-FPU, Zero-libc, -mno-unaligned-access safe.
 * Compiles cleanly for both ARMv7-A (.s5p plugins) and host tests (-DS5_HOST_TEST).
 *
 * Plan-Once / Execute-Tight architecture (0% overhead inside NEON/SMP pixel loops):
 *   1. Still-Pipeline Hardware DAG Serialization (0x065406CA / 0x065406A4):
 *      Forces MPF/Postview Resizer stages (kind==1) sharing the same physical Main YUV
 *      buffer to complete BEFORE CDU stages (kind==4/5) bake Main YUV in place, with
 *      cycle-free transitive reachability verification.
 *   2. Dual-Channel CDU Ticket Lock (CH 0 @ 0x06890C2C, CH 1 @ 0x063BE8D0):
 *      Fair RTOS-yielding ticket lock serializing concurrent burst tasks.
 *   3. MC801 MMU Bank-0 / Bank-1 Physical -> CPU VA Translation & Tight-Pack Clamp:
 *      Verified against 03_program.bin @ 0x06FF11B0 & 0x0654A778 zero-padding boundary.
 *   4. 8-Slot Cross-Channel LRU Exact-Once Pass Planner (Rate-Control "Gray Bottom" Fix):
 *      - Uses ONLY param+0x74 == 0xFFFFFFFF (unlimited dummy bitstream) for hw_is_est
 *        (param+0x58 bit-19 size-limit enable is ALSO set on final encodes!).
 *      - Never wipes history on interleaved 160x120 EXIF thumbnails or MPF previews.
 *      - Recognizes V2.9 MCU-8 up (0x0654B760) & MCU-8 down (0x06541D46) decimated
 *        views (stride * k, k in 2..8, stride <= 65408), guards against multi-step
 *        decimated collisions via baked_step, and emits non-overlapping remainder slices
 *        (ph=1..k-1 + phase-0 tail) with exact physical row & 2x2 Bayer parity metadata.
 *      - Single-DSB batched 4-point FNV-1a row-0 fingerprint distinguishes reused DRAM
 *        pool frames from retries.
 *
 * See docs/PHOTO_PIPELINE_GUIDE.md for full firmware evidence and design patterns.
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_bits.h"

/* Verified DC-S5 V2.9 (03_program.bin) Hardware JPEG (CDU), Still DAG & Photo Style VAs */
#define S5_VA_CDU_ENC_CALL_A    0x0677A6E6u /* BL 0x068243C0 (Path A) */
#define S5_VA_CDU_ENC_CALL_B    0x06890D38u /* BL 0x068243C0 (Path B, primary still path) */
#define S5_VA_CDU_ENC_TARGET    0x068243C0u /* Stock CDU JPEG encoder entry */
#define S5_VA_DAG_BUILD_NORMAL  0x065406CAu /* BL 0x0653F322 inside 0x0654065E (still DAG A) */
#define S5_VA_DAG_BUILD_ALT     0x065406A4u /* BL 0x0653FD8C inside 0x0654065E (still DAG D) */
#define S5_VA_PHOTO_STYLE       0x08CC1864u /* Live camera Photo Style enum byte */

#define S5_CDU_PREV_SLOTS       8u          /* Cross-channel LRU (CH 0/1 x 4 queued jobs in 0x06716660) */
#define S5_CDU_MAX_STRIDE       65408u      /* Max 128B-aligned uint16_t (24MP k=3 -> 18048 .. 8192 k=7) */
#define S5_CDU_MAX_SLICES       S5_PHOTO_MAX_SLICES /* Max 7 remainder phases (k<=8) + 1 phase-0 tail slice */
#define S5_DAG_MAX_STAGES       32u         /* Max hardware stages in still DAG bitmask */

/* Stock DC-S5 V2.90 XL 3:2 High Resolution JPEG layout after fusion. */
#define S5_CDU_96MP_WIDTH       12000u
#define S5_CDU_96MP_HEIGHT      8000u
#define S5_CDU_96MP_PITCH       14592u
#define S5_CDU_HIGHRES_EST_STEP 3u
#define S5_CDU_REGULAR_MAX_WIDTH 8192u
#define S5_CDU_REGULAR_MAX_HEIGHT 6144u
#define S5_CDU_REGULAR_PLANE_BYTES (64u * 1024u * 1024u)

typedef uint32_t (*s5_cdu_enc_fn)(void *param);
typedef void     (*s5_dag_build_fn)(void *ctx, uint32_t *out_count);

/* ----------------------------------------------------------------------------
 * Photo Style Classification Helpers (0x08CC1864)
 * ---------------------------------------------------------------------------- */

static inline uint8_t s5_photo_style_read(void) {
#ifdef S5_HOST_TEST
    return 0u;
#else
    return *(const volatile uint8_t *)(uintptr_t)S5_VA_PHOTO_STYLE;
#endif
}

static inline int s5_photo_style_is_vlog(uint8_t ps) {
    return (ps == 0x0Au || ps == 0x0Bu);
}

static inline int s5_photo_style_is_hlg(uint8_t ps) {
    /* 0x0C = Like2100(HLG) video/still; 0x11..0x1B = HLG Photo styles */
    return (ps == 0x0Cu || (ps >= 0x11u && ps <= 0x1Bu));
}

static inline int s5_photo_style_is_lut_custom(uint8_t ps) {
    return (ps >= 0x1Eu && ps <= 0x27u);
}

static inline int s5_photo_style_matches_lut(uint8_t ps, int all_styles) {
    return all_styles || s5_photo_style_is_vlog(ps) || s5_photo_style_is_lut_custom(ps);
}

/* ----------------------------------------------------------------------------
 * Fair Ticket Lock for Concurrent CH 0 / CH 1 CDU Tasks
 * ---------------------------------------------------------------------------- */

typedef struct {
    volatile uint32_t next;
    volatile uint32_t now;
} S5CduLock;

static inline void s5_cdu_lock_acquire(S5CduLock *lk, const S5CoreApi *api) {
    if (!lk) return;
    uint32_t my_ticket = s5_atomic_fetch_add_u32(&lk->next, 1u);
    uint32_t spins = 0u;
    while (lk->now != my_ticket) {
        if (++spins < 1024u) {
            s5_cpu_yield();
        } else {
            if (api && api->yield_ms)
                api->yield_ms(1u);
            spins = 0u;
        }
    }
    s5_dmb_sy();
}

static inline void s5_cdu_lock_release(S5CduLock *lk) {
    if (!lk) return;
    s5_dmb_sy();
    lk->now = lk->now + 1u;
    s5_dsb_sy();
}

/* ----------------------------------------------------------------------------
 * Still-Pipeline Hardware Stage DAG Serialization (0x065406CA / 0x065406A4)
 *
 * Verified DC-S5 V2.9 03_program.bin:
 *   Both DAG builders schedule CDU Estimate/Final stages (kind==4/5) and MPF/postview
 *   Resizer stages (kind==1) reading the SAME physical Main YUV buffer (src_desc+0x08)
 *   WITHOUT a dependency edge between them. Adding (1u << r) to stage[e].dep_mask
 *   (cycle-free via transitive reachability) forces Resizer r to finish on 100% pristine
 *   unbaked Main YUV BEFORE CDU stage e modifies Main YUV in place!
 * ---------------------------------------------------------------------------- */

/* Pure graph core (host-testable on 64-bit, zero overhead inlined on ARMv7).
 * Mutates dep_arr[e] in place and returns the number of new edges added. */
static inline uint32_t s5_still_dag_add_edges(uint32_t *dep_arr,
                                              const uint8_t *kind_arr,
                                              const uint32_t *y_arr,
                                              uint32_t count) {
    if (!dep_arr || !kind_arr || !y_arr || count < 2u || count > S5_DAG_MAX_STAGES)
        return 0u;

    uint32_t added = 0u;
    for (uint32_t e = 0u; e < count; ++e) {
        if ((kind_arr[e] != 4u && kind_arr[e] != 5u) || y_arr[e] == 0u)
            continue;
        for (uint32_t r = 0u; r < count; ++r) {
            if (r == e || kind_arr[r] != 1u || y_arr[r] != y_arr[e])
                continue;
            if ((dep_arr[e] & (1u << r)) != 0u)
                continue;
            uint32_t reach = dep_arr[r];
            for (uint32_t iter = 0u; iter < count; ++iter) {
                uint32_t prev = reach;
                for (uint32_t k = 0u; k < count; ++k) {
                    if ((reach & (1u << k)) != 0u)
                        reach |= dep_arr[k];
                }
                if (reach == prev)
                    break;
            }
            if ((reach & (1u << e)) != 0u)
                continue;
            dep_arr[e] |= (1u << r);
            added++;
        }
    }
    return added;
}

/* Stable Kahn topological sort enforcing the DC-S5 0x063FD3B8 single-pass forward-scan
 * invariant (every bit b in stage[i].dep_mask MUST satisfy b < i).
 * Preserves original relative order of all unconstrained stages.
 * Returns:
 *   0 = cyclic / invalid (dep_arr left untouched)
 *   1 = reordered (out_new_to_old / out_old_to_new populated, dep_arr remapped to new indices)
 *   2 = already strictly topologically ordered (identity permutation, no stage moves needed) */
static __attribute__((unused, noinline)) int s5_still_dag_topo_order(
    uint32_t *dep_arr, uint32_t count,
    uint8_t out_new_to_old[S5_DAG_MAX_STAGES],
    uint8_t out_old_to_new[S5_DAG_MAX_STAGES]) {
    if (!dep_arr || !out_new_to_old || !out_old_to_new ||
        count < 1u || count > S5_DAG_MAX_STAGES)
        return 0;

    int already_ok = 1;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t allowed = (i == 0u) ? 0u : ((1u << i) - 1u);
        if ((dep_arr[i] & ~allowed) != 0u) {
            already_ok = 0;
            break;
        }
    }
    if (already_ok) {
        for (uint32_t i = 0u; i < count; ++i) {
            out_new_to_old[i] = (uint8_t)i;
            out_old_to_new[i] = (uint8_t)i;
        }
        return 2;
    }

    uint32_t valid_mask = (count == 32u) ? 0xFFFFFFFFu : ((1u << count) - 1u);
    uint32_t placed     = 0u;

    for (uint32_t new_i = 0u; new_i < count; ++new_i) {
        int32_t pick = -1;
        for (uint32_t u = 0u; u < count; ++u) {
            if ((placed & (1u << u)) != 0u)
                continue;
            if (((dep_arr[u] & valid_mask) & ~placed) == 0u) {
                pick = (int32_t)u;
                break;
            }
        }
        if (pick < 0)
            return 0;
        out_new_to_old[new_i] = (uint8_t)pick;
        out_old_to_new[pick]  = (uint8_t)new_i;
        placed |= (1u << (uint32_t)pick);
    }

    uint32_t new_dep[S5_DAG_MAX_STAGES];
    for (uint32_t new_i = 0u; new_i < count; ++new_i) {
        uint32_t old_m    = dep_arr[out_new_to_old[new_i]];
        uint32_t remapped = old_m & ~valid_mask;
        for (uint32_t b = 0u; b < count; ++b) {
            if ((old_m & (1u << b)) != 0u)
                remapped |= (1u << out_old_to_new[b]);
        }
        new_dep[new_i] = remapped;
    }
    for (uint32_t i = 0u; i < count; ++i)
        dep_arr[i] = new_dep[i];

    return 1;
}

/* Firmware post-hook adapter for BL 0x0653F322 (@ 0x065406CA) and BL 0x0653FD8C (@ 0x065406A4).
 * Enforces cycle-free Resizer->CDU edges AND stable topological reordering so 0x063FD3B8's
 * single-pass forward scan never deadlocks on forward dependency bits (b > i). */
static inline uint32_t s5_still_dag_serialize_cdu(void *ctx, uint32_t *out_count) {
    if (!ctx || !out_count)
        return 0u;
    uint32_t count = *out_count;
    if (count < 2u || count > S5_DAG_MAX_STAGES)
        return 0u;

    uint32_t stages_va = s5_rd_u32le((const uint8_t *)ctx + 0x14u);
    if (stages_va < 0x06000000u || (stages_va & 3u) != 0u)
        return 0u;

    uint8_t *stages = (uint8_t *)(uintptr_t)stages_va;
    uint8_t  kind_arr[S5_DAG_MAX_STAGES];
    uint32_t y_arr[S5_DAG_MAX_STAGES];
    uint32_t dep_arr[S5_DAG_MAX_STAGES];
    uint32_t pair_mask = 0u;

    for (uint32_t i = 0u; i < count; ++i) {
        const uint8_t *st = stages + i * 0xE0u;
        dep_arr[i] = *(const uint32_t *)(st + 0x0Cu);
        uint32_t k = *(const uint32_t *)(st + 0x10u);
        kind_arr[i] = (k <= 255u) ? (uint8_t)k : 0xFFu;
        if (k == 1u && st[0x2Eu] != 0u && (i + 1u) < count)
            pair_mask |= (1u << i);
        uint32_t y  = 0u;
        if (k == 1u || k == 4u || k == 5u) {
            uint32_t desc_va = *(const uint32_t *)(st + 0xCCu);
            if (desc_va >= 0x06000000u && (desc_va & 3u) == 0u) {
                if (*(const uint32_t *)(uintptr_t)desc_va != 0u)
                    y = *(const uint32_t *)(uintptr_t)(desc_va + 0x08u) & 0x7FFFFFFFu;
            }
        }
        y_arr[i] = y;
    }

    uint32_t added = s5_still_dag_add_edges(dep_arr, kind_arr, y_arr, count);
    if (added == 0u)
        return 0u;

    /* Keep paired Resizers (r, r+1 per 0x06406EA6) together ahead of CDU stage e */
    if (pair_mask != 0u) {
        for (uint32_t e = 0u; e < count; ++e) {
            if (kind_arr[e] != 4u && kind_arr[e] != 5u)
                continue;
            for (uint32_t r = 0u; (r + 1u) < count; ++r) {
                if ((pair_mask & (1u << r)) == 0u || (dep_arr[e] & (1u << r)) == 0u)
                    continue;
                uint32_t r2 = r + 1u;
                if (r2 == e || (dep_arr[e] & (1u << r2)) != 0u)
                    continue;
                uint32_t reach = dep_arr[r2];
                for (uint32_t iter = 0u; iter < count; ++iter) {
                    uint32_t prev = reach;
                    for (uint32_t k = 0u; k < count; ++k) {
                        if ((reach & (1u << k)) != 0u)
                            reach |= dep_arr[k];
                    }
                    if (reach == prev)
                        break;
                }
                if ((reach & (1u << e)) == 0u)
                    dep_arr[e] |= (1u << r2);
            }
        }
    }

    uint8_t new_to_old[S5_DAG_MAX_STAGES];
    uint8_t old_to_new[S5_DAG_MAX_STAGES];
    int ord = s5_still_dag_topo_order(dep_arr, count, new_to_old, old_to_new);
    if (ord == 0)
        return 0u;

    if (ord == 2) {
        for (uint32_t e = 0u; e < count; ++e) {
            if (kind_arr[e] == 4u || kind_arr[e] == 5u)
                *(uint32_t *)(stages + e * 0xE0u + 0x0Cu) = dep_arr[e];
        }
        return added;
    }

    /* Zero-extra-stack in-place word-wise cycle permutation of 0xE0-byte stages */
    uint32_t visited = 0u;
    for (uint32_t start = 0u; start < count; ++start) {
        if ((visited & (1u << start)) != 0u)
            continue;
        if ((uint32_t)new_to_old[start] == start) {
            visited |= (1u << start);
            continue;
        }
        for (uint32_t w = 0u; w < (0xE0u / 4u); ++w) {
            uint32_t cur   = start;
            uint32_t saved = ((uint32_t *)(stages + cur * 0xE0u))[w];
            for (;;) {
                uint32_t src = (uint32_t)new_to_old[cur];
                if (src == start) {
                    ((uint32_t *)(stages + cur * 0xE0u))[w] = saved;
                    break;
                }
                ((uint32_t *)(stages + cur * 0xE0u))[w] =
                    ((uint32_t *)(stages + src * 0xE0u))[w];
                cur = src;
            }
        }
        uint32_t cur = start;
        do {
            visited |= (1u << cur);
            cur = (uint32_t)new_to_old[cur];
        } while (cur != start);
    }

    for (uint32_t i = 0u; i < count; ++i)
        *(uint32_t *)(stages + i * 0xE0u + 0x0Cu) = dep_arr[i];

    /* Remap ctx->cfg stage-index references (0x1F0..0x208) used by 0x06542C5A / 0x0654284C / 0x0654090C */
    uint32_t cfg_va = s5_rd_u32le((const uint8_t *)ctx + 0x24u);
    if (cfg_va >= 0x06000000u && (cfg_va & 3u) == 0u) {
        for (uint32_t off = 0x1F0u; off <= 0x208u; off += 4u) {
            uint32_t old_idx = *(const uint32_t *)(uintptr_t)(cfg_va + off);
            if (old_idx < count && (uint32_t)old_to_new[old_idx] != old_idx)
                *(uint32_t *)(uintptr_t)(cfg_va + off) = (uint32_t)old_to_new[old_idx];
        }
    }
    return added;
}

/* ----------------------------------------------------------------------------
 * Milbeaut / DC-S5 DRAM Physical -> CPU Virtual Address Translation & Cache Helpers
 *
 * Verified MC801 kernel MMU table @ 0x06FF11B0:
 *   Bank 0: phys 0x00000000..0x3FFFFFFF -> cached 0x00000000..0x3FFFFFFF, uncached +0x80000000
 *   Bank 1: phys 0x40000000..0x7FFFFFFF -> cached UNMAPPED,               uncached +0x80000000
 * Excludes < 0x06000000 (vectors/OS/MMIO) and requires 32-byte DMA alignment.
 * ---------------------------------------------------------------------------- */

static inline uint32_t s5_cdu_addr_to_cpu_va_limit(uint32_t addr, uint32_t bytes,
                                                   uint32_t max_bytes, int *out_cached) {
    if (out_cached) *out_cached = 0;
    if (bytes == 0u || bytes > max_bytes || (addr & 31u))
        return 0u;
    if (addr >= 0x06000000u && addr < 0x40000000u && addr <= 0x40000000u - bytes) {
        if (out_cached) *out_cached = 1;
        return addr;
    }
    if (addr >= 0x40000000u && addr < 0x80000000u && addr <= 0x80000000u - bytes) {
        if (out_cached) *out_cached = 0;
        return addr + 0x80000000u;
    }
    if (addr >= 0x86000000u && addr < 0xC0000000u && addr <= 0xC0000000u - bytes) {
        if (out_cached) *out_cached = 1;
        return addr - 0x80000000u;
    }
    if (addr >= 0xC0000000u && addr <= 0xFFFFFFFFu - bytes) {
        if (out_cached) *out_cached = 0;
        return addr;
    }
    return 0u;
}

static inline uint32_t s5_cdu_addr_to_cpu_va(uint32_t addr, uint32_t bytes, int *out_cached) {
    return s5_cdu_addr_to_cpu_va_limit(addr, bytes, S5_CDU_REGULAR_PLANE_BYTES, out_cached);
}

/* High Resolution JPEG can use either image bank. Bank 1 needs its uncached alias. */
static inline uint32_t s5_cdu_highres_plane_va(uint32_t addr, uint32_t full_bytes,
                                               int *out_cached) {
    uint32_t phys = addr & 0x7FFFFFFFu;
    if (phys < 0x10000000u)
        return 0u;
    return s5_cdu_addr_to_cpu_va_limit(phys, full_bytes, full_bytes, out_cached);
}

/* Row/strip L1-hot cache maintenance helpers (auto no-op on Bank 1 Uncached) */
static inline void s5_cdu_row_inv(const S5CoreApi *api,
                                  uint32_t y_row_va, uint32_t c_row_va, uint32_t span,
                                  int y_cached, int c_cached) {
    if (!api || !api->dcache_clean_inv) return;
    if (y_cached) api->dcache_clean_inv(y_row_va, span);
    if (c_cached) api->dcache_clean_inv(c_row_va, span);
    if (y_cached || c_cached) s5_dsb_sy();
}

static inline void s5_cdu_row_clean(const S5CoreApi *api,
                                    uint32_t y_row_va, uint32_t c_row_va, uint32_t span,
                                    int y_cached, int c_cached) {
    if (!api || !api->dcache_clean) return;
    if (y_cached) api->dcache_clean(y_row_va, span);
    if (c_cached) api->dcache_clean(c_row_va, span);
}

/* ----------------------------------------------------------------------------
 * CDU Parameter Decoding, Geometry Validation & Tight-Pack MCU-8 Clamping
 * ---------------------------------------------------------------------------- */

typedef enum {
    S5_CDU_MAP_OK       = 0,
    S5_CDU_MAP_ERR_GEOM = 3, /* Non-still / packed / unsupported geometry (e.g. 160x120 thumb) */
    S5_CDU_MAP_ERR_ADDR = 4, /* Invalid DRAM range or overlapping Y/C planes */
} S5CduMapStatus;

typedef struct {
    uint32_t ch;
    uint32_t y_addr;
    uint32_t c_addr;
    uint32_t w;
    uint32_t h;
    uint32_t y_stride;   /* 128B-aligned */
    uint32_t c_stride;   /* 128B-aligned */
    uint32_t packed;
    uint32_t fmt_44;
    uint32_t fmt_48;     /* 0 = NV12 (4:2:0), non-zero = NV16 (4:2:2) */
    uint32_t dual_4c;
    uint32_t size_limit; /* param+0x58: CDU HW bit-19 size-limit enable (ALSO set on final!) */
    uint32_t max_bytes;  /* param+0x74: 0xFFFFFFFF uniquely tags HW estimate pass */
    uint32_t nat_stride; /* Native stride of the regular or XL buffer */
    uint32_t est_k;      /* 1 = full/unknown, 2..8 = exact decimated stride multiple */
    uint8_t  hw_is_est;  /* param+0x74 == 0xFFFFFFFF ONLY */
    uint8_t  decimated;  /* y_stride >= 2*nat_stride && c_stride >= 2*nat_stride */
    uint8_t  is_est;     /* hw_is_est || decimated */
    uint8_t  is_nv16;    /* fmt_48 != 0 */
    uint8_t  hires_step; /* 0 = regular or unsupported; 1/3 = matching High Resolution job */
    uint8_t  hires_flags; /* S5_PHOTO_FLAG_* required for this layout */
    uint16_t hires_height; /* Physical height of the full JPEG */
} S5CduRawInfo;

typedef struct {
    S5CduRawInfo raw;
    uint32_t y_va;
    uint32_t c_va;
    uint32_t bake_h;     /* Possibly MCU-8 tight-pack clamped height for Pass 1 */
    uint32_t c_h;
    uint32_t row_span;   /* (w + 31) & ~31 */
    uint32_t y_bytes;
    uint32_t c_bytes;
    int      y_cached;
    int      c_cached;
} S5CduFrame;

typedef struct {
    uint16_t width;
    uint16_t height;
    uint16_t pitch;
    uint8_t flags;
} S5CduHighresLayout;

/* NV16 layouts observed on DC-S5 V2.90 after the eight-frame merge. */
static const S5CduHighresLayout s5_cdu_highres_layouts[] = {
    { S5_CDU_96MP_WIDTH, S5_CDU_96MP_HEIGHT, S5_CDU_96MP_PITCH, S5_PHOTO_FLAG_96MP_JPEG },
    { 8000u, 8000u, 10496u, S5_PHOTO_FLAG_HIGHRES_JPEG }, /* 1:1 XL */
    { 10656u, 8000u, 14592u, S5_PHOTO_FLAG_HIGHRES_JPEG }, /* 4:3 XL */
    { 12000u, 6736u, 14592u, S5_PHOTO_FLAG_HIGHRES_JPEG }, /* 16:9 XL */
    { 7552u, 5662u, 10496u, S5_PHOTO_FLAG_HIGHRES_JPEG }, /* 4:3 LL observed height */
    { 7552u, 5664u, 10496u, S5_PHOTO_FLAG_HIGHRES_JPEG }, /* 4:3 LL nominal height */
    { 8496u, 4784u, 10496u, S5_PHOTO_FLAG_HIGHRES_JPEG }, /* 16:9 LL */
    { 5664u, 5664u, 6400u, S5_PHOTO_FLAG_HIGHRES_JPEG }, /* 1:1 LL */
};

static inline void s5_cdu_match_highres(S5CduRawInfo *raw, uint32_t allowed_flags) {
    raw->hires_step   = 0u;
    raw->hires_flags  = 0u;
    raw->hires_height = 0u;
    raw->nat_stride   = (raw->w + 127u) & ~127u;
    if (!allowed_flags || raw->ch > 1u || raw->packed != 0u ||
        raw->fmt_44 != 1u || raw->fmt_48 != 1u || raw->dual_4c != 0u ||
        raw->y_stride != raw->c_stride)
        return;

    uint32_t step = raw->hw_is_est ? S5_CDU_HIGHRES_EST_STEP : 1u;
    for (uint32_t i = 0u; i < sizeof(s5_cdu_highres_layouts) / sizeof(s5_cdu_highres_layouts[0]); ++i) {
        const S5CduHighresLayout *layout = &s5_cdu_highres_layouts[i];
        if ((layout->flags & allowed_flags) == 0u || raw->w != layout->width ||
            raw->y_stride != layout->pitch * step)
            continue;
        if (raw->hw_is_est) {
            uint32_t est_rows = layout->height / step;
            if (raw->h != ((est_rows + 7u) & ~7u) && raw->h != (est_rows & ~7u))
                continue;
        } else if (raw->h != layout->height) {
            continue;
        }
        raw->hires_step   = (uint8_t)step;
        raw->hires_flags  = layout->flags;
        raw->hires_height = layout->height;
        raw->nat_stride   = layout->pitch;
        return;
    }
}

static inline void s5_cdu_decode_raw_for_effects(const void *param, S5CduRawInfo *out,
                                                 uint32_t highres_flags) {
    const uint8_t *p = (const uint8_t *)param;
    out->ch         = s5_rd_u32le(p + 0x00u);
    out->y_addr     = s5_rd_u32le(p + 0x04u);
    out->c_addr     = s5_rd_u32le(p + 0x08u);
    out->w          = s5_rd_u32le(p + 0x20u);
    out->h          = s5_rd_u32le(p + 0x24u);
    out->y_stride   = (s5_rd_u32le(p + 0x28u) + 127u) & ~127u;
    out->c_stride   = (s5_rd_u32le(p + 0x2Cu) + 127u) & ~127u;
    out->packed     = s5_rd_u32le(p + 0x3Cu);
    out->fmt_44     = s5_rd_u32le(p + 0x44u);
    out->fmt_48     = s5_rd_u32le(p + 0x48u);
    out->dual_4c    = s5_rd_u32le(p + 0x4Cu);
    out->size_limit = s5_rd_u32le(p + 0x58u);
    out->max_bytes  = s5_rd_u32le(p + 0x74u);
    /* Verified 03_program.bin @ 0x0689011E..0x0689018A:
     * param+0x58 is CDU HW bit-19 size-limit enable, ALSO set on non-estimate final encodes
     * (e.g. 0x06890B54 case 2). ONLY param+0x74 == 0xFFFFFFFF uniquely identifies hardware
     * rate-control estimate passes (Mode 0 & Mode 3). */
    out->hw_is_est  = (uint8_t)(out->max_bytes == 0xFFFFFFFFu ? 1u : 0u);
    out->is_nv16    = (uint8_t)(out->fmt_48 != 0u ? 1u : 0u);
    s5_cdu_match_highres(out, highres_flags);
    out->decimated  = (uint8_t)((out->nat_stride > 0u &&
                                 out->y_stride >= 2u * out->nat_stride &&
                                 out->c_stride >= 2u * out->nat_stride) ? 1u : 0u);
    out->is_est     = (uint8_t)((out->hw_is_est || out->decimated) ? 1u : 0u);
    out->est_k      = 1u;
    if (out->decimated && (out->y_stride % out->nat_stride) == 0u) {
        uint32_t q = out->y_stride / out->nat_stride;
        if (q >= 2u && q <= 8u && out->c_stride == q * out->nat_stride)
            out->est_k = q;
    }
}

static inline void s5_cdu_decode_raw(const void *param, S5CduRawInfo *out) {
    s5_cdu_decode_raw_for_effects(param, out, S5_PHOTO_FLAG_96MP_JPEG);
}

/* Full NV16 plane span shared by the estimate and final encode. */
static inline uint32_t s5_cdu_highres_full_span(const S5CduRawInfo *raw) {
    return (raw->hires_height - 1u) * raw->nat_stride + ((raw->w + 31u) & ~31u);
}

static inline int s5_cdu_needs_highres_mapping(const S5CduRawInfo *raw) {
    return raw->hires_step != 0u &&
           (raw->w > S5_CDU_REGULAR_MAX_WIDTH || raw->hires_height > S5_CDU_REGULAR_MAX_HEIGHT ||
            s5_cdu_highres_full_span(raw) > S5_CDU_REGULAR_PLANE_BYTES);
}

static inline S5CduMapStatus s5_cdu_validate_and_map_hires(const S5CduRawInfo *raw,
                                                           uint32_t min_w, uint32_t min_h,
                                                           int allow_highres, S5CduFrame *out) {
    out->raw      = *raw;
    out->y_va     = 0u;
    out->c_va     = 0u;
    out->bake_h   = 0u;
    out->c_h      = 0u;
    out->row_span = 0u;
    out->y_bytes  = 0u;
    out->c_bytes  = 0u;
    out->y_cached = 0;
    out->c_cached = 0;

    int hires = allow_highres && raw->hires_step != 0u;
    uint32_t max_regular_h = S5_CDU_REGULAR_MAX_HEIGHT;
    /* A regular estimate must leave room for a final pass within the same height limit. */
    if (!hires && raw->decimated && raw->est_k > 1u)
        max_regular_h = ((max_regular_h / raw->est_k) + 7u) & ~7u;
    if (raw->packed != 0u || raw->w < min_w || (raw->w & 1u) || raw->h < min_h ||
        (!hires && (raw->w > S5_CDU_REGULAR_MAX_WIDTH || raw->h > max_regular_h)) ||
        (!raw->is_nv16 && (raw->h & 1u)) ||
        raw->y_stride < raw->w || raw->y_stride > S5_CDU_MAX_STRIDE ||
        raw->c_stride < raw->w || raw->c_stride > S5_CDU_MAX_STRIDE) {
        return S5_CDU_MAP_ERR_GEOM;
    }

    uint32_t bake_h   = raw->h;
    if (hires && raw->decimated) {
        /* MCU padding belongs to the encoder. Grade the real phase-0 rows only. */
        uint32_t rows = (raw->hires_height + raw->hires_step - 1u) / raw->hires_step;
        if (bake_h > rows)
            bake_h = rows;
    }
    uint32_t c_h      = raw->is_nv16 ? bake_h : (bake_h >> 1);
    uint32_t row_span = (raw->w + 31u) & ~31u;
    uint32_t y_bytes  = (bake_h - 1u) * raw->y_stride + row_span;
    uint32_t c_bytes  = (c_h - 1u) * raw->c_stride + row_span;

    int y_cached = 0, c_cached = 0;
    uint32_t y_va, c_va;
    uint32_t full_bytes = 0u;
    if (hires) {
        /* Validate the final image's full access range even on the first pass. */
        full_bytes = s5_cdu_highres_full_span(raw);
        y_va = s5_cdu_highres_plane_va(raw->y_addr, full_bytes, &y_cached);
        c_va = s5_cdu_highres_plane_va(raw->c_addr, full_bytes, &c_cached);
    } else {
        y_va = s5_cdu_addr_to_cpu_va(raw->y_addr, y_bytes, &y_cached);
        c_va = s5_cdu_addr_to_cpu_va(raw->c_addr, c_bytes, &c_cached);
    }

    /* If a decimated estimate pass rounded height UP to an 8-row MCU boundary past a tightly
     * packed Y plane (zero-padding fallback @ 0x0654A778), clamp bake_h strictly before c_va. */
    if (!hires && y_va != 0u && c_va != 0u && raw->decimated && raw->is_nv16 &&
        y_va < c_va && y_va + y_bytes > c_va && c_va > y_va + row_span) {
        uint32_t max_rows = ((c_va - y_va - row_span) / raw->y_stride) + 1u;
        if (max_rows < bake_h && max_rows >= min_h && (bake_h - max_rows) <= 16u) {
            bake_h  = max_rows;
            c_h     = bake_h;
            y_bytes = (bake_h - 1u) * raw->y_stride + row_span;
            c_bytes = (c_h - 1u) * raw->c_stride + row_span;
        }
    }

    out->y_va     = y_va;
    out->c_va     = c_va;
    out->bake_h   = bake_h;
    out->c_h      = c_h;
    out->row_span = row_span;
    out->y_bytes  = y_bytes;
    out->c_bytes  = c_bytes;
    out->y_cached = y_cached;
    out->c_cached = c_cached;

    /* Compare distances so the exclusive end of the last Bank 1 row cannot wrap. */
    uint32_t y_span = hires ? full_bytes : y_bytes;
    uint32_t c_span = hires ? full_bytes : c_bytes;
    if (y_va == 0u || c_va == 0u ||
        (y_va <= c_va ? c_va - y_va < y_span : y_va - c_va < c_span)) {
        return S5_CDU_MAP_ERR_ADDR;
    }
    return S5_CDU_MAP_OK;
}

static inline S5CduMapStatus s5_cdu_validate_and_map(const S5CduRawInfo *raw,
                                                     uint32_t min_w, uint32_t min_h,
                                                     S5CduFrame *out) {
    return s5_cdu_validate_and_map_hires(raw, min_w, min_h, 0, out);
}

/* ----------------------------------------------------------------------------
 * Rate-Control Decimated Estimate Matcher & Batched Single-DSB Row-0 Fingerprint
 * ---------------------------------------------------------------------------- */

/* Verified DC-S5 V2.9 03_program.bin:
 *   0x0654B760: est_h = ((fine_h / k) + 7) & ~7  (8-row MCU align up)
 *   0x06541D46: est_h = (fine_h / k) & ~7        (8-row MCU align down)
 * Accepting +-16 rows around fine_h / k covers floor, ceil, MCU-8, and MCU-16 rounding. */
static inline uint32_t s5_cdu_decimation_step(uint32_t coarse_ys, uint32_t coarse_cs, uint32_t coarse_h,
                                              uint32_t fine_ys, uint32_t fine_cs, uint32_t fine_h) {
    if (fine_ys == 0u || fine_cs == 0u || (coarse_ys % fine_ys) != 0u)
        return 0u;
    uint32_t k = coarse_ys / fine_ys;
    if (k < 2u || k > 8u || coarse_cs != k * fine_cs)
        return 0u;
    uint32_t base_h = fine_h / k;
    uint32_t lo_h   = (base_h > 16u) ? (base_h - 16u) : 1u;
    uint32_t hi_h   = ((fine_h + k - 1u) / k) + 16u;
    if (coarse_h < lo_h || coarse_h > hi_h)
        return 0u;
    return k;
}

/* Fast 4-point FNV-1a fingerprint across row 0 of Y and C (batched single DSB barrier).
 * IMPORTANT: For post-bake fingerprints, pass do_inv=0 if the plugin already invalidated &
 * wrote row 0, or do_inv=1 if the plugin only touched a sub-region (e.g. stamp-only mode)! */
static inline uint32_t s5_cdu_sample_row0_fp(const S5CoreApi *api,
                                             uint32_t y_va, uint32_t c_va, uint32_t w,
                                             int y_cached, int c_cached, int do_inv) {
    uint32_t max_off = (w >= 4u) ? ((w - 4u) & ~3u) : 0u;
    if (do_inv && (y_cached || c_cached) && api && api->dcache_clean_inv) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            uint32_t off = ((max_off * i) / 3u) & ~3u;
            if (y_cached) api->dcache_clean_inv((y_va + off) & ~31u, 32u);
            if (c_cached) api->dcache_clean_inv((c_va + off) & ~31u, 32u);
        }
        s5_dsb_sy();
    }
    uint32_t h = 0x811C9DC5u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t off = ((max_off * i) / 3u) & ~3u;
        h = (h ^ *(const volatile uint32_t *)(uintptr_t)(y_va + off)) * 0x01000193u;
        h = (h ^ *(const volatile uint32_t *)(uintptr_t)(c_va + off)) * 0x01000193u;
    }
    return h;
}

/* ----------------------------------------------------------------------------
 * 8-Slot Cross-Channel LRU Exact-Once Pass Planner
 *
 * Never wiped by interleaved 160x120 EXIF thumbnails or MPF previews, so burst
 * interleaving (up to 4 queued jobs/channel in 0x06716660) & rate-control retries
 * NEVER lose their Pass-1 record!
 * ---------------------------------------------------------------------------- */

typedef struct {
    uint32_t y_va;
    uint32_t c_va;
    uint32_t w;
    uint32_t h;          /* Param height as seen by CDU */
    uint32_t baked_h;    /* Actual rows baked on Pass 1 (after any MCU-8 tight-pack clamp) */
    uint32_t ys;
    uint32_t cs;
    uint32_t row0_fp;    /* Post-bake row-0 FNV-1a fingerprint */
    uint32_t cfg_gen;    /* Plugin settings generation counter */
    uint32_t seq;        /* Monotonic LRU access counter */
    uint8_t  is_est;     /* 1 if last pass was a rate-control estimate pass */
    uint8_t  baked_step; /* 1=full frame baked, 2..8=decimated phase-0 rows baked */
    uint8_t  pad[2];
} S5CduPrevState;

typedef struct {
    S5CduPrevState slots[S5_CDU_PREV_SLOTS];
    uint32_t       seq;
} S5CduTracker;

typedef enum {
    S5_CDU_ACT_SKIP_DUP       = 0, /* Retry or decimated replay of already-baked full frame */
    S5_CDU_ACT_SKIP_EST       = 1, /* Decimated estimate untouched (NV12 / !allow / k collision) */
    S5_CDU_ACT_BAKE_FULL      = 2, /* Normal single full-frame pass (1 slice) */
    S5_CDU_ACT_BAKE_EST       = 3, /* NV16 decimated estimate Pass 1 (1 strided slice, rows 0,k,2k..) */
    S5_CDU_ACT_BAKE_REMAINDER = 4, /* Full-frame Pass 2 after Pass 1 (phases 1..k-1 + phase-0 tail) */
} S5CduAction;

typedef S5PhotoSlice S5CduSlice;

typedef struct {
    S5CduAction action;
    int32_t     matched_slot;  /* -1 or LRU slot index matched for remainder pass */
    uint32_t    skip_step;     /* 0 unless BAKE_REMAINDER (k in 2..8) */
    uint32_t    est_k;         /* 1 unless BAKE_EST (k in 2..8) */
    uint32_t    phys_h;        /* Full physical frame height (fr->h for full/rem, bake_h*est_k for est) */
    uint32_t    slice_count;   /* Number of valid entries in slices[] (0..S5_CDU_MAX_SLICES) */
    S5CduSlice  slices[S5_CDU_MAX_SLICES];
} S5CduPlan;

typedef uint32_t (*s5_cdu_fp_fn)(void *ctx, int do_inv);

static inline void s5_cdu_tracker_reset(S5CduTracker *tr) {
    if (!tr) return;
    for (uint32_t i = 0u; i < S5_CDU_PREV_SLOTS; ++i)
        tr->slots[i].y_va = 0u;
    tr->seq = 0u;
}

static inline S5CduPrevState *s5_cdu_prev_alloc_slot(S5CduTracker *tr,
                                                     uint32_t y_va, uint32_t c_va) {
    S5CduPrevState *empty  = 0;
    S5CduPrevState *oldest = &tr->slots[0];
    for (uint32_t i = 0u; i < S5_CDU_PREV_SLOTS; ++i) {
        S5CduPrevState *ps = &tr->slots[i];
        if (ps->y_va == y_va && ps->c_va == c_va)
            return ps;
        if (ps->y_va == 0u && !empty)
            empty = ps;
        if (ps->y_va != 0u && (int32_t)(ps->seq - oldest->seq) < 0)
            oldest = ps;
    }
    return empty ? empty : oldest;
}

static inline void s5_cdu_plan_pass(S5CduTracker *tr,
                                    const S5CduFrame *fr,
                                    uint32_t cfg_gen,
                                    int allow_decimated_nv16,
                                    s5_cdu_fp_fn fp_fn,
                                    void *fp_ctx,
                                    S5CduPlan *plan) {
    plan->action       = S5_CDU_ACT_BAKE_FULL;
    plan->matched_slot = -1;
    plan->skip_step    = 0u;
    plan->est_k        = fr->raw.est_k;
    plan->phys_h       = fr->raw.h;
    plan->slice_count  = 0u;

    uint32_t skip_step    = 0u;
    uint32_t prev_baked_h = 0u;
    int32_t  matched_slot = -1;

    for (uint32_t m = 0u; m < S5_CDU_PREV_SLOTS; ++m) {
        S5CduPrevState *ps = &tr->slots[m];
        if (ps->y_va == 0u || fr->y_va != ps->y_va || fr->c_va != ps->c_va || fr->raw.w != ps->w)
            continue;
        if (fr->raw.hw_is_est && !ps->is_est) {
            ps->y_va = 0u;
            break; /* New shot reusing DRAM pool buffer after completed final encode */
        }
        if (ps->cfg_gen != cfg_gen) {
            ps->y_va = 0u;
            break; /* User changed settings between passes */
        }
        if (fp_fn) {
            uint32_t cur_fp = fp_fn(fp_ctx, 1);
            if (cur_fp != ps->row0_fp) {
                ps->y_va = 0u;
                break; /* Fresh ISP DMA pixels overwritten into reused pool buffer */
            }
        }
        if (fr->raw.h == ps->h && fr->raw.y_stride == ps->ys && fr->raw.c_stride == ps->cs) {
            if (!fr->raw.is_est) {
                ps->is_est = 0u;
                if (!fr->raw.decimated)
                    ps->baked_step = 1u;
            }
            ps->seq = ++tr->seq;
            plan->action = S5_CDU_ACT_SKIP_DUP;
            return;
        }
        if (!fr->raw.hw_is_est && ps->baked_step == 1u && !ps->is_est &&
            s5_cdu_decimation_step(fr->raw.y_stride, fr->raw.c_stride, fr->raw.h,
                                   ps->ys, ps->cs, ps->h) != 0u) {
            ps->seq = ++tr->seq;
            plan->action = S5_CDU_ACT_SKIP_DUP;
            return;
        }
        if (fr->raw.is_nv16 && !fr->raw.decimated && ps->baked_step > 1u) {
            uint32_t k = s5_cdu_decimation_step(ps->ys, ps->cs, ps->h,
                                                fr->raw.y_stride, fr->raw.c_stride, fr->raw.h);
            if (k > 1u) {
                skip_step    = k;
                prev_baked_h = ps->baked_h;
                matched_slot = (int32_t)m;
                break;
            }
        }
        if (fr->raw.decimated && ps->baked_step > 1u) {
            /* Another decimated pass with a different step (e.g. k=2 after k=3) on the same
             * buffer: skip untouched and preserve original ps->baked_step for the full pass. */
            ps->seq = ++tr->seq;
            plan->action = S5_CDU_ACT_SKIP_EST;
            return;
        }
        break;
    }

    if (fr->raw.decimated && (!fr->raw.is_nv16 || !allow_decimated_nv16 || fr->raw.est_k < 2u)) {
        plan->action = S5_CDU_ACT_SKIP_EST;
        return;
    }

    if (fr->raw.is_nv16 && skip_step > 1u) {
        plan->action       = S5_CDU_ACT_BAKE_REMAINDER;
        plan->matched_slot = matched_slot;
        plan->skip_step    = skip_step;
        plan->phys_h       = fr->bake_h;
        uint32_t sc = 0u;

        /* Remaining row phases ph = 1..k-1 */
        for (uint32_t ph = 1u; ph < skip_step && ph < fr->bake_h && sc < S5_CDU_MAX_SLICES; ++ph) {
            S5CduSlice *sl = &plan->slices[sc++];
            sl->y_va      = fr->y_va + ph * fr->raw.y_stride;
            sl->c_va      = fr->c_va + ph * fr->raw.c_stride;
            sl->h         = (fr->bake_h - ph + skip_step - 1u) / skip_step;
            sl->ys        = fr->raw.y_stride * skip_step;
            sl->cs        = fr->raw.c_stride * skip_step;
            sl->dith_mul  = skip_step & 1u;
            sl->dith_add  = ph & 1u;
            sl->phys_row0 = ph;
            sl->phys_step = skip_step;
        }

        /* Any unbaked phase-0 tail rows if Pass 1 rounded down (0x06541D46) or tight-pack clamped */
        uint32_t ph0_total = (fr->bake_h + skip_step - 1u) / skip_step;
        if (prev_baked_h < ph0_total && sc < S5_CDU_MAX_SLICES) {
            uint32_t r_phys0 = prev_baked_h * skip_step;
            S5CduSlice *sl = &plan->slices[sc++];
            sl->y_va      = fr->y_va + r_phys0 * fr->raw.y_stride;
            sl->c_va      = fr->c_va + r_phys0 * fr->raw.c_stride;
            sl->h         = ph0_total - prev_baked_h;
            sl->ys        = fr->raw.y_stride * skip_step;
            sl->cs        = fr->raw.c_stride * skip_step;
            sl->dith_mul  = skip_step & 1u;
            sl->dith_add  = r_phys0 & 1u;
            sl->phys_row0 = r_phys0;
            sl->phys_step = skip_step;
        }
        plan->slice_count = sc;
        return;
    }

    /* Single-slice pass: either NV16 decimated estimate Pass 1, or full NV16/NV12 frame */
    plan->action      = fr->raw.decimated ? S5_CDU_ACT_BAKE_EST : S5_CDU_ACT_BAKE_FULL;
    plan->slice_count = 1u;
    S5CduSlice *sl    = &plan->slices[0];
    sl->y_va          = fr->y_va;
    sl->c_va          = fr->c_va;
    sl->h             = fr->bake_h;
    sl->ys            = fr->raw.y_stride;
    sl->cs            = fr->raw.c_stride;
    if (fr->raw.decimated) {
        uint32_t k    = fr->raw.est_k;
        sl->dith_mul  = k & 1u;
        sl->dith_add  = 0u;
        sl->phys_row0 = 0u;
        sl->phys_step = k;
        plan->phys_h  = fr->raw.hires_step ? fr->raw.hires_height : fr->bake_h * k;
    } else {
        sl->dith_mul  = 1u;
        sl->dith_add  = 0u;
        sl->phys_row0 = 0u;
        sl->phys_step = 1u;
        plan->phys_h  = fr->bake_h;
    }
}

static inline void s5_cdu_commit_pass(S5CduTracker *tr,
                                      const S5CduFrame *fr,
                                      const S5CduPlan *plan,
                                      uint32_t cfg_gen,
                                      uint32_t post_fp) {
    if (!tr || !fr || !plan) return;
    S5CduPrevState *ps = (plan->matched_slot >= 0 && (uint32_t)plan->matched_slot < S5_CDU_PREV_SLOTS)
                         ? &tr->slots[plan->matched_slot]
                         : s5_cdu_prev_alloc_slot(tr, fr->y_va, fr->c_va);
    ps->y_va       = fr->y_va;
    ps->c_va       = fr->c_va;
    ps->w          = fr->raw.w;
    ps->h          = fr->raw.h;
    ps->baked_h    = fr->bake_h;
    ps->ys         = fr->raw.y_stride;
    ps->cs         = fr->raw.c_stride;
    ps->row0_fp    = post_fp;
    ps->cfg_gen    = cfg_gen;
    ps->seq        = ++tr->seq;
    ps->is_est     = fr->raw.is_est;
    ps->baked_step = (uint8_t)(fr->raw.decimated ? fr->raw.est_k : 1u);
}

#endif /* S5_COMMON_PHOTO_CDU_H */
