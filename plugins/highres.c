/* DC-S5 V2.90: exposure ranges and optional stabilization in High Resolution mode. */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "generated/s5_redlines.h"

#define HIGHRES_ACTIVE      0x08CC57C2u
#define CAPTURE_SESSION     0x08AA7A74u
#define CAPTURE_WAITER      0x08AA7A8Cu
#define CAPTURE_CALLBACK    0x08AA7EF8u
#define MOVIE_RECORDING     0x0B3939D8u
#define UI_UPTIME_MS        0x08AB6394u

#define FOURCC_HRES           0x53455248u
#define STABILIZER_GATE_CALL  0x066866F8u
#define HANDHELD_REQUEST      0x08CC57C8u
#define STABILIZER_REQUEST    0x08CC1831u
#define CAPTURE_SETUP         0x08CD0940u
#define SINGLE_SHOT_MODE      0x100u
/* Both Motion Blur Processing options use the same eight-frame capture mode. */
#define EIGHT_FRAME_MODE      0x501u
#define STOCK_CAPTURE_ROUTE   0x20000u

#define MOTION_GET_CALL       0x065DBF18u
#define MOTION_SET_CALL       0x068AB4FEu
#define FRAME_COMMAND_CALL    0x067C37EAu
#define FUSION_QUEUE_CALL     0x0679E712u
#define FUSION_WORKER         0x0679DFEBu
#define UI_HEARTBEAT_CALL     0x06475E62u
#define TRIPOD_TIP_MS         3000u

#define SHUTTER_SELECTOR    0x06784148u
#define MODE_SHUTTER_LIMIT  0x067843D0u
#define AE_HIGHRES_CHECK    0x064AE356u
#define AE_STANDARD_CHECK   0x064AE388u
#define AE_SHUTTER_LIMIT    0x064AE3BCu
#define UI_SHUTTER_MIRROR   0x06782F7Eu

#define TV_8_SECONDS        0xFFFFFD00u
#define TV_60_SECONDS       0xFFFFFA00u
#define ISO_3200_INDEX      20u
#define ISO_51200_INDEX     36u
#define ISO_204800_INDEX    42u
#define ARRAY_COUNT(a)     (sizeof(a) / sizeof((a)[0]))

typedef struct {
    uint32_t address;
    uint32_t stock;
    uint32_t extended;
    uint8_t size;
} LimitPatch;

#define ISO_LIMIT(address, instruction, next, ceiling) { \
    (address), ((uint32_t)(next) << 16) | (instruction) | ISO_3200_INDEX, \
    ((uint32_t)(next) << 16) | (instruction) | (ceiling), 2u \
}

/*
 * Raise the high-resolution manual cap to the highest native ISO. The native
 * tables enforce Extended ISO and the active photo style. Keep the Auto ISO
 * ceiling at 51200 and let the native setting apply any lower user limit.
 */
static const LimitPatch s_limits[] = {
    {AE_SHUTTER_LIMIT, TV_8_SECONDS, TV_60_SECONDS, 4u},
    ISO_LIMIT(0x06453076u, 0x2C00u, 0xD804u, ISO_204800_INDEX), /* Manual validation. */
    ISO_LIMIT(0x06453264u, 0x2C00u, 0xD915u, ISO_204800_INDEX), /* Manual normalization. */
    ISO_LIMIT(0x06453268u, 0x2400u, 0xE013u, ISO_204800_INDEX),
    ISO_LIMIT(0x0645334Eu, 0x2C00u, 0xD900u, ISO_204800_INDEX), /* Final manual normalization. */
    ISO_LIMIT(0x06453352u, 0x2400u, 0xF261u, ISO_204800_INDEX),
    ISO_LIMIT(0x06457AA4u, 0x2C00u, 0xD902u, ISO_51200_INDEX), /* Auto ISO upper limit. */
    ISO_LIMIT(0x06457AACu, 0x2400u, 0xF25Du, ISO_51200_INDEX),
    ISO_LIMIT(0x0645ED10u, 0x2C00u, 0xD902u, ISO_51200_INDEX), /* Auto ISO limit validation. */
    {MODE_SHUTTER_LIMIT, TV_8_SECONDS, TV_60_SECONDS, 4u},
};

