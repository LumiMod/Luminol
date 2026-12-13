/* Live Synchro Scan Plugin: synchro.s5p (strict FAT32 8.3, Native ABI v3)
 *
 * Port of S5 Unlocker SYNCHRO.S5P (API v1.1) onto Luminol ABI v3.
 * Unlocker read exposure via host get_exposure_info() and applied fine
 * shutter via host set_shutter_synchro(). Luminol has neither service, so
 * this port uses the firmware globals/functions recovered from the
 * S5UCORE.BIN host implementation (MC801 V2.90):
 *
 *   Exposure (get_exposure_info @ S5UCORE 0x07EE9615):
 *     iso            u16 @ 0x08CC1944 (+0x14 from 0x08CC1930)
 *     shutter_tv_q88 u16 @ 0x08CC1936 (+0x06)
 *     aperture_av_q88 u16 @ 0x08CC1930 (+0x00)
 *     qid            u16 @ 0x08CC2038
 *     tg_hmax/vmax/shs1 u16 @ 0x08B44218 (+0x00/+0x04/+0x80)
 *     mode_dial      u8  @ 0x08CC1930-0x110 = 0x08CC1820
 *     ss_gain_mode   u8  @ 0x08CC57BE-0x110 = 0x08CC56AE (0=SEC/ISO,1=ANGLE/ISO,2=SEC/dB)
 *     shutter_ui_tv  u16 @ 0x08CC57BE
 *     shutter_angle  u16 @ 0x08CC57BE+0x730 = 0x08CC5EEE (0.01 deg units)
 *
 *   Synchro apply (set_shutter_synchro @ S5UCORE 0x07EE95A8):
 *     state block at 0x07F0633C: +0x00 active u8, +0x04 applied u8, +0x08 dhz u32
 *     hook installed at 0x066F4CA2 (inside 0x066F4Cxx shutter calc) by
 *     S5UCORE helper 0x07EE9810; the hook reads the state block each frame.
 *     dhz == 0 (or active == 0) = stock behavior.
 *
 * Behavior (unchanged from Unlocker):
 *   - SEC/ISO or SEC/dB: dormant, zero OSD, stock shutter.
 *   - ANGLE/ISO: rear wheel becomes a live +/-0.1 Hz synchro dial (ISO stays
 *     on screen), readout pill in the top status bar, auto-hidden in
 *     Menus & Playback. Seeds from 180-degree fps (2*fps) or APEX Tv.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_SYNC                 0x434E5953u /* "SYNC" */

/* Verified MC801 V2.90 exposure / synchro addresses (from S5UCORE.BIN) */
#define VA_EXP_ISO                  0x08CC1944u /* u16 */
#define VA_EXP_TV                   0x08CC1936u /* u16 Q8.8 APEX Tv */
#define VA_EXP_AV                   0x08CC1930u /* u16 Q8.8 APEX Av */
#define VA_EXP_QID                  0x08CC2038u /* u16 active video QID */
#define VA_EXP_QID_FALLBACK         0x08CC5534u /* u16 primary MOV QID */
#define VA_TG_HMAX                  0x08B44218u /* u16 (+0x04 vmax, +0x80 shs1) */
#define VA_MODE_DIAL                0x08CC1820u /* u8 (0x12 = Creative Video) */
#define VA_SS_GAIN_MODE             0x08CC56AEu /* u8: 0=SEC/ISO 1=ANGLE/ISO 2=SEC/dB */
#define VA_SHUTTER_UI_TV            0x08CC57BEu /* u16 Q8.8 */
#define VA_SHUTTER_ANGLE            0x08CC5EEEu /* u16 0.01 deg (18000 = 180.0) */
#define VA_QID_FPS_IDX_BASE         0x08AA409Cu /* 40 B/entry; +0x31 u32 fps index 0..7 */
#define VA_SYNC_STATE               0x07F0633Cu /* +0 active u8, +4 applied u8, +8 dhz u32 */
#define VA_SYNC_HOOK_SITE           0x066F4CA2u /* function entry (push.w prologue); S5UCORE patches inline (0x07EE9810) */
#define VA_VA_MODE_U8               0x08AA0CA7u /* 1=Rec/LV, 2=Playback */
#define VA_OSD_STATE_BASE           0x0B392E90u
#define VA_OSD_SCREEN_ID            0x0B392E98u /* 0x1001=LiveView, 0x3001=Playback */
#define VA_OSD_MOVIE_REC            0x0B3939D8u /* u8: 1=actively recording */

