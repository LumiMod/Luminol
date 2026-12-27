/* S5_ALLOW_NEON */
/* Live View Composite ND: lvcnd.s5p (strict FAT32 8.3)
 *
 * Stock Live View Composite (LVC, 其他(照片)2 -> 实时视图合成) keeps the brighter pixel of every frame.
 * With this plugin it can average the frames instead: a running mean over N electronic-shutter frames
 * is an N-times longer exposure at the same brightness, i.e. a log2(N)-stop ND filter, with no frame
 * limit and RAW output (the composite is done on the RAW buffer, so JPEG and RW2 both get it).
 *
 * Stock path (MC801 V2.90, traced on a DC-S5D 2026-12-05 over DevLink):
 *   shot-mode selector 0x0681901A returns 0x0801 for the dark frame (one mechanical-shutter actuation)
 *   and 0x0800 while compositing. Per frame, job 0x06794970 calls 0x06794B96 (bl @0x06794982) with
 *   {new, acc, dst, w, h, stride}; acc and dst swap every frame. 0x06794B96 splits the frame over the
 *   three RTOS cores (mailbox 0x7C/0x7D/0x7E); each runs 0x06794B16 over a third of the buffer in 128 B
 *   steps, calling the leaf 0x067949AA (bl @0x06794B3E): 8 x 16 B lanes, each 9 x 14-bit Bayer px,
 *   dst = max(new, acc), dst bits 126..127 kept. A frame that is not finished when the next one arrives
 *   is cut short by the abort flag 0x08AA021C, so the replacement leaf must stay fast.
 *
 * Mean mode replaces only that leaf call: dst = acc + (new - acc) / (k + 2), k = frames composited since
 * the dark frame. The weight 1/(k+2) is fixed point with a per-frame shift s = 16 + floor(log2(k+2))
 * (capped at 30), so it always has ~16 significant bits: frame weights stay equal within 0.01 % up to
 * 100,000 frames and 0.05 % at 1,000,000 (a fixed Q16 weight drifted -24/+14 % by 17,000 frames and
 * stopped counting new frames after 65,535). |new - acc| < 2^14 and w <= 2^16, so the product fits in
 * int32. Stochastic rounding (xorshift) keeps the 14-bit mean unbiased over many frames (round-down
 * would sink ~k/2 LSB). The rounding error does not grow with N: it settles at about 0.6 * sqrt(sigma)
 * LSB, sigma = single-frame noise (~1 LSB in shadows at base ISO), so past ~10 frames (shadows) to
 * ~150 frames (highlights) the 14-bit accumulator, not the frame count, sets the noise floor.
 * 17-bit mode: a 14-bit accumulator puts a floor under the noise. When the frame interval leaves room
 * (on a DC-S5D: 1/1.3 s and slower), a heap side buffer keeps 3 more bits per pixel (one u32 of 9 x 3-bit
 * signed residuals per 16 B lane, ~10.5 MB for a full frame). dst still gets the nearest 14-bit value,
 * so the RAW is always a complete image and dropping the side buffer mid-composite just continues in
 * 14 bits. Simulated rounding error after 100 / 1000 frames: 14-bit 1.1-2.4 / 1.1-4.6 LSB, 17-bit
 * 0.4 / 0.5-1.0 LSB (plus a fixed +1/16 LSB from round-half-up on output). 17-bit costs ~1.65x the
 * 14-bit leaf time (718-749 vs 454 ms), so the
 * mode is switched on from the second frame by the measured leaf time and dropped if a frame leaves < 1/8 free.
 * The mode is latched at the dark frame, so changing it during a composite takes effect next time.
 * N averaged frames = ND N (the stock "x N" counter already shows it), so there is no status row; when a
 * composite ends the frame count, frames cut short, 17-bit frames and the longest leaf phase / shortest
 * frame interval go to the Core RAM log ring (`s5_dev.py log`).
 * Off (default) = stock lighten, untouched. Nothing is written to firmware state.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "generated/s5_redlines.h"
#include "common/s5_common.h"
#include <arm_neon.h>

#define FOURCC_LVCN       0x4E43564Cu /* "LVCN" */

