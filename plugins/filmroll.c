/* Film roll for DC-S5 V2.90. Read-only observer of full-size JPEG passes.
 * No image/EXIF changes, filesystem calls, shutter hooks or firmware writes. */
#include "s5_plugin_abi.h"

#define ROLL_ID 0x4c4c4f52u /* ROLL */
#define ROLL_KEY "blind1"
#define PAUSED (1u << 16)
#define USED(r) ((r) & 255u)
#define CAP(r)  (((r) >> 8) & 255u)
#define LOAD(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define STORE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)

static const S5TrEntry k_roll_tr[] = {
    TRANSLATION("filmroll.blocked", S5_LANG_ZH, "盲拍中 · 暂停可回放"),
    TRANSLATION("filmroll.blocked", S5_LANG_EN, "Pause to review"),
    TRANSLATION("filmroll.busy", S5_LANG_ZH, "请先结束当前胶卷"),
    TRANSLATION("filmroll.busy", S5_LANG_EN, "End the current roll first"),
    TRANSLATION("filmroll.camera", S5_LANG_ZH, "请切到照片模式"),
    TRANSLATION("filmroll.camera", S5_LANG_EN, "Switch to photo mode"),
    TRANSLATION("filmroll.cancel", S5_LANG_ZH, "取消"),
    TRANSLATION("filmroll.cancel", S5_LANG_EN, "Cancel"),
    TRANSLATION("filmroll.confirm", S5_LANG_ZH, "确认"),
    TRANSLATION("filmroll.confirm", S5_LANG_EN, "Confirm"),
    TRANSLATION("filmroll.empty", S5_LANG_ZH, "未装卷"),
    TRANSLATION("filmroll.empty", S5_LANG_EN, "No roll"),
    TRANSLATION("filmroll.end", S5_LANG_ZH, "结束本卷"),
    TRANSLATION("filmroll.end", S5_LANG_EN, "End roll"),
    TRANSLATION("filmroll.endmsg", S5_LANG_ZH, "结束本卷并清除计数？\n保留所有照片。"),
    TRANSLATION("filmroll.endmsg", S5_LANG_EN, "End the roll and clear the count?\nAll photos are kept."),
    TRANSLATION("filmroll.error", S5_LANG_ZH, "启动失败 · 已开放回放"),
    TRANSLATION("filmroll.error", S5_LANG_EN, "Start failed - review OK"),
    TRANSLATION("filmroll.full", S5_LANG_ZH, "满卷 · 可回放"),
    TRANSLATION("filmroll.full", S5_LANG_EN, "Full - review OK"),
    TRANSLATION("filmroll.left", S5_LANG_ZH, "剩余"),
    TRANSLATION("filmroll.left", S5_LANG_EN, "Left"),
    TRANSLATION("filmroll.load", S5_LANG_ZH, "装入新卷"),
    TRANSLATION("filmroll.load", S5_LANG_EN, "Load a roll"),
    TRANSLATION("filmroll.n12", S5_LANG_ZH, "12 张"),
    TRANSLATION("filmroll.n12", S5_LANG_EN, "12 shots"),
    TRANSLATION("filmroll.n24", S5_LANG_ZH, "24 张"),
    TRANSLATION("filmroll.n24", S5_LANG_EN, "24 shots"),
    TRANSLATION("filmroll.n36", S5_LANG_ZH, "36 张"),
    TRANSLATION("filmroll.n36", S5_LANG_EN, "36 shots"),
    TRANSLATION("filmroll.pause", S5_LANG_ZH, "暂停 / 继续"),
    TRANSLATION("filmroll.pause", S5_LANG_EN, "Pause / Resume"),
    TRANSLATION("filmroll.paused", S5_LANG_ZH, "已暂停"),
    TRANSLATION("filmroll.paused", S5_LANG_EN, "Paused"),
    TRANSLATION("filmroll.size", S5_LANG_ZH, "下卷张数"),
    TRANSLATION("filmroll.size", S5_LANG_EN, "Next roll size"),
    TRANSLATION("filmroll.startmsg", S5_LANG_ZH, "请关闭自动回放，使用 24MP JPEG。\n暂停或满卷后可按回放键。"),
    TRANSLATION("filmroll.startmsg", S5_LANG_EN, "Turn off Auto Review. Use 24 MP JPEG.\nPause or fill the roll to review."),
    TRANSLATION("filmroll.state", S5_LANG_ZH, "胶卷状态"),
    TRANSLATION("filmroll.state", S5_LANG_EN, "Roll status"),
    TRANSLATION("filmroll.tab", S5_LANG_ZH, "胶片盲拍"),
    TRANSLATION("filmroll.tab", S5_LANG_EN, "Film roll"),
    TRANSLATION("filmroll.write", S5_LANG_ZH, "计数未保存 · 可回放"),
    TRANSLATION("filmroll.write", S5_LANG_EN, "Unsaved - review OK"),
};