#define SYNC_SS_GAIN_ANGLE_ISO      1u
#define SYNC_MIN_DHZ                240u    /*   24.0 Hz */
#define SYNC_MAX_DHZ                25000u  /* 2500.0 Hz */
#define SYNC_TIMER_MS               20u     /* 50 Hz poll (matches Unlocker standby tick) */
#define SYNC_PILL_BG                0x060A0EF2u /* smoked glass ~95% (cinhud RGBA_PILL_BG family) */

typedef void (*sync_hook_fn)(void);

static const S5SysSvc   *s_sys   = 0;
static const S5UiSvc    *s_ui    = 0;
static const S5SchedSvc *s_sched = 0;
static const S5HookSvc  *s_hook  = 0;
static const S5KvSvc    *s_kvsvc = 0;
static S5KvHandle        s_kv    = S5_KV_INVALID_HANDLE;
static S5SchedHandle     s_timer = S5_SCHED_INVALID_HANDLE;
static S5UiHandle        s_hud   = S5_UI_INVALID_HANDLE;
static sync_hook_fn      s_next_hook = 0;
static S5HookId          s_hk_sync   = S5_HOOK_INVALID_ID;

static int32_t  s_enabled    = 1;
static int32_t  s_step_dhz   = 1;   /* 0.1 Hz per wheel click */
static int32_t  s_start_dhz  = 0;   /* 0 = auto-seed, else e.g. 600 = 60.0 Hz */
static uint32_t s_target_dhz = 600u;
static uint16_t s_last_angle = 0u;
static uint16_t s_last_qid   = 0u;
static uint8_t  s_active     = 0u;
static uint8_t  s_lv_ready   = 0u;
static uint8_t  s_deinited   = 0u;
static volatile uint8_t s_in_poll = 0u;

static inline uint8_t sy_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline uint16_t sy_rd16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

/* FPS index -> (num, den) tables from S5UCORE 0x07EEA794 / 0x07EEA7B4. */
static const uint32_t k_fps_num[8] = { 1001u, 1u, 1u, 1001u, 1001u, 1u, 1u, 1001u };
static const uint32_t k_fps_den[8] = { 1000u, 1u, 1u, 1000u, 1000u, 1u, 1u, 1000u };

static uint32_t sy_seed_dhz_from_tv(uint16_t tv_q88) {
    static const uint16_t pow2_lut[17] = {
        1024u, 1069u, 1117u, 1166u, 1218u, 1272u, 1328u, 1387u,
        1448u, 1512u, 1579u, 1649u, 1722u, 1798u, 1878u, 1961u, 2048u
    };
    uint32_t whole = (uint32_t)(tv_q88 >> 8);
    if (whole < 4u) return SYNC_MIN_DHZ;
    if (whole > 12u) return SYNC_MAX_DHZ;
    uint32_t frac = (uint32_t)(tv_q88 & 0xFFu);
    uint32_t idx  = frac >> 4;
    uint32_t rem  = frac & 0xFu;
    uint32_t v    = (uint32_t)pow2_lut[idx] +
                    ((((uint32_t)pow2_lut[idx + 1u] - (uint32_t)pow2_lut[idx]) * rem) >> 4);
    uint32_t dhz  = (((v * 10u) << whole) + 512u) >> 10;
    if (dhz < SYNC_MIN_DHZ) return SYNC_MIN_DHZ;
    if (dhz > SYNC_MAX_DHZ) return SYNC_MAX_DHZ;
    return dhz;
}

static uint32_t sy_seed_dhz_from_fps_or_tv(uint16_t tv_q88) {
    uint16_t qid = sy_rd16(VA_EXP_QID);
    if (qid == 0u) qid = sy_rd16(VA_EXP_QID_FALLBACK);
    qid &= 0x7FFFu;
    if (qid >= 1u && qid <= 446u) {
        uint32_t fidx = *(const volatile uint32_t *)(uintptr_t)
            (VA_QID_FPS_IDX_BASE + (uint32_t)qid * 40u + 0x31u);
        if (fidx <= 7u) {
            uint32_t num = k_fps_num[fidx];
            uint32_t den = k_fps_den[fidx];
            if (num > 0u && den > 0u) {
                /* 180 deg = 2 * fps -> in 0.1 Hz units: 20 * num / den (division-free). */
                uint32_t n = num * 20u + (den >> 1);
                uint32_t dhz = 0u;
                uint32_t rem = 0u;
                for (int i = 31; i >= 0; --i) {
                    rem = (rem << 1) | ((n >> (uint32_t)i) & 1u);
                    if (rem >= den) {
                        rem -= den;
                        dhz |= (1u << (uint32_t)i);
                    }
                }
                if (dhz >= SYNC_MIN_DHZ && dhz <= SYNC_MAX_DHZ)
                    return dhz;
            }
        }
    }
    return sy_seed_dhz_from_tv(tv_q88);
}