#define CS_LEAF           0x06794B3Eu /* bl 0x067949AA: 128 B max step */
#define CS_DISPATCH       0x06794982u /* bl 0x06794B96: per-frame split to the 3 cores */
#define CS_SEL_A          0x067C3D5Au /* bl 0x0681901A: shot-mode selector */
#define CS_SEL_B          0x067C3FC0u /* bl 0x0681901A */
#define VA_LEAF           0x067949AAu
#define VA_LEAF_LOOP      0x06794B08u
#define VA_JOB_FLAGS      0x06794976u
#define SHOT_LVC_DARK     0x0801u
#define SHOT_LVC_RUN      0x0800u
#define VA_TICK_MS        0x08AB6394u /* 1 ms RTOS tick (s5_prof.h) */
#define TICK_MS()         (*(const volatile uint32_t *)(uintptr_t)VA_TICK_MS)

#define COUNT_OF(a)       (sizeof(a) / sizeof((a)[0]))

typedef struct { uint32_t va; uint8_t n; uint16_t hw[6]; } LvPrint;

static const LvPrint s_prints[] = {
    { CS_LEAF,      4u, { 0xF7FFu, 0xFF34u, 0xF89Au, 0x0000u } },
    { CS_DISPATCH,  4u, { 0xF000u, 0xF908u, 0xF106u, 0x0018u } },
    { CS_SEL_A,     4u, { 0xF055u, 0xF95Eu, 0xE000u, 0x4630u } },
    { CS_SEL_B,     4u, { 0xF055u, 0xF82Bu, 0xE000u, 0x4640u } },
    { VA_LEAF,      6u, { 0xB5F0u, 0x2300u, 0x8804u, 0xF3C4u, 0x050Du, 0x880Cu } },  /* 14-bit fields */
    { VA_LEAF_LOOP, 6u, { 0x3010u, 0x3110u, 0x3210u, 0x2B08u, 0xF4FFu, 0xAF4Du } },  /* 8 x 16 B */
    { VA_JOB_FLAGS, 4u, { 0x48F8u, 0x2500u, 0x7025u, 0x8800u } },
};

typedef uint32_t (*fn4_t)(uint32_t, uint32_t, uint32_t, uint32_t);

static const S5SysSvc  *s_sys  = 0;
static const S5HookSvc *s_hook = 0;
static const S5UiSvc   *s_ui   = 0;
static const S5HeapSvc *s_heap = 0;
static uint8_t  s_fw_ok = 0u;
static S5HookId s_ids[4];
static uint32_t s_nids = 0u;
static fn4_t    s_next_leaf, s_next_disp, s_next_sel_a, s_next_sel_b;

static int32_t  s_mode = 0;                 /* menu: 0 = stock lighten, 1 = mean */
static volatile uint32_t s_session_mean;    /* mode latched at the dark frame */
static volatile uint32_t s_k;               /* frames dispatched since the dark frame */
static volatile uint32_t s_w = 0x8000u;     /* new-frame weight, Q(s_sh) */
static volatile uint32_t s_sh = 16u;        /* weight shift, 17..30 */
static volatile uint32_t s_seed = 1u;
static volatile uint32_t s_acc_is_b = 1u;
static volatile uint32_t s_prev_dst;
static volatile uint32_t s_expect;          /* steps a complete frame needs */
static volatile uint32_t s_frames;          /* mean frames of the current / last composite */
static volatile uint32_t s_short;           /* frames cut short in the current / last composite */
static volatile uint32_t s_logged = 1u;     /* current composite already logged */
static volatile uint32_t s_tdisp;           /* tick of the last dispatch */
static volatile uint32_t s_busy_max;        /* longest leaf phase of a frame, ms */
static volatile uint32_t s_gap_min;         /* shortest dispatch-to-dispatch interval, ms */
static volatile uint32_t s_busy_prev;       /* leaf phase of the previous frame, ms */
/* 17-bit mode: 3 extra bits per px in a side buffer, one u32 per 16 B lane (9 x 3-bit residual) */
static uint32_t         *s_frac;            /* heap, s_fwords words */
static uint8_t           s_heap_ok;         /* Core exports heap_alloc / heap_free */
static uint32_t          s_fwords;
static volatile uint32_t s_dbase;           /* dst of the frame in flight */
static volatile uint32_t s_hi;              /* this frame uses the side buffer */
static volatile uint32_t s_hi_fresh;        /* first 17-bit frame: residuals start at 0 */
static volatile uint32_t s_hi_off;          /* 17-bit mode dropped for this composite */
static volatile uint32_t s_hi_frames;       /* frames composited in 17-bit mode */
static volatile uint32_t s_hi_force;        /* test hook: 1 = enable regardless of timing */

