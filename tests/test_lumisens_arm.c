/* L2 only. A tiny service mock drives the real plugin on a simulated Cortex-A7.
 * The QEMU runner populates the fixture RAM between test phases. */
#include "../plugins/lumisens.c"

#define REQUIRE(cond)                                                                                      \
    do {                                                                                                   \
        if (!(cond)) return __LINE__;                                                                      \
    } while (0)

static const S5UiHudSpec *overlay;
static const S5UiItemSpec *item;
static int tr_error, opened, visible, visibility_calls, drawn;
static uint16_t screen_id;
static uint32_t now;
static LsRect background;

static uint32_t ticks(void) { return now; }
static int menu_open(void) { return opened; }
static int live(void) { return 1; } // Deliberately independent of the screen ID check.
static uint32_t screen(S5ScreenState *s) {
    s->screen_id = screen_id;
    s->is_live_shooting = 1;
    return S5_KEY_SCOPE_LIVEVIEW;
}

static int translations(const S5TrEntry *table, uint32_t n) { return table && n == 4 ? tr_error : -1; }
static S5UiHandle add_tab(const char *title, uint32_t id) { return title && id == LS_ID ? 4 : -1; }
static S5UiHandle add_item(S5UiHandle page, const S5UiItemSpec *spec) {
    if (page != 4) return -1;
    item = spec;
    return 5;
}
static S5UiHandle add_hud(const S5UiHudSpec *spec) {
    overlay = spec;
    return 6;
}
static int visibility(S5UiHandle id, int on) {
    ++visibility_calls;
    if (id != 6) return -1;
    visible = on;
    return 0;
}
static void fill(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t rgba) {
    (void)r;
    (void)rgba;
    if (!drawn++) background = (LsRect){x, y, w, h};
}

static const void *query(uint32_t id, uint32_t version) {
    static const S5SysSvc clock = {.struct_size = sizeof(S5SysSvc), .tick_ms = ticks};
    static const S5KeySvc key = {
        .struct_size = sizeof(S5KeySvc), .get_screen_state = screen, .is_live_shooting_view = live};
    static const S5UiSvc display = {.struct_size = sizeof(S5UiSvc),
                                    .register_translations = translations,
                                    .is_open = menu_open,
                                    .register_hud = add_hud,
                                    .set_hud_visible = visibility,
                                    .add_l1_tab = add_tab,
                                    .register_item = add_item,
                                    .gfx_fill_rrect = fill};
    if (version != 1) return NULL;
    if (id == S5_SVC_UI) return &display;
    if (id == S5_SVC_KEY) return &key;
    if (id == S5_SVC_SYS) return &clock;
    return NULL;
}

static int frames(int count) {
    while (count--) {
        now += 100;
        drawn = 0;
        overlay->on_render(overlay->ctx, 960, 640);
    }
    return drawn;
}

int test_lumisens(uint32_t phase) {
    static const S5PluginCtx ctx = {.abi_major = S5_PLUGIN_ABI_MAJOR, .query_service = query};
    const S5PluginDesc *plugin = s5_plugin_entry();
    if (phase == 0) {
        tr_error = -1;
        REQUIRE(plugin->on_register(&ctx) < 0 && !overlay && !item);
        tr_error = 0;
        REQUIRE(plugin->on_register(&ctx) == 0 && overlay && item);
        REQUIRE(item->flags & S5_UI_FLAG_PERSIST);
        REQUIRE(!item->get_val(item->ctx) && !visible);
        screen_id = 0x1001;
        item->set_val(item->ctx, 1);
        REQUIRE(visible && !frames(4)); // no layout fingerprint yet
    } else if (phase == 1) {
        REQUIRE(!frames(1) && frames(2) > 20);
        REQUIRE(background.x == 8 && background.y == 110 && background.w == 44 && background.h == 420);
        opened = 1;
        REQUIRE(!frames(4));
        opened = 0;
        screen_id = 0x3001;
        REQUIRE(!frames(4));
        screen_id = 0x1001;
        REQUIRE(frames(4) > 20);
        item->set_val(item->ctx, 0);
        REQUIRE(!visible && !frames(4));
        item->set_val(item->ctx, 1);
        REQUIRE(!frames(1) && frames(2) > 20);
    } else {
        REQUIRE(phase == 2 && !frames(4)); // EVF active
        int before = visibility_calls;
        plugin->on_deinit(&ctx, S5_DEINIT_UNLOAD);
        REQUIRE(!item->get_val(item->ctx) && visibility_calls == before);
        REQUIRE(plugin->on_register(&ctx) == 0);
        item->set_val(item->ctx, 1);
        REQUIRE(item->get_val(item->ctx));
        plugin->on_deinit(&ctx, S5_DEINIT_POWER_OFF);
        REQUIRE(!item->get_val(item->ctx) && visibility_calls == before + 1);
    }
    return 0;
}