static const uint16_t s_shutter_selector[] = {
    0xF4CEu, 0xFC59u, 0xB130u, 0x489Fu, 0x7800u,
    0xB108u, 0x2000u, 0xE012u, 0x489Du, 0xE010u,
};
static const uint16_t s_ae_highres_check[] = {0xF890u, 0x11F0u, 0x2901u, 0xD014u};
static const uint16_t s_ae_standard_check[] = {
    0xF890u, 0x01EFu, 0xB108u, 0x2700u, 0xE03Au, 0x4F0Au,
};
static const uint16_t s_ui_mirror[] = {0xF9B0u, 0x0B96u, 0x42A0u, 0xD014u};

static const uint16_t s_stabilizer_call[] = {0xF7FFu, 0xFFEAu, 0xB108u, 0x2000u};
static const uint16_t s_motion_get_call[] = {0xF68Au, 0xFBE5u, 0xB280u, 0xBD10u};
static const uint16_t s_motion_set_call[] = {0xF7BBu, 0xF0F6u, 0xE0F2u, 0x982Bu};
static const uint16_t s_frame_command_call[] = {0xF001u, 0xFB2Au, 0xE01Bu, 0x9806u};
static const uint16_t s_fusion_queue_call[] = {0xF6C6u, 0xFFB7u, 0xE77Eu, 0x98CAu};

typedef uint32_t (*stabilizer_gate_fn)(void);
typedef struct {
    const uint32_t *descriptor;
    uint32_t frame;
    void *geometry;
    uint8_t motion_processing;
} FusionArgs;

_Static_assert(offsetof(FusionArgs, motion_processing) == 0xCu, "Native fusion argument layout");

static const S5CoreApi *s_api;
static stabilizer_gate_fn s_stock_gate;
static uint32_t (*s_stock_motion_get)(void);
static void (*s_stock_motion_set)(uint32_t);
static void (*s_stock_frame_command)(void *, uint32_t, uint32_t);
static int (*s_stock_fusion_queue)(uint32_t, uintptr_t, FusionArgs *);
static void (*s_next_heartbeat)(void);
static uint32_t s_stabilizer_enabled;
static void *s_next_mirror __asm__("highres_next_mirror") __attribute__((used));
static size_t s_applied;
static S5UiHandle s_tip_hud = S5_UI_INVALID_HANDLE;
static S5HookId s_tip_tick_hook = S5_HOOK_INVALID_ID;
static uint32_t s_tip_started;
static uint8_t s_tip_shown;
static uint8_t s_tip_visible;

static uint8_t stock_setting(uint32_t address)
{
    return *(const volatile uint8_t *)(uintptr_t)address;
}

static int handheld_enabled(void)
{
    return __atomic_load_n(&s_stabilizer_enabled, __ATOMIC_ACQUIRE) != 0u &&
           stock_setting(HANDHELD_REQUEST) == 0u;
}

static int camera_idle(void)
{
    return stock_setting(CAPTURE_SESSION) == 0u &&
           *(const volatile uint32_t *)(uintptr_t)CAPTURE_WAITER == 0u &&
           *(const volatile uint32_t *)(uintptr_t)CAPTURE_CALLBACK == 0u &&
           stock_setting(MOVIE_RECORDING) == 0u;
}

static uint32_t motion_get(void)
{
    return handheld_enabled() ? 1u : s_stock_motion_get();
}

static void motion_set(uint32_t value)
{
    if (!handheld_enabled())
        s_stock_motion_set(value);
}

/* Preserve the camera's saved motion-processing choice. Apply MODE2 to the
 * stock per-frame command and to the final eight-frame fusion request. */
static void frame_command(void *args, uint32_t command, uint32_t value)
{
    s_stock_frame_command(args, command, value);
    if (handheld_enabled() && stock_setting(HIGHRES_ACTIVE) == 1u)
        ((uint16_t *)args)[2] = 1u;
}

static int queue_fusion(uint32_t task, uintptr_t worker, FusionArgs *args)
{
    if (handheld_enabled() && worker == FUSION_WORKER && args && args->descriptor &&
        *args->descriptor == EIGHT_FRAME_MODE)
        args->motion_processing = 1u;
    return s_stock_fusion_queue(task, worker, args);
}