/* ========================= mean leaf ========================= */
/* 14-bit path in NEON, 2 lanes at a time: vld4 puts word j of 2 consecutive 16 B lanes in one d register, so
 * pixel i of both lanes sits at the same bit position (d ops: the A7 NEON datapath is 64-bit anyway).
 * Stochastic rounding: one xorshift32 stream per 16 B lane, seeded from the lane address and the frame,
 * stepped once per 2 px. Leaf phase on a DC-S5D (1 s, 16 frames): scalar 645 ms, NEON 632, + read prefetch
 * 506, + dst write prefetch 454 (stock lighten 606); 17-bit scalar 926 -> 718 with prefetch (NEON 17-bit
 * was slower, 1004). The RAW buffer is write-back cacheable; the gain comes from prefetching. */
#define K_HASH 2654435761u

static inline __attribute__((always_inline)) uint32x2_t vxs(uint32x2_t x) {
    x = veor_u32(x, vshl_n_u32(x, 13));
    x = veor_u32(x, vshr_n_u32(x, 17));
    return veor_u32(x, vshl_n_u32(x, 5));
}

/* 9 x 14-bit px of 2 lanes from the de-interleaved words w0..w3 */
#define PX0(w) vand_u32((w).val[0], m14)
#define PX1(w) vand_u32(vshr_n_u32((w).val[0], 14), m14)
#define PX2(w) vand_u32(vsri_n_u32(vshl_n_u32((w).val[1], 4), (w).val[0], 28), m14)
#define PX3(w) vand_u32(vshr_n_u32((w).val[1], 10), m14)
#define PX4(w) vand_u32(vsri_n_u32(vshl_n_u32((w).val[2], 8), (w).val[1], 24), m14)
#define PX5(w) vand_u32(vshr_n_u32((w).val[2], 6), m14)
#define PX6(w) vand_u32(vsri_n_u32(vshl_n_u32((w).val[3], 12), (w).val[2], 20), m14)
#define PX7(w) vand_u32(vshr_n_u32((w).val[3], 2), m14)
#define PX8(w) vshr_n_u32(vshl_n_u32((w).val[3], 2), 18)

/* rounding offsets in Q(sh): low / high 16 bits of x, i.e. (x << 16) >> rt and (x & 0xFFFF0000) >> rt */
#define RLO(x) vshl_u32(vshl_n_u32((x), 16), nrt)
#define RHI(x) vshl_u32(vand_u32((x), vdup_n_u32(0xFFFF0000u)), nrt)

/* 14-bit: acc + floor(((new - acc) * w + r) / 2^sh); |new - acc| < 2^14, w <= 2^16, r < 2^sh <= 2^30 */
#define BL(a, n, r) vand_u32(vadd_u32((a), vreinterpret_u32_s32(vshl_s32(vmla_s32(vreinterpret_s32_u32(r), \
    vreinterpret_s32_u32(vsub_u32((n), (a))), w), nsh))), m14)

/* dst bits 126..127 of 2 lanes (kept, as the stock leaf does) */
static inline __attribute__((always_inline)) uint32x2_t top2(const uint32_t *D) {
    uint32x2_t t = vdup_n_u32(0u);
    t = vld1_lane_u32(D + 3, t, 0);
    t = vld1_lane_u32(D + 7, t, 1);
    return vand_u32(t, vdup_n_u32(0xC0000000u));
}

/* Output words are packed as soon as each px is done, so few registers stay live:
 * w0 = p0 | p1 << 14 | p2 << 28, w1 = p2 >> 4 | p3 << 10 | p4 << 24, w2 = p4 >> 8 | p5 << 6 | p6 << 20,
 * w3 = p6 >> 12 | p7 << 2 | p8 << 16 | dst bits 30..31 */
