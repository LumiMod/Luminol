/* DC-S5 V2.90: extend the shutter and ISO ranges in High Resolution mode. */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "generated/s5_redlines.h"

#define HIGHRES_ACTIVE      0x08CC57C2u
#define CAPTURE_SESSION     0x08AA7A74u
#define CAPTURE_WAITER      0x08AA7A8Cu
#define CAPTURE_CALLBACK    0x08AA7EF8u
#define MOVIE_RECORDING     0x0B3939D8u

#define SHUTTER_SELECTOR    0x06784148u
#define MODE_SHUTTER_LIMIT  0x067843D0u
#define AE_HIGHRES_CHECK    0x064AE356u
#define AE_STANDARD_CHECK   0x064AE388u
#define AE_SHUTTER_LIMIT    0x064AE3BCu
#define UI_SHUTTER_MIRROR   0x06782F6Cu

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
/* Shutter mirror entry and the two comparisons that consume r5 and r4. */
static const uint16_t s_ui_mirror[] = {
    0xF9B0u, 0x0B90u, 0x42A8u, 0xD003u, 0x48AAu, 0x2601u, 0xF8A0u,
    0x5B90u, 0x48A8u, 0xF9B0u, 0x0B96u, 0x42A0u, 0xD014u,
};
_Static_assert((UI_SHUTTER_MIRROR & 3u) == 0u, "Shutter mirror needs an aligned Thumb-2 hook");

static const S5SysSvc *s_sys;
static void *s_next_mirror __asm__("hrexp_next_mirror") __attribute__((used));
static size_t s_applied;

static int idle_outside_highres(void)
{
    return *(const volatile uint8_t *)(uintptr_t)HIGHRES_ACTIVE == 0u &&
           *(const volatile uint8_t *)(uintptr_t)CAPTURE_SESSION == 0u &&
           *(const volatile uint32_t *)(uintptr_t)CAPTURE_WAITER == 0u &&
           *(const volatile uint32_t *)(uintptr_t)CAPTURE_CALLBACK == 0u &&
           *(const volatile uint8_t *)(uintptr_t)MOVIE_RECORDING == 0u;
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
    if (patch->size == 4u)
        return __atomic_load_n((const uint32_t *)(uintptr_t)patch->address, __ATOMIC_RELAXED);
    const volatile uint16_t *p = (const volatile uint16_t *)(uintptr_t)patch->address;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 16);
}

static int replace_limit_site(const LimitPatch *patch, uint32_t from, uint32_t to)
{
    int replaced;
    if (patch->size == 2u) {
        /* The adjacent halfword is a fingerprint, outside the write. */
        uint16_t expected = (uint16_t)from;
        replaced = __atomic_compare_exchange_n((uint16_t *)(uintptr_t)patch->address,
                                              &expected, (uint16_t)to, 0,
                                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    } else {
        replaced = __atomic_compare_exchange_n((uint32_t *)(uintptr_t)patch->address,
                                              &from, to, 0,
                                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
    if (replaced)
        s_sys->icache_sync_smp(patch->address, patch->size);
    return replaced;
}

static void restore_limits(void)
{
    while (s_applied != 0u) {
        const LimitPatch *patch = &s_limits[--s_applied];
        (void)replace_limit_site(patch, patch->extended, patch->stock);
    }
    s_sys = NULL;
}

/*
 * The LCD and dial share the shutter mirror. In manual exposure, use the
 * selected long shutter value when the preview still reports its 8 s limit.
 * At the aligned ldrsh.w, r0 holds the UI settings and r8 points to the
 * selected shutter value. The next stock cmp initializes the flags. Only
 * r4, the preview shutter later written to the mirror, may change.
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
        "2: .word hrexp_next_mirror\n"
        "3: .word 0x067843d0\n"
        "4: .word 0xfffffa00\n"
    );
}

static int hrexp_on_register(const S5PluginCtx *ctx)
{
    if (!ctx || !ctx->query_service)
        return -1;
    const S5SysSvc *sys = ctx->query_service(S5_SVC_SYS, 1u);
    const S5HookSvc *hook = ctx->query_service(S5_SVC_HOOK, 1u);
    if (!sys || !sys->icache_sync_smp || !hook || !hook->hook_inline)
        return -1;
    if (!idle_outside_highres())
        return -2;

    if (s5_addr_is_protected(UI_SHUTTER_MIRROR, sizeof(s_ui_mirror)) ||
        !matches(UI_SHUTTER_MIRROR, s_ui_mirror, ARRAY_COUNT(s_ui_mirror)) ||
        !matches(SHUTTER_SELECTOR, s_shutter_selector, ARRAY_COUNT(s_shutter_selector)) ||
        !matches(AE_HIGHRES_CHECK, s_ae_highres_check, ARRAY_COUNT(s_ae_highres_check)) ||
        !matches(AE_STANDARD_CHECK, s_ae_standard_check, ARRAY_COUNT(s_ae_standard_check)))
        return -3;
    for (size_t i = 0u; i < ARRAY_COUNT(s_limits); ++i) {
        const LimitPatch *patch = &s_limits[i];
        if ((patch->address & (patch->size - 1u)) != 0u ||
            s5_addr_is_protected(patch->address, 4u) || read_limit_site(patch) != patch->stock)
            return -3;
    }

    S5HookId hook_id;
    if (hook->hook_inline(UI_SHUTTER_MIRROR, update_shutter_mirror, &hook_id, &s_next_mirror) != S5_HOOK_OK)
        return -5;
    s_sys = sys;
    for (size_t i = 0u; i < ARRAY_COUNT(s_limits); ++i) {
        const LimitPatch *patch = &s_limits[i];
        if (!idle_outside_highres() || read_limit_site(patch) != patch->stock ||
            !replace_limit_site(patch, patch->stock, patch->extended)) {
            restore_limits();
            return -6;
        }
        ++s_applied;
    }
    if (!idle_outside_highres()) {
        restore_limits();
        return -6;
    }
    return 0;
}

static void hrexp_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason)
{
    (void)ctx;
    (void)reason;
    restore_limits();
}

static const S5PluginDesc s_hrexp_desc = {
    .magic       = S5_PLUGIN_DESC_MAGIC,
    .abi_major   = S5_PLUGIN_ABI_MAJOR,
    .name        = "hrexp",
    .on_register = hrexp_on_register,
    .on_deinit   = hrexp_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void)
{
    return &s_hrexp_desc;
}
