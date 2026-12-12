/* 1-Tap False Color Plugin: falseclr.s5p (strict FAT32 8.3, Native ABI v3)
 *
 * Port of S5 Unlocker FALSECLR.S5P (API v1.1) onto Luminol ABI v3.
 * Unlocker armed a host LCD View Assist hook via set_view_assist(0x80/0x81, slot);
 * Luminol has no such service, so this port hooks the documented Live View LUT
 * apply callsite directly (same site lut17 uses, chained in LIST.TXT order):
 *
 *   - In Live View (disp_mode != 2), when stock View Assist would turn LCD OFF
 *     (lcd_en == 0) from a Monitoring LUT slot (1..3), redirect LCD to the
 *     False Color slot (SET4 by default) instead of turning View Assist off.
 *   - HDMI View Assist and Playback remain 100% untouched.
 *   - Selecting the False Color slot + View Assist OFF remains the stock
 *     escape hatch to raw V-Log (slot == false_color_slot passes through).
 *   - Only fires in V-Log / custom LUT styles (0x0A/0x0B, 0x1E..0x27).
 *
 * Zero raw firmware addresses beyond the verified lv_lut_apply callsite
 * (0x066AE7DC, inside 0x066AE6EC) and documented VA RAM globals.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"
#include "common/s5_photo_cdu.h"

#define FOURCC_FCLR                 0x524C4346u /* "FCLR" */

/* Verified MC801 V2.90 Live View / View Assist addresses (see s5_lv_lut.h) */
#define VA_LV_LUT_APPLY_CALL        0x066AE7DCu /* BL 0x066AE6BC inside 0x066AE6EC */
#define VA_LV_DISP_MODE             0x08AA0CA7u /* 2 = Playback/Auto Review, !=2 = Live View */
#define VA_LUT_SLOT_U8              0x08CC576Au /* u8: active Monitoring LUT slot 1..4 */
#define VA_VA_LCD_EN_U8             0x08CC576Bu /* u8: LCD View Assist enable */

typedef void (*fc_apply_fn)(uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en);

static const S5SysSvc   *s_sys   = 0;
static const S5UiSvc    *s_ui    = 0;
static const S5HookSvc  *s_hook  = 0;
static const S5KvSvc    *s_kvsvc = 0;
static S5KvHandle        s_kv    = S5_KV_INVALID_HANDLE;
static fc_apply_fn       s_next_apply = 0;
static S5HookId          s_hk_apply   = S5_HOOK_INVALID_ID;

static int32_t  s_enabled   = 1; /* 1 = armed (default), 0 = disarmed */
static int32_t  s_fc_slot   = 4; /* False Color slot 1..4 (default 4 = SET4) */
static uint32_t s_redirects = 0u;
static uint8_t  s_deinited  = 0u;

static const char *const FC_SLOT_LABELS[4] = {
    "SET1", "SET2", "SET3", "SET4",
};

static inline uint8_t fc_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

/* Chained hook at the lv_lut_apply callsite. Runs in LIST.TXT order relative
 * to lut17 (which also hooks this site): if lut17 is enabled and owns Slot 1,
 * it rewrites (slot,lcd,hdmi) to (1,1,1) before calling us, so lcd_en==0
 * here means lut17 is off/bypassed and stock VA is really turning off. */
static void fc_lv_lut_apply_hook(uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en) {
    if (!s_deinited && s_enabled && lcd_en == 0u && hdmi_en != 0u) {
        uint8_t disp_mode = fc_rd8(VA_LV_DISP_MODE);
        uint8_t cur_slot  = fc_rd8(VA_LUT_SLOT_U8);
        uint8_t style     = s5_photo_style_read();
        if (disp_mode != 2u && cur_slot >= 1u && cur_slot <= 4u &&
            (int32_t)cur_slot != s_fc_slot &&
            (s5_photo_style_is_vlog(style) || s5_photo_style_is_lut_custom(style))) {
            s_redirects++;
            if (s_next_apply)
                s_next_apply((uint32_t)s_fc_slot, 1u, hdmi_en);
            return;
        }
    }
    if (s_next_apply)
        s_next_apply(slot, lcd_en, hdmi_en);
}

static int32_t fc_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void fc_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    s_enabled = v ? 1 : 0;
}

static void fc_set_slot(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 3) v = 3;
    s_fc_slot = v + 1;
}

static void fc_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    if (!s_enabled) {
        s5_str_append(buf, &pos, cap, "Disarmed");
        return;
    }
    s5_str_append(buf, &pos, cap, "Armed -> SET");
    s5_str_append_u32(buf, &pos, cap, (uint32_t)s_fc_slot);
    s5_str_append(buf, &pos, cap, " (");
    s5_str_append_u32(buf, &pos, cap, s_redirects);
    s5_str_append(buf, &pos, cap, "x)");
}

static void fc_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    (void)reason;
    s_deinited = 1u;
    s5_dmb_sy();
    if (s_hook && s_hook->hook_remove && s_hk_apply != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_apply);
        s_hk_apply = S5_HOOK_INVALID_ID;
    }
}

static int fc_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_kvsvc = (const S5KvSvc    *)ctx->query_service(S5_SVC_KV,    1u);
    if (!s_sys || !s_ui || !s_hook)
        return -1;

    s_enabled   = 1;
    s_fc_slot   = 4;
    s_redirects = 0u;
    s_deinited  = 0u;
    s_next_apply = 0;
    s_hk_apply   = S5_HOOK_INVALID_ID;

    /* Pre-load persisted values before hooking so a disarmed plugin never
     * redirects even transiently at boot. */
    s_kv = S5_KV_INVALID_HANDLE;
    if (s_kvsvc && s_kvsvc->open_self && s_kvsvc->get_i32) {
        s_kv = s_kvsvc->open_self();
        if (s_kv != S5_KV_INVALID_HANDLE) {
            int32_t v = 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.1", &v) == S5_KV_OK)
                s_enabled = v ? 1 : 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.2", &v) == S5_KV_OK && v >= 1 && v <= 4)
                s_fc_slot = v;
        }
    }

    if (s_hook->hook_bl(VA_LV_LUT_APPLY_CALL, (void *)fc_lv_lut_apply_hook,
                        &s_hk_apply, (void **)&s_next_apply) != S5_HOOK_OK)
        return -2;

    S5UiHandle l1 = s_ui->add_l1_tab("False Color", FOURCC_FCLR);
    if (l1 < 0) {
        fc_on_deinit(ctx, S5_DEINIT_UNLOAD);
        return -10;
    }

    static const S5UiItemSpec items[3] = {
        {
            .plugin_fourcc = FOURCC_FCLR, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "1-Tap False Color", .ctx = &s_enabled,
            .get_val = fc_get_i32, .set_val = fc_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_FCLR, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "False Color Slot",
            .enum_labels = FC_SLOT_LABELS, .enum_count = 4u,
            .ctx = &s_fc_slot, .get_val = fc_get_i32, .set_val = fc_set_slot,
        },
        {
            .plugin_fourcc = FOURCC_FCLR, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "Status", .format_val = fc_fmt_status,
        },
    };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            fc_on_deinit(ctx, S5_DEINIT_UNLOAD);
            return -11;
        }
    }

    s_sys->trace_push('F');
    s_sys->log_str("[falseclr] 1-tap false color armed\n");
    return 0;
}

static const S5PluginDesc g_fc_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "falseclr",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = fc_on_register,
    .on_config_ready = 0,
    .on_deinit       = fc_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry"), used))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_fc_desc;
}