#define PACK_ALL(PX) do { \
    uint32x2_t q; \
    q = PX(0, PX0(a), PX0(n), RLO(x)); o.val[0] = q; \
    q = PX(1, PX1(a), PX1(n), RHI(x)); o.val[0] = vorr_u32(o.val[0], vshl_n_u32(q, 14)); \
    x = vxs(x); \
    q = PX(2, PX2(a), PX2(n), RLO(x)); o.val[0] = vsli_n_u32(o.val[0], q, 28); o.val[1] = vshr_n_u32(q, 4); \
    q = PX(3, PX3(a), PX3(n), RHI(x)); o.val[1] = vorr_u32(o.val[1], vshl_n_u32(q, 10)); \
    x = vxs(x); \
    q = PX(4, PX4(a), PX4(n), RLO(x)); o.val[1] = vsli_n_u32(o.val[1], q, 24); o.val[2] = vshr_n_u32(q, 8); \
    q = PX(5, PX5(a), PX5(n), RHI(x)); o.val[2] = vorr_u32(o.val[2], vshl_n_u32(q, 6)); \
    x = vxs(x); \
    q = PX(6, PX6(a), PX6(n), RLO(x)); o.val[2] = vsli_n_u32(o.val[2], q, 20); \
    o.val[3] = vorr_u32(vshr_n_u32(q, 12), top2(D)); \
    q = PX(7, PX7(a), PX7(n), RHI(x)); o.val[3] = vorr_u32(o.val[3], vshl_n_u32(q, 2)); \
    x = vxs(x); \
    q = PX(8, PX8(a), PX8(n), RLO(x)); o.val[3] = vorr_u32(o.val[3], vshl_n_u32(q, 16)); \
} while (0)

#define PX_LO(I, A_, N_, R_) BL((A_), (N_), (R_))

__attribute__((noinline))
static void pair(const uint32_t *A, const uint32_t *N, uint32_t *D, int32x2_t w, int32x2_t nsh, int32x2_t nrt,
                 uint32x2_t x) {
    const uint32x2_t m14 = vdup_n_u32(0x3FFFu);
    uint32x2x4_t a = vld4_u32(A), n = vld4_u32(N), o;
    x = vxs(x);
    PACK_ALL(PX_LO);
    vst4_u32(D, o);
}

/* 17-bit stays scalar (measured faster than NEON: the 64-bit multiply and 3-bit residual unpack cost more
 * as vector ops than they save). */
static inline __attribute__((always_inline)) uint32_t xs(uint32_t x) {
    x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x;
}
#define SRLO(x) (((x) << 16) >> rt)
#define SRHI(x) (((x) & 0xFFFF0000u) >> rt)

/* 17-bit lane: acc = (14-bit px << 3) + 3-bit signed residual from F; dst gets the nearest 14-bit value
 * and F the new residual, so dst is always a valid image and dropping F falls back to the 14-bit path. */
static inline __attribute__((always_inline)) uint32_t hpx(uint32_t a14, uint32_t n14, uint32_t f3, int32_t w,
                                                          uint32_t sh, uint32_t r, uint32_t *res) {
    int32_t ah = (int32_t)(a14 << 3) + ((int32_t)(f3 << 29) >> 29);
    int32_t dd = (int32_t)(n14 << 3) - ah;
    int64_t p = (int64_t)dd * w + (int64_t)r;
    int32_t v = ah + ((int32_t)(p >> 16) >> (sh - 16u));   /* floor(p / 2^sh) */
    uint32_t o = ((uint32_t)v + 4u) >> 3;
    if (o > 0x3FFFu) o = 0x3FFFu;
    *res = ((uint32_t)v - (o << 3)) & 7u;
    return o;
}
#define HP(i, ac, nw, rr) hpx((ac), (nw), (f >> (3u * (i))) & 7u, w, sh, (rr), &q); fo |= q << (3u * (i))