/* Write synchro state block (S5UCORE set_shutter_synchro semantics). */
static void sy_apply_state(uint32_t dhz) {
    volatile uint8_t *st = (volatile uint8_t *)(uintptr_t)VA_SYNC_STATE;
    if (dhz == 0u) {
        st[0] = 0u;
        *(volatile uint32_t *)(uintptr_t)(VA_SYNC_STATE + 8u) = 0u;
        st[4] = 1u;
        return;
    }
    *(volatile uint32_t *)(uintptr_t)(VA_SYNC_STATE + 8u) = dhz;
    st[0] = 1u;
    st[4] = 1u;
}

/* Inline hook at 0x066F4CA2 (function entry, push.w prologue — NOT a BL
 * callsite, so hook_bl rejects it with NOT_BL; S5UCORE patches it inline
 * the same way). The trampoline preserves all caller regs/APSR, re-asserts
 * the synchro state block, then tail-jumps to the displaced prologue.
 * The stock function itself reads the state block (0x07F0633C) each call. */
static void sy_hook_tick_c(void) __asm__("sy_hook_tick_c_sym") __attribute__((used));
static void sy_hook_tick_c(void) {
    if (!s_deinited && s_active) {
        volatile uint8_t *st = (volatile uint8_t *)(uintptr_t)VA_SYNC_STATE;
        if (st[0] == 0u || *(volatile uint32_t *)(uintptr_t)(VA_SYNC_STATE + 8u) != s_target_dhz) {
            *(volatile uint32_t *)(uintptr_t)(VA_SYNC_STATE + 8u) = s_target_dhz;
            st[0] = 1u;
            st[4] = 1u;
        }
    }
}

__attribute__((naked, used))
static void sy_hook_shutter(void) {
    __asm__ volatile(
        "push.w {r0, r1, r2, r3, r6, r7, ip, lr}\n\t"
        "mrs    r6, APSR\n\t"
        "bl     sy_hook_tick_c_sym\n\t"
        "msr    APSR_nzcvq, r6\n\t"
        "pop.w  {r0, r1, r2, r3, r6, r7, ip, lr}\n\t"
        "ldr    ip, 1f\n\t"
        "ldr    ip, [ip]\n\t"
        "bx     ip\n\t"
        ".balign 4\n\t"
        "1: .word s_next_hook\n\t"
    );
}

static void sy_poll_dial(void) {
    if (s_deinited || !s_enabled) return;
    if (__sync_lock_test_and_set(&s_in_poll, 1u) != 0u) return;

    uint8_t ss_gain = sy_rd8(VA_SS_GAIN_MODE);
    if (ss_gain != SYNC_SS_GAIN_ANGLE_ISO) {
        if (s_active) {
            sy_apply_state(0u);
            s_active = 0u;
        }
        __sync_lock_release(&s_in_poll);
        return;
    }

    uint16_t tv_q88    = sy_rd16(VA_EXP_TV);
    uint16_t angle_q88 = sy_rd16(VA_SHUTTER_ANGLE);
    uint16_t qid       = sy_rd16(VA_EXP_QID);
    if (qid == 0u) qid = sy_rd16(VA_EXP_QID_FALLBACK);
    qid &= 0x7FFFu;

    if (tv_q88 == 0u || tv_q88 == 0x4000u || angle_q88 == 0u || angle_q88 > 36000u) {
        __sync_lock_release(&s_in_poll);
        return;
    }

    if (!s_active || (qid != 0u && qid != s_last_qid)) {
        if (!s_lv_ready) {
            __sync_lock_release(&s_in_poll);
            return; /* wait for first clean Live View frame (avoid boot transient seed) */
        }
        s_target_dhz = (s_start_dhz >= (int32_t)SYNC_MIN_DHZ &&
                        s_start_dhz <= (int32_t)SYNC_MAX_DHZ)
            ? (uint32_t)s_start_dhz
            : sy_seed_dhz_from_fps_or_tv(tv_q88);
        s_last_angle = angle_q88;
        s_last_qid   = qid;
        sy_apply_state(s_target_dhz);
        s_active = 1u;
        __sync_lock_release(&s_in_poll);
        return;
    }

    if (angle_q88 != s_last_angle) {
        uint32_t step = (uint32_t)s_step_dhz;
        if (angle_q88 > s_last_angle) {
            s_target_dhz = (s_target_dhz + step <= SYNC_MAX_DHZ)
                ? (s_target_dhz + step) : SYNC_MAX_DHZ;
        } else {
            s_target_dhz = (s_target_dhz >= SYNC_MIN_DHZ + step)
                ? (s_target_dhz - step) : SYNC_MIN_DHZ;
        }
        s_last_angle = angle_q88;
        sy_apply_state(s_target_dhz);
    }
    __sync_lock_release(&s_in_poll);
}

