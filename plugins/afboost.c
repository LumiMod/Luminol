/* AF Model Reload Counter [Diagnostic]: afboost.s5p (ABI v3)
 * Strict FAT32 8.3 Filename: afboost.s5p
 *
 * Ported from the Lucas-Qh-Lai/lumix-s5-all-in-one fork's "AI AF Tracking
 * Boost [Experimental]" feature (mod/mod_photo.c). IMPORTANT, found while
 * porting this: despite its name and menu description there, the source
 * code does not change any autofocus behaviour. It hooks the camera's own
 * function that reloads its AI subject-detection model from storage, counts
 * how many times that happens, and passes every call straight through to
 * the original function unmodified. No sensitivity value, detection model,
 * or inference parameter is ever touched. That mismatch is why it's kept
 * here as what it actually is -- a diagnostic hit counter, now with its
 * count genuinely shown on screen, which the source it was ported from
 * never did -- rather than re-presented as a performance feature it isn't.
 *
 * Disassembly-verified on stock Lumix DC-S5 (MC801 V2.90) 03_program.bin by
 * that source. Neither call site is referenced anywhere else in this repo
 * and neither falls inside any Luminol redline range (verified by
 * inspection, not re-disassembled from scratch here).
 *
 * Pure volatile RAM: disabling this plugin removes both hooks immediately.
 * Pulling the SD card or power-cycling also returns to 100% stock.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_AFPB 0x42504641u /* "AFPB" */

#define AF_HM_NW_CALLSITE  0x067E077Au /* bl <AF_NAND_LOAD_FN> -- 6-class subject detector */
#define AF_HM_SNG_CALLSITE 0x067E07A6u /* bl <AF_NAND_LOAD_FN> -- single/portrait detector */
#define AF_NAND_LOAD_FN    0x068099B6u

static const S5SysSvc  *s_sys  = 0;
static const S5HookSvc *s_hook = 0;
static const S5UiSvc   *s_ui   = 0;

static int32_t  s_enabled      = 0;
static uint32_t s_load_hits_nw  = 0u;
static uint32_t s_load_hits_sng = 0u;
static S5HookId s_hk_nw   = S5_HOOK_INVALID_ID;
static S5HookId s_hk_sng  = S5_HOOK_INVALID_ID;
static void    *s_next_nw  = 0;
static void    *s_next_sng = 0;

static uint32_t afpb_hook_nw(uint32_t rom_addr, void *dst_buf, uint32_t size, uint32_t a3) {
    s_load_hits_nw++;
    typedef uint32_t (*fn)(uint32_t, void *, uint32_t, uint32_t);
    return s_next_nw
        ? ((fn)(uintptr_t)((uint32_t)(uintptr_t)s_next_nw | 1u))(rom_addr, dst_buf, size, a3)
        : 0u;
}

static uint32_t afpb_hook_sng(uint32_t rom_addr, void *dst_buf, uint32_t size, uint32_t a3) {
    s_load_hits_sng++;
    typedef uint32_t (*fn)(uint32_t, void *, uint32_t, uint32_t);
    return s_next_sng
        ? ((fn)(uintptr_t)((uint32_t)(uintptr_t)s_next_sng | 1u))(rom_addr, dst_buf, size, a3)
        : 0u;
}

static void afpb_remove_hooks(void) {
    if (s_hook && s_hook->hook_remove) {
        if (s_hk_nw  != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_nw);
        if (s_hk_sng != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_sng);
    }
    s_hk_nw = s_hk_sng = S5_HOOK_INVALID_ID;
    s_next_nw = s_next_sng = 0;
}

static int32_t afpb_get_i32(void *ctx) {
    (void)ctx;
    return s_enabled;
}

static void afpb_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    int want = v ? 1 : 0;
    if (want == s_enabled)
        return;
    if (!want) {
        afpb_remove_hooks();
        s_enabled = 0;
    } else if (s_hook && s_hook->hook_bl &&
               s_hook->hook_bl(AF_HM_NW_CALLSITE, (void *)afpb_hook_nw, &s_hk_nw, &s_next_nw) == S5_HOOK_OK &&
               s_hook->hook_bl(AF_HM_SNG_CALLSITE, (void *)afpb_hook_sng, &s_hk_sng, &s_next_sng) == S5_HOOK_OK) {
        s_enabled = 1;
    } else {
        afpb_remove_hooks();
        s_enabled = 0;
        if (s_sys && s_sys->log_str)
            s_sys->log_str("[afboost] WARN: hook_bl failed, staying off\n");
    }
    if (s_ui && s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static void afpb_fmt_counts(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    s5_str_append(buf, &pos, cap, "6-class:");
    s5_str_append_u32(buf, &pos, cap, s_load_hits_nw);
    s5_str_append(buf, &pos, cap, " Single:");
    s5_str_append_u32(buf, &pos, cap, s_load_hits_sng);
}

static const char *const AFPB_LABELS[2] = { "Off", "On (counting)" };

static int afpb_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys  = (const S5SysSvc  *)ctx->query_service(S5_SVC_SYS,  1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui   = (const S5UiSvc   *)ctx->query_service(S5_SVC_UI,   1u);
    if (!s_sys || !s_hook || !s_ui)
        return -1;

    s_enabled = 0;
    s_load_hits_nw = s_load_hits_sng = 0u;
    afpb_remove_hooks();

    S5UiHandle l1 = s_ui->add_l1_tab("AF Reload Count", FOURCC_AFPB);
    if (l1 < 0)
        return -10;

    static const S5UiItemSpec items[2] = {
        {
            .plugin_fourcc = FOURCC_AFPB, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "AF Model Reload Counter [Diagnostic]",
            .enum_labels = AFPB_LABELS, .enum_count = 2u,
            .ctx = 0, .get_val = afpb_get_i32, .set_val = afpb_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_AFPB, .item_id = 2u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "Reload Counts",
            .format_val = afpb_fmt_counts,
        },
    };
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11;
    }

    s_sys->trace_push('A');
    s_sys->log_str("[afboost] AF model reload counter ready (diagnostic only, "
                   "does not change AF behaviour)\n");
    return 0;
}

static void afpb_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    afpb_remove_hooks();
    s_enabled = 0;
}

static const S5PluginDesc g_afpb_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "afboost",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = afpb_on_register,
    .on_config_ready = 0,
    .on_deinit       = afpb_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_afpb_desc;
}