static inline __attribute__((always_inline)) uint32_t lane_hi(const uint32_t *A, const uint32_t *N, uint32_t *D,
                                                              uint32_t *F, uint32_t fresh, int32_t w, uint32_t sh,
                                                              uint32_t rt, uint32_t x) {
    uint32_t a0 = A[0], a1 = A[1], a2 = A[2], a3 = A[3];
    uint32_t n0 = N[0], n1 = N[1], n2 = N[2], n3 = N[3];
    uint32_t f = fresh ? 0u : *F, fo = 0u, q;
    x = xs(x);
    uint32_t p0 = HP(0, a0 & 0x3FFFu, n0 & 0x3FFFu, SRLO(x));
    uint32_t p1 = HP(1, (a0 >> 14) & 0x3FFFu, (n0 >> 14) & 0x3FFFu, SRHI(x));
    x = xs(x);
    uint32_t p2 = HP(2, (a0 >> 28) | ((a1 & 0x3FFu) << 4), (n0 >> 28) | ((n1 & 0x3FFu) << 4), SRLO(x));
    uint32_t p3 = HP(3, (a1 >> 10) & 0x3FFFu, (n1 >> 10) & 0x3FFFu, SRHI(x));
    x = xs(x);
    uint32_t p4 = HP(4, (a1 >> 24) | ((a2 & 0x3Fu) << 8), (n1 >> 24) | ((n2 & 0x3Fu) << 8), SRLO(x));
    uint32_t p5 = HP(5, (a2 >> 6) & 0x3FFFu, (n2 >> 6) & 0x3FFFu, SRHI(x));
    x = xs(x);
    uint32_t p6 = HP(6, (a2 >> 20) | ((a3 & 0x3u) << 12), (n2 >> 20) | ((n3 & 0x3u) << 12), SRLO(x));
    uint32_t p7 = HP(7, (a3 >> 2) & 0x3FFFu, (n3 >> 2) & 0x3FFFu, SRHI(x));
    x = xs(x);
    uint32_t p8 = HP(8, (a3 >> 16) & 0x3FFFu, (n3 >> 16) & 0x3FFFu, SRLO(x));
    D[0] = p0 | (p1 << 14) | (p2 << 28);
    D[1] = (p2 >> 4) | (p3 << 10) | (p4 << 24);
    D[2] = (p4 >> 8) | (p5 << 6) | (p6 << 20);
    D[3] = (p6 >> 12) | (p7 << 2) | (p8 << 16) | (D[3] & 0xC0000000u);
    *F = fo;
    return x;
}

/* Per-core step count and leaf-phase ticks, one 64 B line per core: the three cores never write the
 * same cache line, and the per-frame values the leaf reads are not on a line that is written per step. */
typedef struct { uint32_t steps, t0, t1, pad[13]; } LvCore;
static volatile LvCore s_pc[4] __attribute__((aligned(64)));

static inline __attribute__((always_inline)) uint32_t core_id(void) {
    uint32_t v;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(v));
    return v & 3u;
}

/* Runs on the three RTOS cores at once: reads only per-frame values, writes only its own dst step
 * and its own s_pc line. */
static uint32_t hk_leaf(uint32_t a, uint32_t b, uint32_t d, uint32_t x4) {
    if (!s_session_mean)
        return s_next_leaf(a, b, d, x4);
    volatile LvCore *pc = &s_pc[core_id()];
    { uint32_t t = TICK_MS(); pc->steps = pc->steps + 1u; if (pc->t0 == 0u) pc->t0 = t; pc->t1 = t; }
    uint32_t accb = s_acc_is_b;
    const uint32_t *pa = (const uint32_t *)(uintptr_t)(accb ? b : a);
    const uint32_t *pn = (const uint32_t *)(uintptr_t)(accb ? a : b);
    uint32_t *pd = (uint32_t *)(uintptr_t)d;
    uint32_t sh = s_sh;
    int32x2_t w = vdup_n_s32((int32_t)s_w);
    int32x2_t nrt = vdup_n_s32(-(int32_t)(32u - sh));
    /* prefetch the next step: 2 lines of each input, 2 lines of dst for writing */
    __builtin_prefetch(pa + 64); __builtin_prefetch(pa + 80);
    __builtin_prefetch(pn + 64); __builtin_prefetch(pn + 80);
    __builtin_prefetch(pd + 64, 1); __builtin_prefetch(pd + 80, 1);
    if (s_hi) {
        uint32_t off = (d - s_dbase) >> 4;              /* lane index in the frame */
        if (d >= s_dbase && off + 8u <= s_fwords) {
            uint32_t *pf = s_frac + off, fresh = s_hi_fresh, rt = 32u - sh;
            __builtin_prefetch(pf + 16, 1);
            uint32_t x = (d * K_HASH) ^ s_seed;         /* one stream per 128 B step */
            if (x == 0u) x = 0x6C8E9CF5u;
            for (uint32_t l = 0u; l < 8u; ++l)
                x = lane_hi(pa + l * 4u, pn + l * 4u, pd + l * 4u, pf + l, fresh, (int32_t)s_w, sh, rt, x);
            return 0u;
        }
    }
    /* x = (lane address * K) ^ seed, never 0 */
    static const uint32_t LOFF[2] = { 0u, 16u * K_HASH };
    const uint32x2_t loff = vld1_u32(LOFF), sd = vdup_n_u32(s_seed), xz = vdup_n_u32(0x6C8E9CF5u);
    int32x2_t nsh = vdup_n_s32(-(int32_t)sh);
    for (uint32_t l = 0u; l < 8u; l += 2u) {
        uint32x2_t x = veor_u32(vadd_u32(vdup_n_u32((d + l * 16u) * K_HASH), loff), sd);
        x = vbsl_u32(vceq_u32(x, vdup_n_u32(0u)), xz, x);
        pair(pa + l * 4u, pn + l * 4u, pd + l * 4u, w, nsh, nrt, x);
    }
    return 0u;
}

