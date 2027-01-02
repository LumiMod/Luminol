/* DC-S5 V2.90 rear-LCD exposure overlay. Uses read-only samples and the Core HUD service. */
#include "s5_plugin_abi.h"
#include "lumisens_inc/pose.h"

#define LS_ID 0x534e534cu /* LSNS */
static const S5TrEntry k_lumisens_tr[] = {
    TRANSLATION("lumisens.enable", S5_LANG_EN, "Rotated exposure HUD"),
    TRANSLATION("lumisens.enable", S5_LANG_ZH, "参数重绘"),
    TRANSLATION("lumisens.tab", S5_LANG_EN, "LumiSense"),
    TRANSLATION("lumisens.tab", S5_LANG_ZH, "LumiSense"),
};
enum { OFF, REDRAW, PW = 960, PH = 640 };
static const S5SysSvc *sys;
static const S5UiSvc *ui;
static const S5KeySvc *keys;
static S5UiHandle hud = S5_UI_INVALID_HANDLE;
static int mode;
static unsigned busy, reset_filter;
static LsPose filter;
static void ls_fill(int x, int y, int w, int h, int radius, uint32_t rgba) {
    ui->gfx_fill_rrect(x, y, w, h, radius, rgba);
}
#include "lumisens_inc/exposure.h"

// The S5 V2.90 axis reader references 0x08b18d88 through the literal at 0x0671d4bc.
// Check the reader instructions and literal before touching the live sample (+12).
// These checks are layout guards, not a general firmware detector.
static int matches_layout(void) {
    return *(const volatile uint32_t *)0x0671d250u == 0x80314429u &&
           *(const volatile uint32_t *)0x0671d25cu == 0x8bb981b1u &&
           *(const volatile uint32_t *)0x0671d260u == 0x8c3981f1u &&
           *(const volatile uint32_t *)0x0671d4bcu == 0x08b18d88u;
}

static int active(void) {
    S5ScreenState s = {0};
    return !ui->is_open() && keys->is_live_shooting_view() &&
           keys->get_screen_state(&s) == S5_KEY_SCOPE_LIVEVIEW && s.screen_id == 0x1001u &&
           s.is_live_shooting;
}

static void draw(void *ctx, int32_t w, int32_t h) {
    (void)ctx;
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&reset_filter, 0u, __ATOMIC_ACQUIRE)) filter = (LsPose){0};
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) && w == PW && h == PH && active() && matches_layout() &&
        *(volatile const uint32_t *)0x0b14bfc0u == 0) {
        // Mode 0 is the rear LCD. Read Z/X/Y twice to reject torn samples.
        const volatile int16_t *a = (const volatile int16_t *)0x08b18d94u;
        int z = a[0], x = a[1], y = a[2];
        if (z == a[0] && x == a[1] && y == a[2]) {
            int p = ls_update(&filter, sys->tick_ms(), x / 4, y / 4, z / 4);
            if (p > LS_NORMAL) {
                // Native preview Q8 Tv/Sv fields shared with timelaps.c.
                // Av at +8 from Tv is provisional and may vary with the lens.
                const int16_t tv = *(const volatile int16_t *)0x08b44272u;
                const int16_t av = *(const volatile int16_t *)0x08b4427au;
                const int16_t sv = *(const volatile int16_t *)0x08b442a8u;
                ls_exposure(p, w, h, tv, av, sv);
            }
        }
    } else
        filter = (LsPose){0};
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
}

static int32_t get(void *ctx) {
    (void)ctx;
    return __atomic_load_n(&mode, __ATOMIC_ACQUIRE);
}

static void set(void *ctx, int32_t v) {
    (void)ctx;
    if (hud < 0) return;
    const int on = (v == REDRAW);
    if (get(NULL) == on) return;
    __atomic_store_n(&reset_filter, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&mode, on, __ATOMIC_RELEASE);
    if (ui->set_hud_visible(hud, on) < 0) __atomic_store_n(&mode, OFF, __ATOMIC_RELEASE);
}

static int start(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service) return -1;
    ui = ctx->query_service(S5_SVC_UI, 1);
    sys = ctx->query_service(S5_SVC_SYS, 1);
    keys = ctx->query_service(S5_SVC_KEY, 1);
    if (!ui || ui->struct_size < sizeof(*ui) || !ui->register_hud || !ui->set_hud_visible || !ui->is_open ||
        !ui->add_l1_tab || !ui->register_item || !ui->gfx_fill_rrect || !sys ||
        sys->struct_size < offsetof(S5SysSvc, log_str) || !sys->tick_ms || !keys ||
        keys->struct_size < sizeof(*keys) || !keys->is_live_shooting_view || !keys->get_screen_state)
        return -2;
    if (!ui->register_translations || S5_UI_REG_TR(ui, k_lumisens_tr) < 0) return -2;
    static const S5UiHudSpec spec = {
        .plugin_fourcc = LS_ID, .name = "lumisens.tab", .refresh_ms = 100, .on_render = draw};
    static const S5UiItemSpec toggle = {.plugin_fourcc = LS_ID,
                                        .item_id = 0x141,
                                        .kind = S5_UI_TOGGLE,
                                        .flags = S5_UI_FLAG_PERSIST,
                                        .label = "lumisens.enable",
                                        .get_val = get,
                                        .set_val = set};
    hud = ui->register_hud(&spec);
    if (hud < 0) return -3;
    S5UiHandle tab = ui->add_l1_tab("lumisens.tab", LS_ID);
    if (tab < 0 || ui->register_item(tab, &toggle) < 0) return -4;
    return 0;
}

static void stop(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    (void)reason;
    // Core already detached this owner's HUD on unload. Keep both teardown paths local.
    __atomic_store_n(&mode, OFF, __ATOMIC_RELEASE);
    hud = S5_UI_INVALID_HANDLE;
}

static const S5PluginDesc desc = {.magic = S5_PLUGIN_DESC_MAGIC,
                                  .abi_major = S5_PLUGIN_ABI_MAJOR,
                                  .name = "lumisens",
                                  .on_register = start,
                                  .on_deinit = stop};
__attribute__((section(".text.s5_plugin_entry"))) const S5PluginDesc *s5_plugin_entry(void) {
    return &desc;
}