static uint32_t stabilizer_gate(void)
{
    uint32_t blocked = s_stock_gate ? s_stock_gate() : 1u;
    if (blocked != 1u || !handheld_enabled() || stock_setting(HIGHRES_ACTIVE) != 1u)
        return blocked;

    /* For the stock enabled requests, let the selector use its lens-dependent mode. */
    uint8_t requested = stock_setting(STABILIZER_REQUEST);
    if (requested != 1u && requested != 2u && requested != 0xffu)
        return blocked;

    const volatile uint32_t *setup = (const volatile uint32_t *)(uintptr_t)CAPTURE_SETUP;
    uint32_t mode = setup[0];
    uint32_t route = setup[1];
    uint32_t frames = setup[5];

    /* A cold boot has no published capture plan before the first shot. */
    if (mode == 0u && route == 0u && frames == 0u &&
        setup[2] == 0u && setup[3] == 0u && setup[4] == 0u)
        return 0u;

    if (route != STOCK_CAPTURE_ROUTE)
        return blocked;

    if (mode == EIGHT_FRAME_MODE && frames == 8u)
        return 0u;

    /* Entering high resolution can refresh IBIS before publishing the new plan. */
    if (mode == SINGLE_SHOT_MODE && frames == 0u)
        return 0u;

    return blocked;
}

/* Enum index zero is the default used by the core's reset and KV service. */
static int32_t get_stabilizer_option(void *ctx)
{
    (void)ctx;
    return __atomic_load_n(&s_stabilizer_enabled, __ATOMIC_ACQUIRE) == 0u;
}

static void set_stabilizer_option(void *ctx, int32_t value)
{
    (void)ctx;
    if (value == get_stabilizer_option(0))
        return;
    if (!camera_idle()) {
        if (s_api->ui_toast)
            s_api->ui_toast("拍摄结束后再切换防抖", 2000u);
        return;
    }
    __atomic_store_n(&s_stabilizer_enabled, value == 0, __ATOMIC_RELEASE);

    /* Apply through the camera's normal settings refresh on mode entry. */
    if (stock_setting(HIGHRES_ACTIVE) == 1u && s_api->ui_toast)
        s_api->ui_toast("重进高分辨率以应用开关", 2200u);
}

static void format_tripod_tip(void *ctx, char *buf, uint32_t cap)
{
    (void)ctx;
    static const char tip[] = "建议关闭防抖";
    if (cap >= sizeof(tip)) {
        for (size_t i = 0u; i < sizeof(tip); ++i)
            buf[i] = tip[i];
    } else if (cap != 0u) {
        buf[0] = '\0';
    }
}

static void draw_tripod_tip(void *ctx, int32_t width, int32_t height)
{
    (void)ctx;
    const char *text = "手持防抖已开启，三脚架拍摄建议关闭";
    int32_t tw = s_api->gfx_measure_text(1u, text);
    if (tw > 0 && tw + 32 <= width) {
        int32_t x = (width - tw) / 2;
        int32_t y = height - 90;
        s_api->gfx_fill_rrect(x - 12, y - 5, tw + 24, 34, 5, 0x000000D9u);
        s_api->gfx_draw_text(x, y, 1u, S5_UI_COL_WHITE, text);
    }
}

static void tripod_tip_heartbeat(void)
{
    uint32_t now = *(const volatile uint32_t *)(uintptr_t)UI_UPTIME_MS;
    int in_highres = stock_setting(HIGHRES_ACTIVE) == 1u;
    if (!in_highres)
        s_tip_shown = 0u;

    int eligible = in_highres && handheld_enabled() && camera_idle() &&
                   !s_api->ui_is_open() && s_api->is_live_shooting_view();
    int visible = 0;
    if (eligible && now != 0u) {
        if (!s_tip_shown) {
            s_tip_shown = 1u;
            s_tip_started = now;
            visible = 1;
        } else if (s_tip_visible && now - s_tip_started < TRIPOD_TIP_MS) {
            visible = 1;
        }
    }
    if (s_tip_visible != (uint8_t)visible) {
        s_tip_visible = (uint8_t)visible;
        (void)s_api->ui_set_hud_visible(s_tip_hud, visible);
    }
    s_next_heartbeat();
}