static void pc_clear(void) {
    for (uint32_t c = 0u; c < 4u; ++c) { s_pc[c].steps = 0u; s_pc[c].t0 = 0u; s_pc[c].t1 = 0u; }
}

static void frac_free(void) {
    if (s_frac && s_heap_ok && s_heap && s_heap->free) s_heap->free(s_frac);
    s_frac = 0; s_fwords = 0u; s_hi = 0u;
}
static void frac_alloc(uint32_t words) {
    if (s_frac && s_fwords == words) return;
    frac_free();
    if (!s_heap_ok || !s_heap || !s_heap->alloc || words == 0u) return;
    s_frac = (uint32_t *)s_heap->alloc(words * 4u, 64u);
    if (s_frac) s_fwords = words;
}

/* Frame start (job 0x06794970 on its own task, before the cores get the frame). */
static uint32_t hk_dispatch(uint32_t s, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (s_session_mean) {
        const volatile uint32_t *st = (const volatile uint32_t *)(uintptr_t)s;
        uint32_t A = st[0], B = st[1], D = st[2], h = st[4], stride = st[5];
        uint32_t k = s_k;
        uint32_t now = TICK_MS();
        if (k != 0u) {                                  /* previous frame finished? */
            uint32_t steps = 0u, t0 = 0u, t1 = 0u;
            for (uint32_t c = 0u; c < 4u; ++c) {
                uint32_t c0 = s_pc[c].t0, c1 = s_pc[c].t1;
                steps += s_pc[c].steps;
                if (c0 != 0u) {
                    if (t0 == 0u || (int32_t)(c0 - t0) < 0) t0 = c0;
                    if (t1 == 0u || (int32_t)(c1 - t1) > 0) t1 = c1;
                }
            }
            if (steps + (s_expect >> 8) < s_expect) s_short++;   /* 0.4 % slack */
            uint32_t busy = (t0 != 0u) ? t1 - t0 + 1u : 0u, gap = now - s_tdisp;
            if (busy > s_busy_max) s_busy_max = busy;
            if (gap < s_gap_min) s_gap_min = gap;
            s_busy_prev = busy;
            if (s_hi) {                                 /* keep >= 1/8 of the frame interval free, else drop */
                if (busy > gap - (gap >> 3) && !s_hi_force) { s_hi = 0u; s_hi_off = 1u; }
            }
        }
        s_tdisp = now;
        pc_clear();
        /* acc = the input that was last frame's dst (seen on camera: always b) */
        s_acc_is_b = (k != 0u && A == s_prev_dst && B != s_prev_dst) ? 0u : 1u;
        uint32_t m = k + 2u, e = 31u - (uint32_t)__builtin_clz(m);
        if (e > 14u) e = 14u;
        s_sh = 16u + e;
        s_w = ((1u << (16u + e)) + (m >> 1)) / m;   /* round(2^s / m) <= 2^16; 2^s <= 2^30 fits */
        s_seed = (k + 1u) * 0x9E3779B9u;
        s_prev_dst = D;
        uint32_t hp = ((h + 2u) / 3u) * 3u;
        uint32_t steps = (hp * stride + 127u) >> 7;
        s_expect = (steps / 3u) * 3u;
        s_hi_fresh = 0u;
        if (k == 0u) {
            s_hi = 0u; s_hi_off = 0u; s_hi_frames = 0u;
            frac_alloc(steps * 8u);                     /* one word per 16 B lane */
        } else if (!s_hi && !s_hi_off && s_frac) {
            /* 14-bit frame k-1 took s_busy_prev; enable only if 1.75x that still leaves 1/8 of the frame
             * interval free. Measured on a DC-S5D: 14-bit 454 ms, 17-bit 749 ms per frame (ratio 1.65),
             * interval 746 / 913 / 1096 ms at 1/1.6 / 1/1.3 / 1 s, so 1/1.6 s stays 14-bit; the drop rule
             * above is the safety net. */
            uint32_t gap = s_gap_min;
            if (s_hi_force || (s_busy_prev != 0u && gap != 0xFFFFFFFFu &&
                               s_busy_prev + (s_busy_prev >> 1) + (s_busy_prev >> 2) <= gap - (gap >> 3))) {
                s_hi = 1u; s_hi_fresh = 1u;
            }
        }
        if (s_hi) s_hi_frames++;
        s_dbase = D;
        s_k = k + 1u;
        s_frames = k + 1u;
        __asm__ volatile("dmb ish" ::: "memory");
    }
    return s_next_disp(s, r1, r2, r3);
}