static const S5UiSvc *ui;
static const S5KeySvc *keys;
static const S5PhotoSvc *photo;
static const S5SysSvc *sys;
static const S5KvSvc *kv;
static S5KvHandle db;
static S5PhotoHandle observer;
static S5UiHandle overlay;
static int32_t size_index = 2;
static unsigned active, saved, save_failed;
static unsigned roll, last_buf, last_tick, blink;
static const char *const sizes[] = {"filmroll.n12", "filmroll.n24", "filmroll.n36"};

/* Read-only V2.90 movie OSD flags, as in cinhud.c. */
#ifdef S5_HOST_TEST
static uint8_t mock_recording, mock_movie_mode;
static int movie(void) { return mock_recording || (mock_movie_mode & 4u); }
#else
static int movie(void) {
    return *(volatile const uint8_t *)0x0b3939d8u ||
          (*(volatile const uint8_t *)0x0b397588u & 4u);
}
#endif

/* Store the whole roll in one word so the photo callback can advance it
 * without racing a menu pause/end or waiting on UI and KV operations. */
static int valid(unsigned r) {
    return !(r & ~0x1ffffu) && (CAP(r) == 12 || CAP(r) == 24 || CAP(r) == 36) &&
           USED(r) <= CAP(r) && (!(r & PAUSED) || USED(r) < CAP(r));
}

static int running(unsigned r) {
    return !(r & PAUSED) && USED(r) < CAP(r);
}