static void register_tripod_tip(const S5CoreApi *api)
{
    if (api->struct_size < offsetof(S5CoreApi, is_live_shooting_view) + sizeof(api->is_live_shooting_view) ||
        !api->is_live_shooting_view || !api->ui_is_open || !api->ui_register_hud ||
        !api->ui_set_hud_visible || !api->gfx_measure_text || !api->gfx_fill_rrect || !api->gfx_draw_text)
        return;

    static const S5UiHudSpec tip = {
        .plugin_fourcc = FOURCC_HRES,
        .name = "脚架防抖提示",
        .on_render = draw_tripod_tip,
    };
    s_tip_hud = api->ui_register_hud(&tip);
    if (s_tip_hud != S5_UI_INVALID_HANDLE)
        (void)api->hook_bl(UI_HEARTBEAT_CALL, tripod_tip_heartbeat, &s_tip_tick_hook, (void **)&s_next_heartbeat);
}

static int idle_outside_highres(void)
{
    return stock_setting(HIGHRES_ACTIVE) == 0u && camera_idle();
}

static int matches(uint32_t address, const uint16_t *words, size_t count)
{
    const volatile uint16_t *p = (const volatile uint16_t *)(uintptr_t)address;
    for (size_t i = 0u; i < count; ++i) {
        if (p[i] != words[i])
            return 0;
    }
    return 1;
}

static int valid_hook_site(uint32_t address, const uint16_t *words, size_t count)
{
    return !s5_addr_is_protected(address, count * sizeof(*words)) &&
           matches(address, words, count);
}

static uint32_t read_limit_site(const LimitPatch *patch)
{
    const volatile uint16_t *p = (const volatile uint16_t *)(uintptr_t)patch->address;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 16);
}

static void write_limit_site(const LimitPatch *patch, uint32_t value)
{
    if (patch->size == 2u)
        *(volatile uint16_t *)(uintptr_t)patch->address = (uint16_t)value;
    else
        *(volatile uint32_t *)(uintptr_t)patch->address = value;
    s_api->icache_sync_smp(patch->address, patch->size);
}

static void restore_limits(void)
{
    while (s_applied != 0u) {
        const LimitPatch *patch = &s_limits[--s_applied];
        if (read_limit_site(patch) == patch->extended)
            write_limit_site(patch, patch->stock);
    }
}

/*
 * The LCD and dial share the shutter mirror. In manual exposure, use the
 * selected long shutter value when the preview still reports its 8 s limit.
 * r0 holds the UI settings and r8 points to the selected shutter value.
 * Resume through the hook trampoline, preserving the registers it receives.
 */
__attribute__((naked, noinline))
static void update_shutter_mirror(void)
{
    __asm__ volatile(
        "push {r1, r2}\n"
        "cmn.w r4, #768\n"
        "bne 1f\n"
        "ldrb.w r1, [r0, #0xa80]\n"
        "cmp r1, #0x12\n"
        "bne 1f\n"
        "ldrb.w r1, [r8, #4]\n"
        "cmp r1, #1\n"
        "bne 1f\n"
        "ldrb.w r1, [r8, #10]\n"
        "cbnz r1, 1f\n"
        "ldr r2, 3f\n"
        "ldr r1, [r2]\n"
        "ldr r2, 4f\n"
        "cmp r1, r2\n"
        "bne 1f\n"
        "ldrsh.w r1, [r8]\n"
        "cmp r1, r2\n"
        "blt 1f\n"
        "cmn.w r1, #768\n"
        "bge 1f\n"
        "mov r4, r1\n"
        "1: ldr r1, 2f\n"
        "ldr r1, [r1]\n"
        "ldr r2, [sp, #4]\n"
        "str r1, [sp, #4]\n"
        "pop {r1, pc}\n"
        ".balign 4\n"
        "2: .word highres_next_mirror\n"
        "3: .word 0x067843d0\n"
        "4: .word 0xfffffa00\n"
    );
}