/* "[lvcnd] mean composite: 96 frames (ND96), 0 cut short" */
static void log_composite(void) {
    char buf[112];
    uint32_t p = 0u;
    buf[0] = '\0';
    s5_str_append(buf, &p, sizeof(buf), "[lvcnd] mean composite: ");
    s5_str_append_u32(buf, &p, sizeof(buf), s_frames);
    s5_str_append(buf, &p, sizeof(buf), " frames (ND");
    s5_str_append_u32(buf, &p, sizeof(buf), s_frames);
    s5_str_append(buf, &p, sizeof(buf), "), ");
    s5_str_append_u32(buf, &p, sizeof(buf), s_short);
    s5_str_append(buf, &p, sizeof(buf), " cut short, 17-bit ");
    s5_str_append_u32(buf, &p, sizeof(buf), s_hi_frames);
    s5_str_append(buf, &p, sizeof(buf), s_frac ? "" : " (no mem)");
    s5_str_append(buf, &p, sizeof(buf), ", busy ");
    s5_str_append_u32(buf, &p, sizeof(buf), s_busy_max);
    s5_str_append(buf, &p, sizeof(buf), "/");
    s5_str_append_u32(buf, &p, sizeof(buf), s_gap_min);
    s5_str_append(buf, &p, sizeof(buf), " ms\n");
    S5_SYS_LOG(s_sys, buf);
}

static uint32_t on_shot_mode(uint32_t r) {
    uint32_t mode = r & 0xFFFFu;
    if (!s_logged && mode != SHOT_LVC_DARK && mode != SHOT_LVC_RUN) {   /* composite ended */
        s_logged = 1u;
        if (s_session_mean && s_frames != 0u) log_composite();
        s_hi = 0u;
        __asm__ volatile("dmb ish" ::: "memory");
        frac_free();
    }
    if (mode == SHOT_LVC_DARK) {                          /* new composite: latch mode, reset */
        if (!s_logged && s_session_mean && s_frames != 0u) log_composite();
        s_logged = 0u;
        s_k = 0u; s_prev_dst = 0u; s_frames = 0u; s_short = 0u;
        s_busy_max = 0u; s_gap_min = 0xFFFFFFFFu; pc_clear();
        s_session_mean = (__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE) != 0) ? 1u : 0u;
        __asm__ volatile("dmb ish" ::: "memory");
    }
    return r;
}
static uint32_t hk_sel_a(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return on_shot_mode(s_next_sel_a(a, b, c, d)); }
static uint32_t hk_sel_b(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return on_shot_mode(s_next_sel_b(a, b, c, d)); }

/* ========================= fingerprints / hooks ========================= */

static int fw_verify(void) {
    for (uint32_t i = 0u; i < COUNT_OF(s_prints); ++i) {
        const LvPrint *p = &s_prints[i];
        if (s5_addr_is_protected(p->va, (uint32_t)p->n * 2u)) return 0;
        const volatile uint16_t *m = (const volatile uint16_t *)(uintptr_t)p->va;
        for (uint32_t k = 0u; k < p->n; ++k)
            if (m[k] != p->hw[k]) return 0;
    }
    return 1;
}

static void lv_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_session_mean = 0u;
    __asm__ volatile("dmb ish" ::: "memory");
    if (reason == S5_DEINIT_UNLOAD && s_sys && s_sys->yield_ms)
        s_sys->yield_ms(10u);
    s_nids = 0u;
    frac_free();
}

static int hook_all(void) {
    static const uint32_t sites[4] = { CS_SEL_A, CS_SEL_B, CS_DISPATCH, CS_LEAF };
    static void *const repl[4] = { (void *)hk_sel_a, (void *)hk_sel_b, (void *)hk_dispatch, (void *)hk_leaf };
    static fn4_t *const next[4] = { &s_next_sel_a, &s_next_sel_b, &s_next_disp, &s_next_leaf };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (s_hook->hook_bl(sites[i], repl[i], &s_ids[s_nids], (void **)next[i]) != S5_HOOK_OK) return -1;
        s_nids++;
    }
    return 0;
}

