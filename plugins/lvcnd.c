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
 * The mode is latched at the dark frame, so changing it during a composite takes effect next time.
 * N averaged frames = ND N (the stock "x N" counter already shows it), so there is no status row; when a
 * composite ends the frame count and frames cut short go to the Core RAM log ring (`s5_dev.py log`).
 * Off (default) = stock lighten, untouched. Nothing is written to firmware state.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "generated/s5_redlines.h"
#include "common/s5_common.h"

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

static const S5CoreApi *s_api = 0;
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
static volatile uint32_t s_steps;           /* leaf steps of the frame in flight (all cores) */
static volatile uint32_t s_expect;          /* steps a complete frame needs */
static volatile uint32_t s_frames;          /* mean frames of the current / last composite */
static volatile uint32_t s_short;           /* frames cut short in the current / last composite */
static volatile uint32_t s_logged = 1u;     /* current composite already logged */

/* ========================= mean leaf ========================= */

static inline __attribute__((always_inline)) uint32_t xs(uint32_t x) {
    x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x;
}

#define BL(ac, nw, r) ((uint32_t)((int32_t)(ac) + \
    ((((int32_t)(nw) - (int32_t)(ac)) * w + (int32_t)(r)) >> sh)) & 0x3FFFu)
/* s-bit rounding offsets from the two 16-bit halves of x (rt = 32 - s) */
#define RLO(x) (((x) << 16) >> rt)
#define RHI(x) (((x) & 0xFFFF0000u) >> rt)

/* One 16 B lane: 9 x 14-bit px at fixed bit positions; stochastic rounding from one xorshift per 2 px. */
static inline __attribute__((always_inline)) uint32_t lane(const uint32_t *A, const uint32_t *N, uint32_t *D,
                                                           int32_t w, uint32_t sh, uint32_t rt, uint32_t x) {
    uint32_t a0 = A[0], a1 = A[1], a2 = A[2], a3 = A[3];
    uint32_t n0 = N[0], n1 = N[1], n2 = N[2], n3 = N[3];
    x = xs(x);
    uint32_t p0 = BL(a0 & 0x3FFFu, n0 & 0x3FFFu, RLO(x));
    uint32_t p1 = BL((a0 >> 14) & 0x3FFFu, (n0 >> 14) & 0x3FFFu, RHI(x));
    x = xs(x);
    uint32_t p2 = BL((a0 >> 28) | ((a1 & 0x3FFu) << 4), (n0 >> 28) | ((n1 & 0x3FFu) << 4), RLO(x));
    uint32_t p3 = BL((a1 >> 10) & 0x3FFFu, (n1 >> 10) & 0x3FFFu, RHI(x));
    x = xs(x);
    uint32_t p4 = BL((a1 >> 24) | ((a2 & 0x3Fu) << 8), (n1 >> 24) | ((n2 & 0x3Fu) << 8), RLO(x));
    uint32_t p5 = BL((a2 >> 6) & 0x3FFFu, (n2 >> 6) & 0x3FFFu, RHI(x));
    x = xs(x);
    uint32_t p6 = BL((a2 >> 20) | ((a3 & 0x3u) << 12), (n2 >> 20) | ((n3 & 0x3u) << 12), RLO(x));
    uint32_t p7 = BL((a3 >> 2) & 0x3FFFu, (n3 >> 2) & 0x3FFFu, RHI(x));
    x = xs(x);
    uint32_t p8 = BL((a3 >> 16) & 0x3FFFu, (n3 >> 16) & 0x3FFFu, RLO(x));
    D[0] = p0 | (p1 << 14) | (p2 << 28);
    D[1] = (p2 >> 4) | (p3 << 10) | (p4 << 24);
    D[2] = (p4 >> 8) | (p5 << 6) | (p6 << 20);
    D[3] = (p6 >> 12) | (p7 << 2) | (p8 << 16) | (D[3] & 0xC0000000u);
    return x;
}

/* Runs on the three RTOS cores at once: reads only per-frame values, writes only its own dst step. */
static uint32_t hk_leaf(uint32_t a, uint32_t b, uint32_t d, uint32_t x4) {
    if (!s_session_mean)
        return s_next_leaf(a, b, d, x4);
    __atomic_fetch_add(&s_steps, 1u, __ATOMIC_RELAXED);
    uint32_t accb = s_acc_is_b;
    const uint32_t *pa = (const uint32_t *)(uintptr_t)(accb ? b : a);
    const uint32_t *pn = (const uint32_t *)(uintptr_t)(accb ? a : b);
    uint32_t *pd = (uint32_t *)(uintptr_t)d;
    int32_t  w = (int32_t)s_w;
    uint32_t sh = s_sh, rt = 32u - sh;
    uint32_t x = (d * 2654435761u) ^ s_seed;
    if (x == 0u) x = 0x6C8E9CF5u;
    for (uint32_t l = 0u; l < 8u; ++l)
        x = lane(pa + l * 4u, pn + l * 4u, pd + l * 4u, w, sh, rt, x);
    return 0u;
}

