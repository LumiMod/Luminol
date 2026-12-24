/* plugins/af_damping/af_damping.c — Standalone Luminol ABI v3 (S5P3) Plugin
 *
 * Monotonic Anti-Pulse Wobble Damping + Zero-Latency Unidirectional Release for Lumix DC-S5 (V2.90)
 *
 * Uses ONLY standard S5P3 services (HOK3 + UI3 + KV3) and disassembly-verified MC801 V2.90 addresses
 * strictly outside the protected boot/loader region (> 0x064759BE):
 *   - BL Hook Site : 0x0661148E (bl 0x066267B8, State-2 wobble step generator)
 *   - 0x090C6094   : half-shutter / AF-ON active flag (!= 0 -> 100% stock passthrough)
 *   - 0x08B30E10   : s16 wobble amplitude (preserved in static limit-cycles to keep DFD SNR)
 *   - 0x08B30E14   : s16 wobble shift (monotonically damped on alternating 0101 reversals)
 *   - 0x08B30E5A/B/C: 8-frame hardware forward/backward/hold vote bitmaps
 *
 * Zero VFP/NEON, atomic hook rollback via HOK3 on unload!
 */
#include <stdint.h>
#include "s5_p3_abi.h"

#define AFD_FOURCC          0x44464153u /* "SAFD" */
#define AFD_WOBBLE_BL_VA    0x0661148Eu
#define AFD_HALF_SHUTTER_VA 0x090C6094u
#define AFD_WOBBLE_AMP_VA   0x08B30E10u
#define AFD_WOBBLE_SHIFT_VA 0x08B30E14u
#define AFD_VOTE_FWD_VA     0x08B30E5Au
#define AFD_VOTE_BWD_VA     0x08B30E5Bu
#define AFD_VOTE_HOLD_VA    0x08B30E5Cu

typedef void (*afd_orig_fn)(void);

static const S5P3HookSvc *s_hook  = 0;
static const S5P3KvSvc   *s_kv    = 0;
static const S5P3UiSvc   *s_ui    = 0;
static S5P3Handle         s_hk    = S5P3_INVALID_HANDLE;
static S5P3Handle         s_kv_h  = S5P3_INVALID_HANDLE;
static S5P3Handle         s_page  = S5P3_INVALID_HANDLE;
static S5P3Handle         s_items[4];
static void              *s_orig_fn = 0;

static uint8_t  s_enable     = 0u; /* Default OFF until user opts in */
static uint8_t  s_damp_lvl   = 1u; /* 0=Gentle, 1=Standard, 2=Strong */
static uint8_t  s_vote_lvl   = 1u; /* 0=2-vote, 1=3-vote, 2=4-vote */
static int8_t   s_prev_dir   = 0;
static uint8_t  s_uni_streak = 0u;
static uint8_t  s_rev_streak = 0u;
static uint32_t s_hits       = 0u;

