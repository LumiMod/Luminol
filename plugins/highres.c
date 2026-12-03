/* DC-S5 V2.90: exposure ranges and optional stabilization in High Resolution mode. */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "generated/s5_redlines.h"

#define HIGHRES_ACTIVE      0x08CC57C2u
#define CAPTURE_SESSION     0x08AA7A74u
#define CAPTURE_WAITER      0x08AA7A8Cu
#define CAPTURE_CALLBACK    0x08AA7EF8u
#define MOVIE_RECORDING     0x0B3939D8u

#define FOURCC_HRES           0x53455248u
#define STABILIZER_GATE_CALL  0x066866F8u
#define HANDHELD_REQUEST      0x08CC57C8u
#define STABILIZER_REQUEST    0x08CC1831u
#define CAPTURE_SETUP         0x08CD0940u
#define SINGLE_SHOT_MODE      0x100u
/* Both Motion Blur Processing options use the same eight-frame capture mode. */
#define EIGHT_FRAME_MODE      0x501u
#define STOCK_CAPTURE_ROUTE   0x20000u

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

typedef uint32_t (*stabilizer_gate_fn)(void);

static const S5CoreApi *s_api;
static stabilizer_gate_fn s_stock_gate;
static uint32_t s_stabilizer_enabled;
static void *s_next_mirror __asm__("highres_next_mirror") __attribute__((used));
static size_t s_applied;

static uint8_t stock_setting(uint32_t address)
{
    return *(const volatile uint8_t *)(uintptr_t)address;
}

static uint32_t stabilizer_gate(void)
{
    uint32_t blocked = s_stock_gate ? s_stock_gate() : 1u;
    if (blocked != 1u || !__atomic_load_n(&s_stabilizer_enabled, __ATOMIC_ACQUIRE) ||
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

static int32_t get_stabilizer_enabled(void *ctx)
{
    (void)ctx;
    return (int32_t)__atomic_load_n(&s_stabilizer_enabled, __ATOMIC_ACQUIRE);
}

static void set_stabilizer_enabled(void *ctx, int32_t value)
{
    (void)ctx;
    __atomic_store_n(&s_stabilizer_enabled, value != 0, __ATOMIC_RELEASE);

    /* Apply through the camera's normal settings refresh on mode entry. */
    if (stock_setting(HIGHRES_ACTIVE) == 1u && s_api->ui_toast)
        s_api->ui_toast("重进高分辨率以应用开关", 2200u);
}

static int idle_outside_highres(void)
{
    return stock_setting(HIGHRES_ACTIVE) == 0u &&
           stock_setting(CAPTURE_SESSION) == 0u &&
           *(const volatile uint32_t *)(uintptr_t)CAPTURE_WAITER == 0u &&
           *(const volatile uint32_t *)(uintptr_t)CAPTURE_CALLBACK == 0u &&
           stock_setting(MOVIE_RECORDING) == 0u;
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

    if (s5_addr_is_protected(STABILIZER_GATE_CALL, sizeof(s_stabilizer_call)) ||
        !matches(STABILIZER_GATE_CALL, s_stabilizer_call, ARRAY_COUNT(s_stabilizer_call)) ||
        s5_addr_is_protected(UI_SHUTTER_MIRROR, sizeof(s_ui_mirror)) ||
        !matches(UI_SHUTTER_MIRROR, s_ui_mirror, ARRAY_COUNT(s_ui_mirror)) ||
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

    static const S5UiItemSpec toggle = {
        .plugin_fourcc = FOURCC_HRES,
        .item_id = 1u,
        .kind = S5_UI_TOGGLE,
        .label = "高分辨率防抖",
        .get_val = get_stabilizer_enabled,
        .set_val = set_stabilizer_enabled,
    };
    S5UiHandle page = api->ui_add_l1_tab("手持摇摇乐", FOURCC_HRES);
    if (page == S5_UI_INVALID_HANDLE || api->ui_register_item(page, &toggle) == S5_UI_INVALID_HANDLE)
        return -5;

    S5HookId hook_id;
    if (api->hook_bl(STABILIZER_GATE_CALL, stabilizer_gate, &hook_id, (void **)&s_stock_gate) != S5_HOOK_OK ||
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
    return 0;
}