static void on_deinit(void)
{
    __atomic_store_n(&s_stabilizer_enabled, 0u, __ATOMIC_RELEASE);
    if (s_tip_tick_hook != S5_HOOK_INVALID_ID && s_api->hook_remove)
        (void)s_api->hook_remove(s_tip_tick_hook);
    restore_limits();
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api)
{
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR ||
        api->struct_size < offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit) ||
        !api->icache_sync_smp || !api->hook_inline || !api->hook_bl ||
        !api->ui_add_l1_tab || !api->ui_register_item || !api->register_deinit)
        return -1;
    if (!idle_outside_highres())
        return -2;

    if (!valid_hook_site(STABILIZER_GATE_CALL, s_stabilizer_call, ARRAY_COUNT(s_stabilizer_call)) ||
        !valid_hook_site(MOTION_GET_CALL, s_motion_get_call, ARRAY_COUNT(s_motion_get_call)) ||
        !valid_hook_site(MOTION_SET_CALL, s_motion_set_call, ARRAY_COUNT(s_motion_set_call)) ||
        !valid_hook_site(FRAME_COMMAND_CALL, s_frame_command_call, ARRAY_COUNT(s_frame_command_call)) ||
        !valid_hook_site(FUSION_QUEUE_CALL, s_fusion_queue_call, ARRAY_COUNT(s_fusion_queue_call)) ||
        !valid_hook_site(UI_SHUTTER_MIRROR, s_ui_mirror, ARRAY_COUNT(s_ui_mirror)) ||
        !matches(SHUTTER_SELECTOR, s_shutter_selector, ARRAY_COUNT(s_shutter_selector)) ||
        !matches(AE_HIGHRES_CHECK, s_ae_highres_check, ARRAY_COUNT(s_ae_highres_check)) ||
        !matches(AE_STANDARD_CHECK, s_ae_standard_check, ARRAY_COUNT(s_ae_standard_check)))
        return -3;
    for (size_t i = 0u; i < ARRAY_COUNT(s_limits); ++i) {
        const LimitPatch *patch = &s_limits[i];
        if (s5_addr_is_protected(patch->address, 4u) || read_limit_site(patch) != patch->stock)
            return -3;
    }

    s_api = api;
    if (api->register_deinit(on_deinit) != 0)
        return -4;

    static const char *const stabilizer_options[] = {"开启（默认）", "关闭"};
    static const S5UiItemSpec option = {
        .plugin_fourcc = FOURCC_HRES,
        .item_id = 1u,
        .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "高分辨率防抖",
        .enum_labels = stabilizer_options,
        .enum_count = ARRAY_COUNT(stabilizer_options),
        .get_val = get_stabilizer_option,
        .set_val = set_stabilizer_option,
    };
    static const S5UiItemSpec tripod = {
        .plugin_fourcc = FOURCC_HRES,
        .item_id = 2u,
        .kind = S5_UI_INFO,
        .label = "三脚架拍摄",
        .format_val = format_tripod_tip,
    };
    S5UiHandle page = api->ui_add_l1_tab("手持摇摇乐", FOURCC_HRES);
    if (page == S5_UI_INVALID_HANDLE || api->ui_register_item(page, &option) == S5_UI_INVALID_HANDLE ||
        api->ui_register_item(page, &tripod) == S5_UI_INVALID_HANDLE)
        return -5;

    S5HookId hook_id;
    if (api->hook_bl(STABILIZER_GATE_CALL, stabilizer_gate, &hook_id, (void **)&s_stock_gate) != S5_HOOK_OK ||
        api->hook_bl(MOTION_GET_CALL, motion_get, &hook_id, (void **)&s_stock_motion_get) != S5_HOOK_OK ||
        api->hook_bl(MOTION_SET_CALL, motion_set, &hook_id, (void **)&s_stock_motion_set) != S5_HOOK_OK ||
        api->hook_bl(FRAME_COMMAND_CALL, frame_command, &hook_id, (void **)&s_stock_frame_command) != S5_HOOK_OK ||
        api->hook_bl(FUSION_QUEUE_CALL, queue_fusion, &hook_id, (void **)&s_stock_fusion_queue) != S5_HOOK_OK ||
        api->hook_inline(UI_SHUTTER_MIRROR, update_shutter_mirror, &hook_id, &s_next_mirror) != S5_HOOK_OK)
        return -6;
    for (size_t i = 0u; i < ARRAY_COUNT(s_limits); ++i) {
        const LimitPatch *patch = &s_limits[i];
        if (!idle_outside_highres() || read_limit_site(patch) != patch->stock) {
            restore_limits();
            return -7;
        }
        write_limit_site(patch, patch->extended);
        ++s_applied;
    }

    int32_t saved_option = 0;
    if (api->kv_open_self && api->kv_get_i32) {
        S5KvHandle cfg = api->kv_open_self();
        if (cfg != S5_KV_INVALID_HANDLE)
            (void)api->kv_get_i32(cfg, "_ui.1", &saved_option);
    }
    __atomic_store_n(&s_stabilizer_enabled, saved_option == 0, __ATOMIC_RELEASE);
    register_tripod_tip(api);
    return 0;
}