static void afd_copy(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0u || !src) return;
    uint32_t i = 0u;
    while (src[i] && i + 1u < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static void afd_wobble_hook(void) {
    if (s_orig_fn != 0) {
        ((afd_orig_fn)(uintptr_t)((uintptr_t)s_orig_fn | 1u))();
    }
    if (!s_enable) return;
    /* Half-press shutter / AF-ON: 100% stock passthrough for crisp stills AF */
    if (*(const volatile uint32_t *)(uintptr_t)AFD_HALF_SHUTTER_VA != 0u) return;

    volatile int16_t *p_shift = (volatile int16_t *)(uintptr_t)AFD_WOBBLE_SHIFT_VA;
    int32_t shift = (int32_t)(*p_shift);
    s_hits++;

    uint8_t v_fwd  = *(const volatile uint8_t *)(uintptr_t)AFD_VOTE_FWD_VA;
    uint8_t v_bwd  = *(const volatile uint8_t *)(uintptr_t)AFD_VOTE_BWD_VA;
    uint8_t v_hold = *(const volatile uint8_t *)(uintptr_t)AFD_VOTE_HOLD_VA;
    int static_lc = (((v_fwd & 0x0Fu) != 0u) && ((v_bwd & 0x0Fu) != 0u)) || ((v_hold & 0x07u) == 0x07u);

    int8_t dir = (shift > 0) ? 1 : (shift < 0) ? -1 : 0;
    if (dir == 0) {
        s_uni_streak = 0u;
        return;
    }

    uint8_t req_votes = (s_vote_lvl == 0u) ? 2u : (s_vote_lvl >= 2u ? 4u : 3u);
    if (dir == s_prev_dir) {
        if (s_uni_streak < 255u) s_uni_streak++;
        if (s_uni_streak >= req_votes) s_rev_streak = 0u;
    } else if (s_prev_dir != 0) {
        s_uni_streak = 0u;
        if (s_rev_streak < 8u) s_rev_streak++;
    }
    s_prev_dir = dir;

    if (s_rev_streak > 0u || static_lc) {
        static const uint16_t k_q8[3][4] = {
            { 224u, 192u, 160u, 128u },
            { 192u, 144u,  96u,  64u },
            { 160u, 104u,  56u,  32u },
        };
        uint32_t dl = (s_damp_lvl <= 2u) ? s_damp_lvl : 1u;
        uint32_t ri = (s_rev_streak > 0u) ? ((s_rev_streak > 4u) ? 3u : (uint32_t)(s_rev_streak - 1u)) : 1u;
        int32_t damped = (shift * (int32_t)k_q8[dl][ri]) >> 8;
        *p_shift = (int16_t)damped;
    }
}

static void afd_sync_hook(void) {
    if (!s_hook) return;
    if (s_enable && s_hk < 0 && s_hook->hook_bl) {
        S5P3Handle id = S5P3_INVALID_HANDLE;
        if (s_hook->hook_bl(AFD_WOBBLE_BL_VA, (void *)afd_wobble_hook, &id, &s_orig_fn) == 0) {
            s_hk = id;
        }
    } else if (!s_enable && s_hk >= 0 && s_hook->hook_remove) {
        (void)s_hook->hook_remove(s_hk);
        s_hk = S5P3_INVALID_HANDLE;
        s_orig_fn = 0;
    }
}

static void afd_save_kv(void) {
    if (!s_kv || s_kv_h < 0 || !s_kv->set_u32) return;
    uint32_t v = ((uint32_t)(s_enable & 1u)) | ((uint32_t)(s_damp_lvl & 3u) << 4) | ((uint32_t)(s_vote_lvl & 3u) << 8);
    (void)s_kv->set_u32(s_kv_h, "cfg", v);
    if (s_kv->flush) (void)s_kv->flush();
}

static int32_t afd_get_en(void *c)   { (void)c; return (int32_t)s_enable; }
static int32_t afd_get_dl(void *c)   { (void)c; return (int32_t)s_damp_lvl; }
static int32_t afd_get_vl(void *c)   { (void)c; return (int32_t)s_vote_lvl; }
static void afd_set_en(void *c, int32_t v) { (void)c; s_enable = v ? 1u : 0u; afd_sync_hook(); afd_save_kv(); }
static void afd_set_dl(void *c, int32_t v) { (void)c; s_damp_lvl = (uint8_t)((v < 0) ? 2 : (v > 2 ? 0 : v)); afd_save_kv(); }
static void afd_set_vl(void *c, int32_t v) { (void)c; s_vote_lvl = (uint8_t)((v < 0) ? 2 : (v > 2 ? 0 : v)); afd_save_kv(); }

static void afd_fmt_en(void *c, char *b, uint32_t cap) { (void)c; afd_copy(b, cap, s_enable ? "ON" : "OFF"); }
static void afd_fmt_dl(void *c, char *b, uint32_t cap) { (void)c; static const char *const k[3] = {"Gentle","Standard","Strong"}; afd_copy(b, cap, k[s_damp_lvl % 3u]); }
static void afd_fmt_vl(void *c, char *b, uint32_t cap) { (void)c; static const char *const k[3] = {"2-Vote","3-Vote","4-Vote"}; afd_copy(b, cap, k[s_vote_lvl % 3u]); }
static void afd_fmt_st(void *c, char *b, uint32_t cap) { (void)c; afd_copy(b, cap, (s_hk >= 0) ? "Hooked" : "Idle"); }

static int afd_on_register(const S5P3Ctx *ctx) {
    for (uint32_t i = 0u; i < 4u; ++i) s_items[i] = S5P3_INVALID_HANDLE;
    s_hook = (const S5P3HookSvc *)ctx->query_service(S5P3_SVC_HOOK, 1u);
    s_kv   = (const S5P3KvSvc   *)ctx->query_service(S5P3_SVC_KV, 1u);
    s_ui   = (const S5P3UiSvc   *)ctx->query_service(S5P3_SVC_UI, 1u);
    if (s_kv && s_kv->open_self) s_kv_h = s_kv->open_self();
    if (s_ui && s_ui->create_page && s_ui->register_item) {
        s_page = s_ui->create_page("AF-C Anti-Pulse Damping", AFD_FOURCC);
        if (s_page >= 0) {
            S5P3UiItemSpec sp;
            for (uint32_t i = 0u; i < 4u; ++i) {
                uint8_t *raw = (uint8_t *)&sp;
                for (uint32_t k = 0u; k < sizeof(sp); ++k) raw[k] = 0u;
                sp.plugin_fourcc = AFD_FOURCC;
                sp.item_id = (uint16_t)(i + 1u);
                if (i == 0u) { sp.kind = 0u; sp.label = "Anti-Pulse Damping"; sp.get_val = afd_get_en; sp.set_val = afd_set_en; sp.format_val = afd_fmt_en; }
                if (i == 1u) { sp.kind = 1u; sp.label = "Damping Strength"; sp.enum_count = 3u; sp.get_val = afd_get_dl; sp.set_val = afd_set_dl; sp.format_val = afd_fmt_dl; }
                if (i == 2u) { sp.kind = 1u; sp.label = "Release Votes"; sp.enum_count = 3u; sp.get_val = afd_get_vl; sp.set_val = afd_set_vl; sp.format_val = afd_fmt_vl; }
                if (i == 3u) { sp.kind = 5u; sp.label = "Hook Status"; sp.format_val = afd_fmt_st; }
                s_items[i] = s_ui->register_item(s_page, &sp);
            }
        }
    }
    return 0;
}

static void afd_on_config_ready(const S5P3Ctx *ctx) {
    (void)ctx;
    if (s_kv && s_kv_h >= 0 && s_kv->get_u32) {
        uint32_t v = 0u;
        if (s_kv->get_u32(s_kv_h, "cfg", &v) == 0) {
            s_enable   = (uint8_t)(v & 1u);
            s_damp_lvl = (uint8_t)((v >> 4) & 3u); if (s_damp_lvl > 2u) s_damp_lvl = 1u;
            s_vote_lvl = (uint8_t)((v >> 8) & 3u); if (s_vote_lvl > 2u) s_vote_lvl = 1u;
        }
    }
    afd_sync_hook();
}

static void afd_on_deinit(const S5P3Ctx *ctx, s5p3_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    s_enable = 0u;
    if (s_hk >= 0 && s_hook && s_hook->hook_remove) {
        (void)s_hook->hook_remove(s_hk);
        s_hk = S5P3_INVALID_HANDLE;
    }
    if (s_ui && s_ui->unregister_item) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (s_items[i] >= 0) { s_ui->unregister_item(s_items[i]); s_items[i] = S5P3_INVALID_HANDLE; }
        }
    }
    s_orig_fn = 0; s_page = S5P3_INVALID_HANDLE; s_kv_h = S5P3_INVALID_HANDLE;
}

static const S5P3Desc g_afd_desc = {
    .magic = S5P3_DESC_MAGIC, .abi_major = S5P3_ABI_MAJOR, .name = "AFDAMP", .flags = 0u,
    .on_register = afd_on_register, .on_config_ready = afd_on_config_ready, .on_deinit = afd_on_deinit,
};

__attribute__((section(".text.entry"), used))
const S5P3Desc *s5_plugin_entry(void) { return &g_afd_desc; }
