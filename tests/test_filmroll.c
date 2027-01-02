/* Run the plugin callbacks with synthetic services on the host and ARM. The fake
 * Y address must never be dereferenced. A nonzero return is a failed line. */
#include "../plugins/filmroll.c"

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

static unsigned now_ms, stored, kv_error, menu, live, enabled, writes, observer_error;
static uint32_t ticks(void) { return now_ms; }
static int is_open(void) { return menu; }
static int is_live(void) { return live; }
static void dirty(void) {}
static unsigned visible;
static int show_hud(S5UiHandle h, int on) {
    (void)h;
    visible = on;
    return 0;
}
static int activate(S5PhotoHandle h, int on) {
    (void)h;
    if (observer_error) return -1;
    enabled = on;
    return 0;
}
static int read_kv(S5KvHandle h, const char *name, uint32_t *value) {
    (void)h;
    (void)name;
    *value = stored;
    return 0;
}
static int write_kv(S5KvHandle h, const char *name, uint32_t value) {
    (void)h;
    (void)name;
    ++writes;
    if (kv_error) return -1;
    stored = value;
    return 0;
}

static unsigned items, rendered;
static S5KvHandle open_kv(void) { return 1; }
static S5KeyHandle add_hook(const S5KeyHookSpec *h) {
    return h->scope_mask == S5_KEY_SCOPE_LIVEVIEW && h->key_id == S5_KEY_ID_PLAY &&
           h->on_key == key ? 1 : -1;
}
static int set_hook(S5KeyHandle h, int on) { return h == 1 && on ? 0 : -1; }
static S5PhotoHandle add_effect(const S5PhotoEffectSpec *e) {
    return e->process == process && (e->flags & S5_PHOTO_FLAG_NO_DAG_SERIAL) ? 1 : -1;
}
static S5SchedHandle timer(uint32_t ms, s5_sched_timer_cb cb, void *ctx) {
    return ms == 250 && cb == poll && !ctx ? 1 : -1;
}
static void fill(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t col) {
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)col;
}
static void text(int32_t x, int32_t y, uint8_t font, uint8_t col, const char *s) {
    (void)x; (void)y; (void)font; (void)col;
    if (s && *s) ++rendered;
}
static S5UiHandle add_tab(const char *name, uint32_t id) {
    return name && id == ROLL_ID ? 1 : -1;
}
static S5UiHandle add_item(S5UiHandle tab, const S5UiItemSpec *item) {
    if (tab != 1 || !item->label || item->plugin_fourcc != ROLL_ID) return -1;
    return ++items;
}
static S5UiHandle add_hud(const S5UiHudSpec *h) {
    return h->on_render == draw && h->refresh_ms == 250 ? 1 : -1;
}
static int dialog(const S5UiDialogSpec *d) {
    return d->default_btn == 0 && d->on_result == answer ? 0 : -1;
}
static int translations(const S5TrEntry *table, uint32_t count) {
    return table && count ? 0 : -1;
}
static const char *translate(const char *name) { return name; }

static const S5UiSvc fake_ui = {
    .struct_size = sizeof(S5UiSvc), .add_l1_tab = add_tab, .register_item = add_item,
    .show_dialog = dialog, .register_hud = add_hud, .gfx_draw_text = text,
    .gfx_fill_rrect = fill, .register_translations = translations, .tr = translate,
    .is_open = is_open, .mark_cfg_dirty = dirty, .set_hud_visible = show_hud,
};
static const S5SysSvc fake_sys = {.struct_size = sizeof(S5SysSvc), .tick_ms = ticks};
static const S5KeySvc fake_keys = {
    .struct_size = sizeof(S5KeySvc), .is_live_shooting_view = is_live,
    .register_hook = add_hook, .set_active = set_hook,
};
static const S5PhotoSvc fake_photo = {
    .struct_size = sizeof(S5PhotoSvc), .register_effect = add_effect, .set_active = activate,
};
static const S5KvSvc fake_kv = {
    .struct_size = sizeof(S5KvSvc), .open_self = open_kv, .get_u32 = read_kv, .set_u32 = write_kv,
};
static S5SchedSvc fake_sched = {.add_timer = timer};
static const void *query(uint32_t id, uint32_t version) {
    if (version != 1) return 0;
    switch (id) {
    case S5_SVC_UI: return &fake_ui;
    case S5_SVC_KEY: return &fake_keys;
    case S5_SVC_PHOTO: return &fake_photo;
    case S5_SVC_SYS: return &fake_sys;
    case S5_SVC_KV: return &fake_kv;
    case S5_SVC_SCHED: return &fake_sched;
    default: return 0;
    }
}
static const S5PluginCtx plugin = {.abi_major = S5_PLUGIN_ABI_MAJOR, .query_service = query};
static S5PhotoPass frame = {
    .w = 6000, .h = 4000, .raw_h = 4000, .phys_h = 4000,
    .y_va = 0xffffffffu, .action = S5_PHOTO_ACT_BAKE_FULL,
};
static const S5KeyEvent play = {.key_id = S5_KEY_ID_PLAY, .ev_flags = S5_KEY_EV_PRESS};