static void rollback_init_hooks(void) {
    for (uint32_t i = s_nids; i-- > 0u; )
        (void)s_hook->hook_remove(s_ids[i]);
    s_nids = 0u;
}

/* ========================= UI ========================= */

static const S5TrEntry k_lvc_tr[] = {
    TRANSLATION("lvc.lighten", S5_LANG_EN, "Lighten (Stock)"),
    TRANSLATION("lvc.lighten", S5_LANG_ZH, "取较亮(原厂)"),
    TRANSLATION("lvc.mean",    S5_LANG_EN, "Mean (Live ND)"),
    TRANSLATION("lvc.mean",    S5_LANG_ZH, "平均(Live ND)"),
    TRANSLATION("lvc.mode",    S5_LANG_EN, "Composite Mode"),
    TRANSLATION("lvc.mode",    S5_LANG_ZH, "合成方式"),
    TRANSLATION("lvc.na",      S5_LANG_EN, "Inactive (FW mismatch)"),
    TRANSLATION("lvc.na",      S5_LANG_ZH, "未启用(固件不匹配)"),
    TRANSLATION("lvc.tab",     S5_LANG_EN, "Live View Comp."),
    TRANSLATION("lvc.tab",     S5_LANG_ZH, "实时视图合成"),
};

static const char *const MODE_LABELS[] = { "lvc.lighten", "lvc.mean" };
static const char *const NA_LABELS[]   = { "lvc.na" };

static int32_t get_mode(void *ctx) { (void)ctx; return s_fw_ok ? s_mode : 0; }
static void set_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (!s_fw_ok) return;
    __atomic_store_n(&s_mode, v ? 1 : 0, __ATOMIC_RELEASE);
}

static int lv_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys  = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui   = (const S5UiSvc *)ctx->query_service(S5_SVC_UI, 1u);
    s_heap = (const S5HeapSvc *)ctx->query_service(S5_SVC_HEAP, 1u);
    if (!s_sys  || s_sys->struct_size  < (uint32_t)(offsetof(S5SysSvc, trace_push) + sizeof(s_sys->trace_push)) ||
        !s_hook || s_hook->struct_size < (uint32_t)sizeof(S5HookSvc) ||
        !s_ui   || s_ui->struct_size   < (uint32_t)(offsetof(S5UiSvc, register_item) + sizeof(s_ui->register_item)))
        return -2;

    s_heap_ok = (s_heap && s_heap->struct_size >= (uint32_t)(offsetof(S5HeapSvc, free) + sizeof(s_heap->free)) &&
                 s_heap->alloc && s_heap->free) ? 1u : 0u;
    s_frac = 0; s_fwords = 0u; s_hi = 0u; s_hi_force = 0u;
    s_mode = 0;
    s_session_mean = 0u;
    s_k = 0u; s_frames = 0u; s_short = 0u; s_nids = 0u;
    s_fw_ok = fw_verify() ? 1u : 0u;

    if (s_fw_ok && hook_all() != 0) {
        rollback_init_hooks();
        s_fw_ok = 0u;
    }

    (void)S5_UI_REG_TR(s_ui, k_lvc_tr);

    S5UiHandle l1 = s_ui->add_l1_tab("lvc.tab", FOURCC_LVCN);
    if (l1 < 0) return -10;

    static S5UiItemSpec item = {
        .plugin_fourcc = FOURCC_LVCN, .item_id = 1u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "lvc.mode",
        .enum_labels = MODE_LABELS, .enum_count = 2u,
        .ctx = 0, .get_val = get_mode, .set_val = set_mode,
    };
    if (!s_fw_ok) {
        item.enum_labels = NA_LABELS;
        item.enum_count = 1u;
    }
    if (s_ui->register_item(l1, &item) < 0)
        return -11;

    s_sys->trace_push('C');
    S5_SYS_LOG(s_sys, s_fw_ok ? "[lvcnd] LVC lighten/mean ready\n" : "[lvcnd] fingerprint mismatch: inactive\n");
    return 0;
}

static const S5PluginDesc g_lvcnd_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "lvcnd",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = lv_on_register,
    .on_config_ready = 0,
    .on_deinit       = lv_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_lvcnd_desc;
}