static int advance(unsigned from, unsigned to) {
    return __atomic_compare_exchange_n(&roll, &from, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void process(void *ctx, S5PhotoPass *p) {
    (void)ctx;
    unsigned r = LOAD(roll);
    if (!running(r) || !p || !p->y_va || p->w != 6000 || p->h != 4000 ||
        p->raw_h != 4000 || p->phys_h != 4000 || p->extended_geometry || p->decimated ||
        p->is_est || (p->action != S5_PHOTO_ACT_BAKE_FULL &&
                      p->action != S5_PHOTO_ACT_BAKE_REMAINDER) || movie()) return;

    /* Suppress immediate repeat visits to the same encode buffer. This is
     * an estimate of single shots, not an SD file counter or a burst API. */
    unsigned now = sys->tick_ms();
    if (LOAD(last_buf) == p->y_va && now - LOAD(last_tick) < 180u) return;
    if (advance(r, r + 1)) {
        STORE(last_buf, p->y_va);
        STORE(last_tick, now);
    }
}

static void notify(const char *key) {
    if (ui->toast) ui->toast(S5_UI_TR(ui, key), 2200);
}

static int observe(unsigned on) {
    if (active == on) return 1;
    if (photo->set_active(observer, on) < 0) return 0;
    if (ui->set_hud_visible(overlay, on) < 0) {
        if (on) photo->set_active(observer, 0);
        return 0;
    }
    active = on;
    return 1;
}

/* Only UI/scheduler callbacks touch KV. On failure leave PLAY available
 * and retry on the next tick, without discarding the unsaved frame. */
static void poll(void *ctx, uint32_t now) {
    (void)ctx;
    (void)now;
    unsigned r = LOAD(roll);
    if (!running(r)) observe(0);
    if (saved == r && !LOAD(save_failed)) return;
    if (kv->set_u32(db, ROLL_KEY, r) != 0) {
        STORE(save_failed, 1);
    } else {
        saved = r;
        STORE(save_failed, 0);
        ui->mark_cfg_dirty();
        if (r && USED(r) == CAP(r)) notify("filmroll.full");
    }
    if (ui->is_open() && ui->invalidate) ui->invalidate();
}

static void change(unsigned next) {
    if (running(next) && !observe(1)) {
        notify("filmroll.error");
        return;
    }
    /* A concurrent frame takes precedence over pause. Never roll it back. */
    unsigned r = LOAD(roll);
    if (next & PAUSED) next = USED(r) < CAP(r) ? r | PAUSED : r;
    if (!advance(r, next)) return;
    if (!USED(next)) STORE(last_buf, 0);
    STORE(blink, 0);
    poll(0, 0);
}

static int key(void *ctx, const S5KeyEvent *e) {
    (void)ctx;
    if (!e || e->key_id != S5_KEY_ID_PLAY || !running(LOAD(roll)) || LOAD(save_failed) ||
        ui->is_open() || !keys->is_live_shooting_view() || movie()) return S5_KEY_PASS;
    if (e->ev_flags & S5_KEY_EV_PRESS) STORE(blink, sys->tick_ms());
    return S5_KEY_CONSUME;
}

static void format(void *ctx, char *buf, uint32_t n) {
    (void)ctx;
    unsigned r = LOAD(roll);
    const char *label = LOAD(save_failed) ? "filmroll.write" :
                        !r ? "filmroll.empty" : USED(r) == CAP(r) ? "filmroll.full" :
                        !running(r) ? "filmroll.paused" : "filmroll.left";
    if (!n) return;
    const char *s = S5_UI_TR(ui, label);
    while (*s && n > 1) { *buf++ = *s++; n--; }
    if (USED(r) < CAP(r) && !LOAD(save_failed) && n >= 9) {
        unsigned left = CAP(r) - USED(r);
        *buf++ = ' ';
        if (left >= 10) *buf++ = '0' + left / 10;
        *buf++ = '0' + left % 10;
        *buf++ = ' ';
        *buf++ = '/';
        *buf++ = ' ';
        *buf++ = '0' + CAP(r) / 10;
        *buf++ = '0' + CAP(r) % 10;
    }
    *buf = 0;
}

static void draw(void *ctx, int32_t w, int32_t h) {
    (void)ctx;
    if (!running(LOAD(roll)) || w < 380 || h < 190 || ui->is_open() ||
        !keys->is_live_shooting_view() || movie()) return;
    char value[64];
    format(0, value, sizeof(value));
    unsigned b = LOAD(blink);
    const char *text = b && sys->tick_ms() - b < 1700u && !LOAD(save_failed)
                       ? S5_UI_TR(ui, "filmroll.blocked") : value;
    ui->gfx_fill_rrect(12, 54, 280, 36, 6, 0x111318ddu);
    ui->gfx_draw_text(22, 59, 1, S5_UI_COL_WHITE, text);
}

static void answer(void *ctx, int32_t btn) {
    if (btn != 1 || !ui->is_open()) return;
    unsigned r = LOAD(roll);
    if (ctx) {
        change(0);
    } else if (movie()) {
        notify("filmroll.camera");
    } else if (USED(r) == CAP(r)) {
        change((size_index + 1u) * 12u << 8);
    }
}

static void ask(void *ctx) {
    unsigned r = LOAD(roll);
    if (ctx && !r) return;
    if (!ctx && USED(r) < CAP(r)) {
        notify("filmroll.busy");
        return;
    }
    S5UiDialogSpec dlg = {
        .title = "filmroll.tab",
        .message = ctx ? "filmroll.endmsg" : "filmroll.startmsg",
        .btn_left = "filmroll.cancel", .btn_right = "filmroll.confirm",
        .default_btn = 0, .on_result = answer, .ctx = ctx,
    };
    ui->show_dialog(&dlg);
}

static void pause_roll(void *ctx) {
    (void)ctx;
    unsigned r = LOAD(roll);
    if (USED(r) < CAP(r)) change(r ^ PAUSED);
}

static int32_t get_size(void *ctx) {
    (void)ctx;
    return size_index;
}

static void set_size(void *ctx, int32_t value) {
    (void)ctx;
    if (value >= 0 && value <= 2) size_index = value;
}

static void ready(const S5PluginCtx *ctx) {
    (void)ctx;
    uint32_t r;
    if (kv->get_u32(db, ROLL_KEY, &r) != 0 || !valid(r)) return;
    saved = r;
    if (running(r) && !observe(1)) r |= PAUSED;
    STORE(roll, r);
}

#define THROUGH(type, member) (offsetof(type, member) + sizeof(((type *)0)->member))

static int start(const S5PluginCtx *c) {
    if (!c || !c->query_service || c->abi_major != S5_PLUGIN_ABI_MAJOR) return -1;
    ui = c->query_service(S5_SVC_UI, 1u);
    keys = c->query_service(S5_SVC_KEY, 1u);
    photo = c->query_service(S5_SVC_PHOTO, 1u);
    kv = c->query_service(S5_SVC_KV, 1u);
    sys = c->query_service(S5_SVC_SYS, 1u);
    const S5SchedSvc *sched = c->query_service(S5_SVC_SCHED, 1u);
    if (!ui || !keys || !photo || !kv || !sys || !sched ||
        ui->struct_size < THROUGH(S5UiSvc, tr) ||
        keys->struct_size < THROUGH(S5KeySvc, is_live_shooting_view) ||
        photo->struct_size < THROUGH(S5PhotoSvc, set_active) ||
        kv->struct_size < THROUGH(S5KvSvc, set_u32) ||
        sys->struct_size < THROUGH(S5SysSvc, tick_ms) ||
        sched->struct_size < THROUGH(S5SchedSvc, add_timer) ||
        !ui->tr || !ui->register_translations ||
        !ui->is_open || !ui->show_dialog || !ui->add_l1_tab || !ui->register_item ||
        !ui->mark_cfg_dirty || !ui->gfx_fill_rrect || !ui->gfx_draw_text ||
        !ui->register_hud || !ui->set_hud_visible || !sys->tick_ms ||
        !keys->register_hook || !keys->set_active || !keys->is_live_shooting_view ||
        !photo->register_effect || !photo->set_active || !kv->open_self ||
        !kv->get_u32 || !kv->set_u32 || !sched->add_timer) return -1;
    if (S5_UI_REG_TR(ui, k_roll_tr) < 0) return -2;
    db = kv->open_self();
    if (db == S5_KV_INVALID_HANDLE) return -3;

    static const S5PhotoEffectSpec effect = {
        .plugin_fourcc = ROLL_ID, .flags = S5_PHOTO_FLAG_NV12 | S5_PHOTO_FLAG_NO_DAG_SERIAL,
        .min_w = 6000, .min_h = 4000, .process = process,
    };
    observer = photo->register_effect(&effect);
    if (observer < 0 || photo->set_active(observer, 0) < 0) return -4;
    static const S5KeyHookSpec hook = {
        .plugin_fourcc = ROLL_ID, .key_id = S5_KEY_ID_PLAY, .scope_mask = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT | S5_KEY_EV_RELEASE,
        .priority = 26, .on_key = key,
    };
    S5KeyHandle k = keys->register_hook(&hook);
    if (k < 0 || keys->set_active(k, 1) < 0) return -5;
    static const S5UiHudSpec hud = {
        .plugin_fourcc = ROLL_ID, .name = "filmroll.tab", .refresh_ms = 250, .on_render = draw,
    };
    overlay = ui->register_hud(&hud);
    /* Core registers the HUD hidden. Do not trigger a commit during boot. */
    if (overlay < 0 || sched->add_timer(250, poll, 0) < 0) return -6;

    static const S5UiItemSpec items[] = {
        {.plugin_fourcc = ROLL_ID, .item_id = 1, .kind = S5_UI_INFO,
         .label = "filmroll.state", .format_val = format},
        {.plugin_fourcc = ROLL_ID, .item_id = 2, .kind = S5_UI_ENUM,
         .label = "filmroll.size", .get_val = get_size, .set_val = set_size,
         .enum_labels = sizes, .enum_count = 3},
        {.plugin_fourcc = ROLL_ID, .item_id = 4, .kind = S5_UI_ACTION,
         .label = "filmroll.load", .on_action = ask},
        {.plugin_fourcc = ROLL_ID, .item_id = 5, .kind = S5_UI_ACTION,
         .label = "filmroll.pause", .on_action = pause_roll},
        {.plugin_fourcc = ROLL_ID, .item_id = 6, .kind = S5_UI_ACTION,
         .label = "filmroll.end", .on_action = ask, .ctx = &roll},
    };
    S5UiHandle tab = ui->add_l1_tab("filmroll.tab", ROLL_ID);
    if (tab < 0) return -7;
    for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); ++i)
        if (ui->register_item(tab, items + i) < 0) return -8;
    return 0;
}

static void stop(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    STORE(roll, 0);
    if (reason == S5_DEINIT_POWER_OFF) return;
    /* Core has already reclaimed the hooks, timer and HUD on unload. */
    active = 0;
    STORE(blink, 0);
    STORE(last_buf, 0);
}

static const S5PluginDesc desc = {
    .magic = S5_PLUGIN_DESC_MAGIC, .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "filmroll", .on_register = start, .on_config_ready = ready, .on_deinit = stop,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &desc;
}