/* Frame start (job 0x06794970 on its own task, before the cores get the frame). */
static uint32_t hk_dispatch(uint32_t s, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (s_session_mean) {
        const volatile uint32_t *st = (const volatile uint32_t *)(uintptr_t)s;
        uint32_t A = st[0], B = st[1], D = st[2], h = st[4], stride = st[5];
        uint32_t k = s_k;
        if (k != 0u) {                                  /* previous frame finished? */
            if (s_steps + (s_expect >> 8) < s_expect) s_short++;   /* 0.4 % slack */
        }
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
        s_steps = 0u;
        s_k = k + 1u;
        s_frames = k + 1u;
        __asm__ volatile("dmb ish" ::: "memory");
    }
    return s_next_disp(s, r1, r2, r3);
}

/* "[lvcnd] mean composite: 96 frames (ND96), 0 cut short" */
static void log_composite(void) {
    char buf[72];
    uint32_t p = 0u;
    buf[0] = '\0';
    s5_str_append(buf, &p, sizeof(buf), "[lvcnd] mean composite: ");
    s5_str_append_u32(buf, &p, sizeof(buf), s_frames);
    s5_str_append(buf, &p, sizeof(buf), " frames (ND");
    s5_str_append_u32(buf, &p, sizeof(buf), s_frames);
    s5_str_append(buf, &p, sizeof(buf), "), ");
    s5_str_append_u32(buf, &p, sizeof(buf), s_short);
    s5_str_append(buf, &p, sizeof(buf), " cut short\n");
    s_api->log_str(buf);
}

static uint32_t on_shot_mode(uint32_t r) {
    uint32_t mode = r & 0xFFFFu;
    if (!s_logged && mode != SHOT_LVC_DARK && mode != SHOT_LVC_RUN) {   /* composite ended */
        s_logged = 1u;
        if (s_session_mean && s_frames != 0u) log_composite();
    }
    if (mode == SHOT_LVC_DARK) {                          /* new composite: latch mode, reset */
        if (!s_logged && s_session_mean && s_frames != 0u) log_composite();
        s_logged = 0u;
        s_k = 0u; s_prev_dst = 0u; s_frames = 0u; s_short = 0u; s_steps = 0u;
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

static void lv_on_deinit(void) {
    s_session_mean = 0u;
    __asm__ volatile("dmb ish" ::: "memory");
    for (uint32_t i = s_nids; i-- > 0u; )
        (void)s_api->hook_remove(s_ids[i]);
    s_nids = 0u;
}

static int hook_all(const S5CoreApi *api) {
    static const uint32_t sites[4] = { CS_SEL_A, CS_SEL_B, CS_DISPATCH, CS_LEAF };
    static void *const repl[4] = { (void *)hk_sel_a, (void *)hk_sel_b, (void *)hk_dispatch, (void *)hk_leaf };
    static fn4_t *const next[4] = { &s_next_sel_a, &s_next_sel_b, &s_next_disp, &s_next_leaf };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (api->hook_bl(sites[i], repl[i], &s_ids[s_nids], (void **)next[i]) != S5_HOOK_OK) return -1;
        s_nids++;
    }
    return 0;
}

/* ========================= UI ========================= */

static const char *const MODE_LABELS[] = { "取较亮(原厂)", "平均(Live ND)" };
static const char *const NA_LABELS[]   = { "未启用(固件不匹配)" };

static int32_t get_mode(void *ctx) { (void)ctx; return s_fw_ok ? s_mode : 0; }
static void set_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (!s_fw_ok) return;
    __atomic_store_n(&s_mode, v ? 1 : 0, __ATOMIC_RELEASE);
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR ||
        api->struct_size < (uint32_t)(offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit)) ||
        !api->register_deinit || !api->hook_bl || !api->hook_remove)
        return -1;
    s_api = api;
    s_mode = 0;
    s_session_mean = 0u;
    s_k = 0u; s_frames = 0u; s_short = 0u; s_nids = 0u;
    s_fw_ok = fw_verify() ? 1u : 0u;

    if (api->register_deinit(lv_on_deinit) != 0)
        return -2;
    if (s_fw_ok && hook_all(api) != 0) {
        lv_on_deinit();
        s_fw_ok = 0u;
    }

    S5UiHandle l1 = api->ui_add_l1_tab("实时合成", FOURCC_LVCN);
    if (l1 < 0) return -10;

    static S5UiItemSpec item = {
            .plugin_fourcc = FOURCC_LVCN, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "合成方式",
            .enum_labels = MODE_LABELS, .enum_count = 2u,
            .ctx = 0, .get_val = get_mode, .set_val = set_mode,
    };
    if (!s_fw_ok) {
        item.enum_labels = NA_LABELS;
        item.enum_count = 1u;
    }
    if (api->ui_register_item(l1, &item) < 0)
        return -11;

    api->trace_push('C');
    api->log_str(s_fw_ok ? "[lvcnd] LVC lighten/mean ready\n" : "[lvcnd] fingerprint mismatch: inactive\n");
    return 0;
}