int test_filmroll(void) {
    const S5PluginDesc *d = s5_plugin_entry();
    CHECK(d->on_register(0) < 0);
    CHECK(d->on_register(&plugin) < 0 && !items); /* Truncated scheduler table. */
    fake_sched.struct_size = sizeof(fake_sched);
    CHECK(d->on_register(&plugin) == 0 && items == 5 && !visible && !enabled);
    stored = 0x1800u | 25u;
    d->on_config_ready(&plugin);
    CHECK(!roll && !enabled);
    CHECK(valid(24u << 8) && valid(36u << 8) && !valid(0x80000c00u));
    menu = 1;
    set_size(0, 0);
    answer(0, 0);
    CHECK(!roll);
    observer_error = 1;
    answer(0, 1);
    CHECK(!roll && !enabled);
    observer_error = 0;
    answer(0, 1);
    CHECK(CAP(roll) == 12 && enabled && visible && saved == roll);
    CHECK(key(0, &play) == S5_KEY_PASS);
    menu = 0;
    CHECK(key(0, &play) == S5_KEY_PASS);
    live = 1;
    CHECK(key(0, &play) == S5_KEY_CONSUME);
    draw(0, 960, 640);
    CHECK(rendered == 1);
#ifdef S5_HOST_TEST
    volatile uint8_t *rec_flag = &mock_recording;
    volatile uint8_t *video_flag = &mock_movie_mode;
#else
    volatile uint8_t *rec_flag = (volatile uint8_t *)0x0b3939d8u;
    volatile uint8_t *video_flag = (volatile uint8_t *)0x0b397588u;
#endif
    *video_flag = 4;
    CHECK(key(0, &play) == S5_KEY_PASS);
    *video_flag = 0;
    *rec_flag = 1;
    CHECK(key(0, &play) == S5_KEY_PASS);
    process(0, &frame);
    *rec_flag = 0;
    frame.is_est = 1;
    process(0, &frame);
    frame.is_est = 0;
    frame.w = 3000;
    process(0, &frame);
    frame.w = 6000;
    CHECK(USED(roll) == 0);
    now_ms = 0xfffffff0u;
    process(0, &frame);
    now_ms += 30;
    process(0, &frame);
    CHECK(USED(roll) == 1 && !frame.modified && !frame.touched_partial);
    CHECK(stored != roll);
    kv_error = 1;
    poll(0, 0);
    CHECK(save_failed && key(0, &play) == S5_KEY_PASS);
    kv_error = 0;
    poll(0, 0);
    CHECK(!save_failed && stored == roll);
    pause_roll(0);
    CHECK(!enabled && !visible && key(0, &play) == S5_KEY_PASS);
    now_ms += 200;
    process(0, &frame);
    CHECK(USED(roll) == 1 && (stored & PAUSED));
    d->on_deinit(&plugin, S5_DEINIT_UNLOAD);
    CHECK(!roll);
    d->on_config_ready(&plugin);
    CHECK((roll & PAUSED) && USED(roll) == 1);
    pause_roll(0);
    CHECK(enabled && running(roll));
    frame.action = S5_PHOTO_ACT_BAKE_REMAINDER;
    for (unsigned i = 0; i < 14; i++) {
        now_ms += 200;
        process(0, &frame);
    }
    CHECK(USED(roll) == 12 && key(0, &play) == S5_KEY_PASS);
    poll(0, 0);
    CHECK(!enabled && !visible && saved == roll);
    menu = 1;
    answer(&roll, -1);
    CHECK(roll);
    answer(&roll, 1);
    CHECK(!roll && !stored);
    unsigned before = writes;
    d->on_deinit(&plugin, S5_DEINIT_POWER_OFF);
    CHECK(writes == before);
    return 0;
}

#ifdef S5_HOST_TEST
#include <stdio.h>
int main(void) {
    int result = test_filmroll();
    if (result) fprintf(stderr, "filmroll assertion failed at line %d\n", result);
    else puts("[PASS] filmroll: registration, JPEG observer, PLAY, KV and teardown");
    return result != 0;
}
#endif