static int sy_is_clean_live_view(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open())
        return 0;
    if (sy_rd8(VA_VA_MODE_U8) == 2u)
        return 0;
    if (sy_rd16(VA_OSD_SCREEN_ID) != 0x1001u)
        return 0;
    if (sy_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        sy_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        sy_rd8(VA_OSD_STATE_BASE + 2u) != 0u)
        return 0;
    if (sy_rd16(VA_OSD_STATE_BASE + 4u) != 0u)
        return 0;
    if (sy_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        sy_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u)
        return 0;
    return 1;
}

static void sy_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (!s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text)
        return;
    if (vp_w < 64 || vp_h < 64)
        return;
    if (sy_is_clean_live_view())
        s_lv_ready = 1u;
    sy_poll_dial();
    if (!s_active || !sy_is_clean_live_view())
        return;

    /* Format "60.3Hz" (division-free, matches Unlocker). */
    char txt[16];
    uint32_t pos = 0u;
    uint32_t v = s_target_dhz;
    uint32_t whole = v / 10u;
    uint32_t tenth = v % 10u;
    s5_str_append_u32(txt, &pos, sizeof(txt), whole);
    s5_str_append_ch(txt, &pos, sizeof(txt), '.');
    s5_str_append_u32(txt, &pos, sizeof(txt), tenth);
    s5_str_append(txt, &pos, sizeof(txt), "Hz");
    if (pos >= sizeof(txt)) txt[sizeof(txt) - 1u] = '\0';
    else txt[pos] = '\0';

    int32_t tw = (s_ui->gfx_measure_text) ? s_ui->gfx_measure_text(1u, txt) : 0;
    if (tw <= 0) tw = (int32_t)pos * 11;
    int32_t pill_w = tw + 16;
    int32_t pill_h = 26;
    int32_t x = vp_w - pill_w - 12;
    int32_t y = 8;
    if (x < 4) x = 4;
    s_ui->gfx_fill_rrect(x, y, pill_w, pill_h, 6, SYNC_PILL_BG);
    s_ui->gfx_draw_text(x + 8, y + 6, 1u, S5_UI_COL_WHITE, txt);
}

static void sy_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    (void)now_ms;
    if (s_deinited) return;
    if (sy_is_clean_live_view())
        s_lv_ready = 1u;
    sy_poll_dial();
}

static int32_t sy_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void sy_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    s_enabled = v ? 1 : 0;
    if (!s_enabled && s_active) {
        sy_apply_state(0u);
        s_active = 0u;
    }
}

static void sy_set_step(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 1) v = 1;
    if (v > 50) v = 50;
    s_step_dhz = v;
}

static void sy_set_start(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > (int32_t)SYNC_MAX_DHZ) v = (int32_t)SYNC_MAX_DHZ;
    s_start_dhz = v;
}

static void sy_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    if (!s_enabled) {
        s5_str_append(buf, &pos, cap, "Off");
        return;
    }
    if (!s_active) {
        s5_str_append(buf, &pos, cap, "Standby (SEC mode)");
        return;
    }
    s5_str_append_u32(buf, &pos, cap, s_target_dhz / 10u);
    s5_str_append_ch(buf, &pos, cap, '.');
    s5_str_append_u32(buf, &pos, cap, s_target_dhz % 10u);
    s5_str_append(buf, &pos, cap, " Hz");
}

