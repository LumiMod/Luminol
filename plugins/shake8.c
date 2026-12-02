#include <stddef.h>
#include "s5_plugin_abi.h"

#define FOURCC_SHK8              0x384B4853u

/* DC-S5 V2.90 native stabilizer selector and capture settings. */
#define STABILIZER_GATE_CALL     0x066866F8u
#define HIGHRES_ACTIVE           0x08CC57C2u
#define HANDHELD_REQUEST         0x08CC57C8u
#define STABILIZER_REQUEST       0x08CC1831u
#define CAPTURE_SETUP            0x08CD0940u
#define SINGLE_SHOT_MODE         0x100u
/* Both Motion Blur Processing options use the same eight-frame capture mode. */
#define EIGHT_FRAME_MODE         0x501u
#define STOCK_CAPTURE_ROUTE      0x20000u

typedef uint32_t (*stabilizer_gate_fn)(void);

static const S5CoreApi *s_api;
static stabilizer_gate_fn s_stock_gate;
static uint32_t s_enabled;

static uint8_t stock_setting(uint32_t address)
{
    return *(const volatile uint8_t *)(uintptr_t)address;
}

static uint32_t stabilizer_gate(void)
{
    uint32_t blocked = s_stock_gate ? s_stock_gate() : 1u;
    if (blocked != 1u || !__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE) ||
        stock_setting(HIGHRES_ACTIVE) != 1u || stock_setting(HANDHELD_REQUEST) != 0u)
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

static int32_t get_enabled(void *ctx)
{
    (void)ctx;
    return (int32_t)__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE);
}

static void set_enabled(void *ctx, int32_t value)
{
    (void)ctx;
    __atomic_store_n(&s_enabled, value != 0, __ATOMIC_RELEASE);

    /* Apply through the camera's normal settings refresh on mode entry. */
    if (stock_setting(HIGHRES_ACTIVE) == 1u && s_api->ui_toast)
        s_api->ui_toast("重进高分辨率以应用开关", 2200u);
}

static void on_deinit(void)
{
    __atomic_store_n(&s_enabled, 0u, __ATOMIC_RELEASE);
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api)
{
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR ||
        api->struct_size < offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit) ||
        !api->hook_bl || !api->ui_add_l1_tab || !api->ui_register_item || !api->register_deinit)
        return -1;

    const volatile uint16_t *call = (const volatile uint16_t *)(uintptr_t)STABILIZER_GATE_CALL;
    if (call[0] != 0xF7FFu || call[1] != 0xFFEAu || call[2] != 0xB108u || call[3] != 0x2000u)
        return -2;

    s_api = api;
    if (api->register_deinit(on_deinit) != 0)
        return -3;

    static const S5UiItemSpec toggle = {
        .plugin_fourcc = FOURCC_SHK8,
        .item_id = 1u,
        .kind = S5_UI_TOGGLE,
        .label = "高分辨率防抖",
        .get_val = get_enabled,
        .set_val = set_enabled,
    };
    S5UiHandle page = api->ui_add_l1_tab("手持摇摇乐", FOURCC_SHK8);
    if (page == S5_UI_INVALID_HANDLE || api->ui_register_item(page, &toggle) == S5_UI_INVALID_HANDLE)
        return -4;

    S5HookId selector = S5_HOOK_INVALID_ID;
    if (api->hook_bl(STABILIZER_GATE_CALL, stabilizer_gate, &selector,
                     (void **)&s_stock_gate) != S5_HOOK_OK)
        return -5;
    return 0;
}
