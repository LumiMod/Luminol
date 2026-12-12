/* Live Electronic ND (ND2 / ND4 / ND8 / ND16): livend.s5p (ABI v3)
 * Strict FAT32 8.3 Filename: livend.s5p
 *
 * Ported from the Lucas-Qh-Lai/lumix-s5-all-in-one fork's mod/mod_photo.c
 * (its own LVCND feature), which disassembly-verified this call site on
 * stock Lumix DC-S5 (MC801 V2.90) 03_program.bin:
 *   - 0x06794B3E: a `bl` call site to the live-view Bayer frame accumulator
 *     leaf function at 0x067949AA. Hooking it lets this plugin blend each
 *     new live-view frame into a running accumulator before the stock
 *     pipeline sees it, the same averaging a real neutral-density filter and
 *     a slower shutter would produce -- but done entirely in software, on
 *     whichever shutter speed is already dialed in.
 * This address is not referenced anywhere else in this repo and is not
 * inside any Luminol redline range (verified by inspection, not
 * re-disassembled from scratch here).
 *
 * Pure volatile RAM: disabling this plugin (or setting it to Off) removes
 * the hook via Luminol's own hook_bl/hook_remove bookkeeping, restoring the
 * original call immediately. Pulling the SD card or power-cycling returns
 * the camera to 100% stock.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_LVND 0x444E564Cu /* "LVND" */

#define LVND_CS_LEAF 0x06794B3Eu /* bl call site, live-view Bayer accumulator */
#define LVND_FN_LEAF 0x067949AAu /* original leaf function (stock passthrough) */

#define LVND_STOPS_OFF  0
#define LVND_STOPS_MAX  4
#define LVND_STOPS_COUNT 5u

static const S5SysSvc  *s_sys  = 0;
static const S5HookSvc *s_hook = 0;
static const S5UiSvc   *s_ui   = 0;

static int32_t   s_stops    = LVND_STOPS_OFF;
static uint32_t  s_seed     = 0x6C8E9CF5u;
static S5HookId  s_hook_id  = S5_HOOK_INVALID_ID;
static void     *s_next_fn  = 0;

/* Stochastic 14-bit Bayer accumulator blend: averages the new live-view
 * frame into the running accumulator with 2-bit ordered dithering to avoid
 * banding, the same algorithm already camera-tested in the all-in-one fork
 * this was ported from. 1/(2^stops) of each new frame is blended in, so
 * higher "stops" settles toward a longer effective exposure more slowly but
 * reaches a stronger blur. */
static void lvnd_leaf_hook(const uint32_t *new_bayer, const uint32_t *acc_bayer,
                           uint32_t *dst_bayer, uint32_t lanes) {
    if (s_stops == LVND_STOPS_OFF) {
        typedef void (*orig_leaf_fn)(const uint32_t *, const uint32_t *, uint32_t *, uint32_t);
        if (s_next_fn)
            ((orig_leaf_fn)(uintptr_t)((uint32_t)(uintptr_t)s_next_fn | 1u))(new_bayer, acc_bayer, dst_bayer, lanes);
        return;
    }
    uint32_t shift = (s_stops > LVND_STOPS_MAX) ? (uint32_t)LVND_STOPS_MAX : (uint32_t)s_stops;
    uint32_t denom = 1u << shift;
    uint32_t weight_new = 1u;
    uint32_t seed = s_seed ? s_seed : 0x6C8E9CF5u;

    for (uint32_t i = 0u; i < lanes * 4u; ++i) {
        seed = seed * 1664525u + 1013904223u;
        uint32_t a = acc_bayer[i];
        uint32_t n = new_bayer[i];
        uint32_t dither = (seed >> 28) & 0x3u;
        uint32_t lo = ((a & 0x3FFFu) * (denom - weight_new) + (n & 0x3FFFu) * weight_new + dither) >> shift;
        uint32_t hi = (((a >> 14) & 0x3FFFu) * (denom - weight_new) + ((n >> 14) & 0x3FFFu) * weight_new + dither) >> shift;
        dst_bayer[i] = (lo & 0x3FFFu) | ((hi & 0x3FFFu) << 14) | (a & 0xF0000000u);
    }
    s_seed = seed;
}

static int lvnd_hook_install(void) {
    if (s_hook_id != S5_HOOK_INVALID_ID)
        return 1;
    if (!s_hook || !s_hook->hook_bl)
        return 0;
    return s_hook->hook_bl(LVND_CS_LEAF, (void *)lvnd_leaf_hook, &s_hook_id, &s_next_fn) == S5_HOOK_OK;
}

static void lvnd_hook_remove(void) {
    if (s_hook_id != S5_HOOK_INVALID_ID && s_hook && s_hook->hook_remove) {
        (void)s_hook->hook_remove(s_hook_id);
    }
    s_hook_id = S5_HOOK_INVALID_ID;
    s_next_fn = 0;
}

static int32_t lvnd_get_i32(void *ctx) {
    (void)ctx;
    return s_stops;
}

static void lvnd_set_stops(void *ctx, int32_t v) {
    (void)ctx;
    if (v < LVND_STOPS_OFF) v = LVND_STOPS_OFF;
    if (v > LVND_STOPS_MAX) v = LVND_STOPS_MAX;

    if (v != LVND_STOPS_OFF && s_hook_id == S5_HOOK_INVALID_ID) {
        if (!lvnd_hook_install()) {
            if (s_sys && s_sys->log_str)
                s_sys->log_str("[livend] WARN: hook_bl failed, staying off\n");
            s_stops = LVND_STOPS_OFF;
            if (s_ui && s_ui->is_open && s_ui->is_open())
                s_ui->invalidate();
            return;
        }
    } else if (v == LVND_STOPS_OFF) {
        lvnd_hook_remove();
    }
    s_stops = v;
    if (s_ui && s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static const char *const LVND_LABELS[5] = {
    "Off", "ND2 (-1EV)", "ND4 (-2EV)", "ND8 (-3EV)", "ND16 (-4EV)",
};

static int lvnd_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys  = (const S5SysSvc  *)ctx->query_service(S5_SVC_SYS,  1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui   = (const S5UiSvc   *)ctx->query_service(S5_SVC_UI,   1u);
    if (!s_sys || !s_hook || !s_ui)
        return -1;

    s_stops   = LVND_STOPS_OFF;
    s_seed    = 0x6C8E9CF5u;
    s_hook_id = S5_HOOK_INVALID_ID;
    s_next_fn = 0;

    S5UiHandle l1 = s_ui->add_l1_tab("Live ND", FOURCC_LVND);
    if (l1 < 0)
        return -10;

    static const S5UiItemSpec items[1] = {
        {
            .plugin_fourcc = FOURCC_LVND, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Live Electronic ND",
            .enum_labels = LVND_LABELS, .enum_count = LVND_STOPS_COUNT,
            .ctx = 0, .get_val = lvnd_get_i32, .set_val = lvnd_set_stops,
        },
    };
    if (s_ui->register_item(l1, &items[0]) < 0)
        return -11;

    s_sys->trace_push('N');
    s_sys->log_str("[livend] Live Electronic ND ready (ND2..ND16)\n");
    return 0;
}

static void lvnd_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    lvnd_hook_remove();
    s_stops = LVND_STOPS_OFF;
}

static const S5PluginDesc g_lvnd_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "livend",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = lvnd_on_register,
    .on_config_ready = 0,
    .on_deinit       = lvnd_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_lvnd_desc;
}