static void sy_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    (void)reason;
    s_deinited = 1u;
    s5_dmb_sy();
    if (s_sched && s_sched->del_timer && s_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s_sched->del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }
    if (s_hook && s_hook->hook_remove && s_hk_sync != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_sync);
        s_hk_sync = S5_HOOK_INVALID_ID;
    }
    /* Always restore stock shutter (pure RAM write, safe on power-off too). */
    sy_apply_state(0u);
    s_active = 0u;
}

static int sy_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_kvsvc = (const S5KvSvc    *)ctx->query_service(S5_SVC_KV,    1u);
    if (!s_sys || !s_ui || !s_sched || !s_hook)
        return -1;

    s_enabled    = 1;
    s_step_dhz   = 1;
    s_start_dhz  = 0;
    s_target_dhz = 600u;
    s_last_angle = 0u;
    s_last_qid   = 0u;
    s_active     = 0u;
    s_lv_ready   = 0u;
    s_deinited   = 0u;
    s_in_poll    = 0u;
    s_next_hook  = 0;
    s_hk_sync    = S5_HOOK_INVALID_ID;
    s_timer      = S5_SCHED_INVALID_HANDLE;
    s_hud        = S5_UI_INVALID_HANDLE;

    s_kv = S5_KV_INVALID_HANDLE;
    if (s_kvsvc && s_kvsvc->open_self && s_kvsvc->get_i32) {
        s_kv = s_kvsvc->open_self();
        if (s_kv != S5_KV_INVALID_HANDLE) {
            int32_t v = 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.1", &v) == S5_KV_OK)
                s_enabled = v ? 1 : 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.2", &v) == S5_KV_OK && v >= 1 && v <= 50)
                s_step_dhz = v;
            if (s_kvsvc->get_i32(s_kv, "_ui.3", &v) == S5_KV_OK &&
                v >= (int32_t)SYNC_MIN_DHZ && v <= (int32_t)SYNC_MAX_DHZ)
                s_start_dhz = v;
        }
    }

    if (s_hook->hook_inline(VA_SYNC_HOOK_SITE, (void *)sy_hook_shutter,
                        &s_hk_sync, (void **)&s_next_hook) != S5_HOOK_OK)
        return -2;

    s_timer = s_sched->add_timer(SYNC_TIMER_MS, sy_timer_cb, 0);
    if (s_timer == S5_SCHED_INVALID_HANDLE) {
        sy_on_deinit(ctx, S5_DEINIT_UNLOAD);
        return -3;
    }

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_SYNC,
        .name          = "Synchro Scan",
        .refresh_ms    = 100u,
        .ctx           = 0,
        .on_render     = sy_hud_render,
        .on_key        = 0,
    };
    s_hud = s_ui->register_hud(&hud_spec);
    if (s_hud >= 0)
        (void)s_ui->set_hud_visible(s_hud, 1);

    S5UiHandle l1 = s_ui->add_l1_tab("Synchro", FOURCC_SYNC);
    if (l1 < 0) {
        sy_on_deinit(ctx, S5_DEINIT_UNLOAD);
        return -10;
    }

    static const S5UiItemSpec items[4] = {
        {
            .plugin_fourcc = FOURCC_SYNC, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Live Synchro Scan", .ctx = &s_enabled,
            .get_val = sy_get_i32, .set_val = sy_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_SYNC, .item_id = 2u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Step (0.1 Hz)",
            .int_min = 1, .int_max = 50, .int_step = 1, .int_fast_step = 5,
            .int_unit = "x0.1Hz",
            .ctx = &s_step_dhz, .get_val = sy_get_i32, .set_val = sy_set_step,
        },
        {
            .plugin_fourcc = FOURCC_SYNC, .item_id = 3u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Start Freq (0=Auto)",
            .int_min = 0, .int_max = 25000, .int_step = 1, .int_fast_step = 100,
            .int_unit = "x0.1Hz",
            .ctx = &s_start_dhz, .get_val = sy_get_i32, .set_val = sy_set_start,
        },
        {
            .plugin_fourcc = FOURCC_SYNC, .item_id = 4u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 200u,
            .label = "Status", .format_val = sy_fmt_status,
        },
    };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            sy_on_deinit(ctx, S5_DEINIT_UNLOAD);
            return -11;
        }
    }

    s_sys->trace_push('S');
    s_sys->log_str("[synchro] live synchro scan ready\n");
    return 0;
}

static const S5PluginDesc g_sy_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "synchro",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = sy_on_register,
    .on_config_ready = 0,
    .on_deinit       = sy_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry"), used))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_sy_desc;
}
