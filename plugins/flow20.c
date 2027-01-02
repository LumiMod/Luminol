/* Native playback range selection for card 2. Core owns firmware callbacks. */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "s5_service_abi.h"
#include "common/s5_common.h"
typedef uint32_t U;
#include "s5_range_service.h"
static const S5RangeService *svc;
static U live;
static const S5UiSvc *panel;
static volatile U state, ticks, stable, seen, menu, rc;
static volatile U pre[2], post[2], delay;
static U colors(U fb) {
    U count = 0;
    for (U row = 0; row < 2; row++) {
        U hits = 0;
        for (U y = 250; y <= 290; y += 10)
            for (U x = 260; x <= 700; x += 40) {
                if (x > 360 && x < 600)
                    continue;
                U v = *(volatile const U *)(uintptr_t)(fb + 4 * ((y + 90 * row) * 1024 + x));
                U red = v >> 24, green = (v >> 16) & 255, blue = (v >> 8) & 255;
                if (red > 155 && green > 95 && green + 30 >= blue + 90 && red > blue + 95)
                    hits++;
            }
        count = count * 100 + hits;
    }
    return count;
}
static void capture(volatile U *out) {
    out[0] = colors(0x0DA0A800u);
    out[1] = colors(0x0DD0A800u);
}
static int lower(U v) { return (v >= 27 && v <= 30) || (v >= 127 && v <= 130); }
static int upper(U v) { return v >= 2700 && v <= 3000 && v % 100 <= 1; }
static int interrupt_nav(void *ctx, const S5KeyEvent *e) {
    (void)ctx;
    if (!live || !e || e->disp_mode != 2 || panel->is_open())
        return S5_KEY_PASS;
    if (state && state <= 3 &&
        (e->touch_ev || e->b1_trig || e->b2_trig ||
         ((e->b0_trig | e->b0_rep) & ~(state == 3 && !delay    ? 8u
                                       : state == 2 && !stable ? 128u
                                                               : 0u))) &&
        (state || e->screen_id == 0x300c))
        state = 9;
    return S5_KEY_PASS;
}
static void navigate(void *ctx, U now) {
    (void)ctx;
    (void)now;
    if (!live || state >= 5)
        return;
    U screen = *(volatile const uint16_t *)0x08a9288c;
    seen = screen;
    if (!state) {
        if (screen != 0x3001 || svc->value(0) != 26 || svc->note(9))
            return;
        state = 1;
    }
    if (state < 4 && svc->value(0) != 26) {
        state = 9;
        return;
    }
    if (panel->is_open() || ++ticks > 110) {
        state = 8;
        return;
    }
    if (state == 1) {
        if (screen != 0x3001) {
            state = 9;
            return;
        }
        if (ticks < 3)
            return;
        rc = svc->note(128);
        state = rc ? 7 : 2;
    } else if (state == 2) {
        if (screen == 0x3001 && !stable)
            return;
        if (screen != 0x300c) {
            state = 9;
            return;
        }
        menu = screen;
        if (++stable < 3 || svc->note(9))
            return;
        capture(pre);
        if (!pre[0] && !pre[1]) {
            delay = 0;
            return;
        }
        if (!((upper(pre[0]) && (!pre[1] || upper(pre[1]))) || (upper(pre[1]) && !pre[0]))) {
            state = 6;
            return;
        }
        if (++delay < 3 || state != 2)
            return;
        delay = 0;
        rc = svc->note(10);
        state = rc ? 7 : 3;
    } else if (state == 3) {
        if (screen != 0x300c) {
            state = 9;
            return;
        }
        if (svc->note(9)) {
            delay = 0;
            return;
        }
        capture(post);
        if (!lower(post[0]) || !lower(post[1])) {
            delay = 0;
            return;
        }
        if (++delay < 6 || state != 3)
            return;
        state = 4;
        rc = svc->note(16);
        if (rc)
            state = 7;
    } else if (state == 4) {
        if (screen == 0x300e) {
            state = 5;
            delay = 0;
            ticks = 0;
        } else if (screen != 0x300c)
            state = 9;
    }
}
static volatile U forwarded, wait_dialog;
static int watch(void *ctx, const S5KeyEvent *e) {
    (void)ctx;
    interrupt_nav(ctx, e);
    if (state == 5 && e && (e->touch_ev || e->b1_trig || e->b2_trig || e->b0_trig || e->b0_rep))
        state = 9;
    if (!__atomic_load_n(&live, __ATOMIC_ACQUIRE) || !e || e->screen_id != 0x300e || e->disp_mode != 2 ||
        !svc->note(2))
        return S5_KEY_PASS;
    U keys = e->b0_trig | e->b0_rep, alt = (e->b1_trig | e->b1_rep) & 0x200000u;

    if (keys & 0x2000u) {
        if (e->key_id == S5_KEY_ID_Q_MENU && e->b0_trig == 0x2000u && !e->b0_rep && !(e->b0_held & 223u) &&
            !alt && !e->b1_trig && !e->b2_trig)
            svc->note(7);
        return S5_KEY_CONSUME_ALL;
    }
    if ((keys & 64u) && state == 5 && svc->value(0) >= 12)
        return S5_KEY_CONSUME_ALL;
    /* Forward only an isolated physical DISP press. The stock UI owns its dialog. */
    if (e->key_id == S5_KEY_ID_DISP && e->b0_trig == 64u && !e->b0_rep && !(e->b0_held & ~64u) &&
        !e->b1_trig && !e->b1_rep && !e->b2_trig && !e->b2_rep && !e->touch_ev && !svc->note(8)) {
        if (state == 10)
            forwarded = 1;
        return S5_KEY_PASS;
    }
    if ((keys & 64u) || ((keys & 128u) && (e->b0_held & 64u)))
        return S5_KEY_CONSUME_ALL;
    if ((keys & 128u) && !(keys & 31u) && !alt)
        return svc->note(5) ? S5_KEY_CONSUME_ALL : S5_KEY_PASS;
    if ((keys & 16u) || alt) {
        if ((keys & 143u) || e->b0_rep || e->b1_rep || e->b2_rep ||
            (e->key_id != S5_KEY_ID_CENTER && e->key_id != S5_KEY_ID_SET_ALT))
            return S5_KEY_CONSUME_ALL;
        return svc->note(3) ? S5_KEY_CONSUME_ALL : S5_KEY_PASS;
    }
    return ((keys & 15u) && svc->note(4)) ? S5_KEY_CONSUME_ALL : S5_KEY_PASS;
}
static const S5TrEntry k_rg_tr[] = {
    TRANSLATION("rg.batch", S5_LANG_EN, "Range"),   TRANSLATION("rg.batch", S5_LANG_ZH, "批量"),
    TRANSLATION("rg.busy", S5_LANG_EN, "Busy"),     TRANSLATION("rg.busy", S5_LANG_ZH, "处理中"),
    TRANSLATION("rg.end", S5_LANG_EN, "End"),       TRANSLATION("rg.end", S5_LANG_ZH, "选终点"),
    TRANSLATION("rg.set", S5_LANG_EN, "SET"),       TRANSLATION("rg.set", S5_LANG_ZH, "按SET"),
    TRANSLATION("rg.single", S5_LANG_EN, "Single"), TRANSLATION("rg.single", S5_LANG_ZH, "单选"),
    TRANSLATION("rg.stop", S5_LANG_EN, "Stop"),     TRANSLATION("rg.stop", S5_LANG_ZH, "已停止"),
    TRANSLATION("rg.wait", S5_LANG_EN, "Wait"),     TRANSLATION("rg.wait", S5_LANG_ZH, "读取中"),
};
static S5UiHandle badge;
static U badge_state, badge_visible;
static void paint(void *ctx, int32_t width, int32_t height) {
    (void)ctx;
    if (!live || width != 960 || height != 640 || panel->is_open())
        return;
    U mode = __atomic_load_n(&badge_state, __ATOMIC_ACQUIRE);
    if (!mode || mode > 7 || svc->value(7) != mode)
        return;
    const char *label = mode == 1   ? "rg.single"
                        : mode == 2 ? "rg.batch"
                        : mode == 3 ? "rg.end"
                        : mode == 4 ? "rg.wait"
                        : mode == 5 ? "rg.set"
                        : mode == 6 ? "rg.busy"
                                    : "rg.stop";
    U active = mode == 2 || mode == 3;
    panel->gfx_fill_rrect(16, 116, 92, 40, 8, active ? 0xffbf13ffu : 0x505660ffu);
    panel->gfx_fill_rrect(18, 118, 88, 36, 6, 0x17191dffu);
    int w = panel->gfx_measure_text(1u, label);
    panel->gfx_draw_text(62 - w / 2, 126, 1u, active ? S5_UI_COL_AMBER : S5_UI_COL_WHITE, label);
}
static void refresh_badge(void) {
    U mode = panel->is_open() ? 0 : svc->value(7);
    U old = __atomic_exchange_n(&badge_state, mode, __ATOMIC_ACQ_REL);
    if (!!mode != badge_visible) {
        if (!panel->set_hud_visible(badge, !!mode))
            badge_visible = !!mode;
    } else if (mode && old != mode)
        panel->invalidate();
}
static void beat(void *ctx, U now) {
    (void)ctx;
    (void)now;
    if (__atomic_load_n(&live, __ATOMIC_ACQUIRE)) {
        refresh_badge();
        if (panel->is_open()) {
            if (state == 5)
                state = 9;
            svc->note(6);
        } else {
            svc->poll();
            if (state == 12 && svc->value(0) == 26) {
                stable = delay = ticks = wait_dialog = forwarded = state = 0;
            }
            if (state == 12 && *(volatile const uint16_t *)0x08a9288c == 0x300e)
                state = 0;
            navigate(ctx, now);
            if (state == 10) {
                if (*(volatile const uint16_t *)0x08a9288c == 0x300f)
                    state = 12;
                else if (++wait_dialog > 80)
                    state = 13;
            }
            if (state == 5) {
                if (*(volatile const uint16_t *)0x08a9288c != 0x300e || ++ticks > 1800) {
                    state = 9;
                    return;
                }
                if (svc->note(11)) {
                    delay = 0;
                    return;
                }
                if (svc->value(0) < 12 || !svc->value(4) || svc->value(6)) {
                    delay = 0;
                    return;
                }
                if (++delay >= 18 && state == 5) {
                    state = 10;
                    rc = svc->note(64);
                    if (rc)
                        state = 11;
                }
            }
        }
    }
}
static int install(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service || ctx->plugin_slot < 0 ||
        (U)ctx->plugin_slot >= S5_PLUGIN_MAX_COUNT || live)
        return -1;
    const S5UiSvc *ui = ctx->query_service(S5_SVC_UI, 1);
    const S5SchedSvc *sc = ctx->query_service(S5_SVC_SCHED, 1);
    svc = ctx->query_service(S5_RANGE_SERVICE_ID, 1);
    const S5KeySvc *keys = ctx->query_service(S5_SVC_KEY, 1);
    if (!keys || keys->struct_size < sizeof(*keys) || !keys->register_hook || !keys->unregister_hook || !ui ||
        ui->struct_size < sizeof(*ui) || !sc || sc->struct_size < sizeof(*sc) || !sc->add_timer || !svc ||
        svc->size != sizeof(S5RangeService) || svc->version != 1 || !svc->value || !svc->poll ||
        !svc->connect || !svc->note)
        return -2;
    if (!ui->is_open)
        return -7;
    panel = ui;
    if (!ui->register_hud || !ui->set_hud_visible || !ui->gfx_fill_rrect || !ui->invalidate ||
        !ui->gfx_measure_text || !ui->gfx_draw_text)
        return -7;
    (void)S5_UI_REG_TR(ui, k_rg_tr);
    static const S5UiHudSpec overlay = {.plugin_fourcc = 0x30324c44u, .name = "Range", .on_render = paint};
    badge = ui->register_hud(&overlay);
    if (badge == S5_UI_INVALID_HANDLE)
        return -8;
    if (sc->add_timer(50u, beat, NULL) < 0)
        return -4;
    static const S5KeyHookSpec hook = {.plugin_fourcc = 0x30324c44u,
                                       .key_id = S5_KEY_ID_ANY,
                                       .scope_mask = S5_KEY_SCOPE_PLAYBACK,
                                       .ev_mask = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT | S5_KEY_EV_RELEASE,
                                       .priority = 100,
                                       .on_key = watch};
    S5KeyHandle h = keys->register_hook(&hook);
    if (h < 0)
        return -6;
    if (svc->connect()) {
        keys->unregister_hook(h);
        return -5;
    }
    __atomic_store_n(&live, 1, __ATOMIC_RELEASE);
    return 0;
}
static void close_ui(const S5PluginCtx *ctx, s5_deinit_reason_t r) {
    (void)ctx;
    (void)r;
    __atomic_store_n(&live, 0, __ATOMIC_RELEASE);
}
__attribute__((section(".text.s5_plugin_entry"))) const S5PluginDesc *s5_plugin_entry(void) {
    static const S5PluginDesc d = {.magic = S5_PLUGIN_DESC_MAGIC,
                                   .abi_major = S5_PLUGIN_ABI_MAJOR,
                                   .name = "flow20",
                                   .flags = S5_PLG_FLAG_REBOOT_ONLY,
                                   .on_register = install,
                                   .on_deinit = close_ui};
    return &d;
}
