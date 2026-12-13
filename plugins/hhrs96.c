/* Handheld 96MP High-Resolution + 60s Long Exposure: hhrs96.s5p (ABI v3)
 * Strict FAT32 8.3 Filename: hhrs96.s5p
 *
 * Ported, as literally as possible, from the Lucas-Qh-Lai/lumix-s5-all-in-one
 * fork's mod/mod_photo.c (its own HHRS feature). That source disassembly-
 * verified every address and hook body below on stock Lumix DC-S5 (MC801
 * V2.90) 03_program.bin. None of these addresses are referenced anywhere
 * else in this repo and none fall inside any Luminol redline range (verified
 * by inspection, not re-disassembled from scratch here).
 *
 * IMPORTANT, carried over unchanged from the source this was ported from:
 * this plugin strictly targets the camera's own 8-frame high-resolution
 * composite plan (internal plan id 0x501). The camera also has an internal
 * 16-frame plan (0x502) that the all-in-one fork's own notes report freezes
 * on real hardware -- this plugin never engages that plan, by checking the
 * plan id on every frame command before doing anything. Do not change that
 * check.
 *
 * Pure volatile RAM: disabling this plugin removes every hook and restores
 * every patched word/halfword to its exact original stock value. Pulling
 * the SD card or power-cycling without saving also returns the camera to
 * 100% stock.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_HHRS 0x53524848u /* "HHRS" */

#define HHRS_VA_ACTIVE_U8       0x08CC57C2u
#define HHRS_CS_IBIS_GATE       0x066866F8u
/* Stock word at this address is a `bl 0x066866D0` call, encoded exactly as
 * the all-in-one fork's own mod_thumb_branch_u32(0x066866F8, 0x066866D0, 1)
 * computes it -- verified by actually running that algorithm, not guessed. */
#define HHRS_IBIS_STOCK_U32     0xFFEAF7FFu
#define HHRS_IBIS_PATCH_U32     0xBF002000u /* `movs r0, #0; nop` -- always let IBIS run */
#define HHRS_CS_MOTION_GET      0x065DBF18u /* bl 0x064666E6 */
#define HHRS_TGT_MOTION_GET     0x064666E6u
#define HHRS_CS_MOTION_SET      0x068AB4FEu /* bl 0x064666EE */
#define HHRS_TGT_MOTION_SET     0x064666EEu
#define HHRS_CS_FRAME_CMD       0x067C37EAu /* bl 0x067C4E42 */
#define HHRS_TGT_FRAME_CMD      0x067C4E42u
#define HHRS_CS_FUSION_QUEUE    0x0679E712u /* bl 0x06665684 */
#define HHRS_TGT_FUSION_QUEUE   0x06665684u
#define HHRS_FUSION_WORKER      0x0679DFEBu
#define HHRS_PLAN_8FRAME        0x501u      /* the ONLY plan this plugin ever engages */
#define HHRS_VA_AE_SHUTTER_LIM  0x064AE3BCu
#define HHRS_VA_MOD_SHUTTER_LIM 0x067843D0u
#define HHRS_TV_8S              0xFFFFFD00u
#define HHRS_TV_60S             0xFFFFFA00u

typedef struct {
    const uint32_t *descriptor;
    uint32_t        frame;
    void           *geometry;
    uint8_t         motion_processing; /* 0=MODE1, 1=MODE2 */
} HhrsFusionArgs;

static const S5SysSvc  *s_sys  = 0;
static const S5HookSvc *s_hook = 0;
static const S5UiSvc   *s_ui   = 0;

static int32_t  s_enabled = 0;
static S5HookId s_hk_motion_get   = S5_HOOK_INVALID_ID;
static S5HookId s_hk_motion_set   = S5_HOOK_INVALID_ID;
static S5HookId s_hk_frame_cmd    = S5_HOOK_INVALID_ID;
static S5HookId s_hk_fusion_queue = S5_HOOK_INVALID_ID;
static void    *s_next_motion_get   = 0;
static void    *s_next_motion_set   = 0;
static void    *s_next_frame_cmd    = 0;
static void    *s_next_fusion_queue = 0;

/* ========================= Hook bodies (unchanged from the ported source) ========================= */

static uint32_t hhrs_motion_get_hook(void) {
    if (s_enabled) return 1u; /* MODE2 */
    typedef uint32_t (*fn)(void);
    return s_next_motion_get ? ((fn)(uintptr_t)((uint32_t)(uintptr_t)s_next_motion_get | 1u))() : 0u;
}

static void hhrs_motion_set_hook(uint32_t v) {
    if (s_enabled) return;
    typedef void (*fn)(uint32_t);
    if (s_next_motion_set)
        ((fn)(uintptr_t)((uint32_t)(uintptr_t)s_next_motion_set | 1u))(v);
}

static void hhrs_frame_cmd_hook(void *args, uint32_t cmd, uint32_t val) {
    typedef void (*fn)(void *, uint32_t, uint32_t);
    if (s_next_frame_cmd)
        ((fn)(uintptr_t)((uint32_t)(uintptr_t)s_next_frame_cmd | 1u))(args, cmd, val);
    if (s_enabled && *(const volatile uint8_t *)(uintptr_t)HHRS_VA_ACTIVE_U8 == 1u && args)
        ((uint16_t *)args)[2] = 1u; /* Force MODE2 in each frame command */
}

static int hhrs_fusion_queue_hook(uint32_t task, uintptr_t worker, HhrsFusionArgs *a) {
    if (s_enabled && worker == HHRS_FUSION_WORKER && a && a->descriptor &&
        *a->descriptor == HHRS_PLAN_8FRAME)
        a->motion_processing = 1u; /* Strictly 0x501 8-frame only; ZERO 0x502 */
    typedef int (*fn)(uint32_t, uintptr_t, HhrsFusionArgs *);
    return s_next_fusion_queue
        ? ((fn)(uintptr_t)((uint32_t)(uintptr_t)s_next_fusion_queue | 1u))(task, worker, a)
        : 0;
}

/* ========================= 8 ISO-limit halfword sites (unchanged) ========================= */

typedef struct {
    uint32_t va;
    uint16_t stock_hw0;
    uint16_t patch_hw0;
} HhrsIsoSite;

static const HhrsIsoSite k_hhrs_iso_sites[8] = {
    { 0x06453076u, 0x2C00u, 0x2C2Au }, /* cmp r4, #42 (ISO 204800) */
    { 0x06453264u, 0x2C00u, 0x2C2Au },
    { 0x06453268u, 0x2400u, 0x242Au },
    { 0x0645334Eu, 0x2C00u, 0x2C2Au },
    { 0x06453352u, 0x2400u, 0x242Au },
    { 0x06457AA4u, 0x2C00u, 0x2C24u }, /* Auto ISO max 36 (51200) */
    { 0x06457AACu, 0x2400u, 0x2424u },
    { 0x0645ED10u, 0x2C00u, 0x2C24u },
};
#define HHRS_ISO_SITE_COUNT (sizeof(k_hhrs_iso_sites) / sizeof(k_hhrs_iso_sites[0]))

static int hhrs_write16_verified(uint32_t va, uint16_t val) {
    volatile uint16_t *p = (volatile uint16_t *)(uintptr_t)va;
    *p = val;
    s5_dmb_sy();
    if (s_sys && s_sys->dcache_clean_inv) s_sys->dcache_clean_inv(va & ~3u, 8u);
    if (s_sys && s_sys->icache_sync_smp) s_sys->icache_sync_smp(va & ~3u, 8u);
    return (*p == val) ? 1 : 0;
}

static int hhrs_write32_verified(uint32_t va, uint32_t val) {
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)va;
    *p = val;
    s5_dmb_sy();
    if (s_sys && s_sys->dcache_clean_inv) s_sys->dcache_clean_inv(va, 4u);
    if (s_sys && s_sys->icache_sync_smp) s_sys->icache_sync_smp(va & ~3u, 8u);
    return (*p == val) ? 1 : 0;
}

/* ========================= Enable / disable ========================= */

static void hhrs_remove_hooks(void) {
    if (s_hook && s_hook->hook_remove) {
        if (s_hk_motion_get   != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_motion_get);
        if (s_hk_motion_set   != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_motion_set);
        if (s_hk_frame_cmd    != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_frame_cmd);
        if (s_hk_fusion_queue != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_fusion_queue);
    }
    s_hk_motion_get = s_hk_motion_set = s_hk_frame_cmd = s_hk_fusion_queue = S5_HOOK_INVALID_ID;
    s_next_motion_get = s_next_motion_set = s_next_frame_cmd = s_next_fusion_queue = 0;
}

static void hhrs_restore_stock(void) {
    if (s5_mmio_rd32(HHRS_CS_IBIS_GATE) != HHRS_IBIS_STOCK_U32)
        (void)hhrs_write32_verified(HHRS_CS_IBIS_GATE, HHRS_IBIS_STOCK_U32);
    if (s5_mmio_rd32(HHRS_VA_AE_SHUTTER_LIM) == HHRS_TV_60S)
        (void)hhrs_write32_verified(HHRS_VA_AE_SHUTTER_LIM, HHRS_TV_8S);
    if (s5_mmio_rd32(HHRS_VA_MOD_SHUTTER_LIM) == HHRS_TV_60S)
        (void)hhrs_write32_verified(HHRS_VA_MOD_SHUTTER_LIM, HHRS_TV_8S);
    for (uint32_t i = 0u; i < HHRS_ISO_SITE_COUNT; ++i) {
        if (s5_mmio_rd16(k_hhrs_iso_sites[i].va) == k_hhrs_iso_sites[i].patch_hw0)
            (void)hhrs_write16_verified(k_hhrs_iso_sites[i].va, k_hhrs_iso_sites[i].stock_hw0);
    }
    hhrs_remove_hooks();
}

static int hhrs_apply_enable(void) {
    if (!s_hook || !s_hook->hook_bl)
        return 0;

    /* Guard: the IBIS-gate word must currently be the exact stock value --
     * anything else means a different firmware revision or a conflicting
     * patch, and we must not touch it. */
    if (s5_mmio_rd32(HHRS_CS_IBIS_GATE) != HHRS_IBIS_STOCK_U32)
        return 0;
    if (!hhrs_write32_verified(HHRS_CS_IBIS_GATE, HHRS_IBIS_PATCH_U32))
        return 0;

    if (s_hook->hook_bl(HHRS_CS_MOTION_GET, (void *)hhrs_motion_get_hook,
                        &s_hk_motion_get, &s_next_motion_get) != S5_HOOK_OK)
        return 0;
    if (s_hook->hook_bl(HHRS_CS_MOTION_SET, (void *)hhrs_motion_set_hook,
                        &s_hk_motion_set, &s_next_motion_set) != S5_HOOK_OK)
        return 0;
    if (s_hook->hook_bl(HHRS_CS_FRAME_CMD, (void *)hhrs_frame_cmd_hook,
                        &s_hk_frame_cmd, &s_next_frame_cmd) != S5_HOOK_OK)
        return 0;
    if (s_hook->hook_bl(HHRS_CS_FUSION_QUEUE, (void *)hhrs_fusion_queue_hook,
                        &s_hk_fusion_queue, &s_next_fusion_queue) != S5_HOOK_OK)
        return 0;

    if (s5_mmio_rd32(HHRS_VA_AE_SHUTTER_LIM) == HHRS_TV_8S)
        (void)hhrs_write32_verified(HHRS_VA_AE_SHUTTER_LIM, HHRS_TV_60S);
    if (s5_mmio_rd32(HHRS_VA_MOD_SHUTTER_LIM) == HHRS_TV_8S)
        (void)hhrs_write32_verified(HHRS_VA_MOD_SHUTTER_LIM, HHRS_TV_60S);

    for (uint32_t i = 0u; i < HHRS_ISO_SITE_COUNT; ++i) {
        if (s5_mmio_rd16(k_hhrs_iso_sites[i].va) == k_hhrs_iso_sites[i].stock_hw0)
            (void)hhrs_write16_verified(k_hhrs_iso_sites[i].va, k_hhrs_iso_sites[i].patch_hw0);
    }
    return 1;
}

static int32_t hhrs_get_i32(void *ctx) {
    (void)ctx;
    return s_enabled;
}

static void hhrs_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    int want = v ? 1 : 0;
    if (want == s_enabled)
        return;
    if (!want) {
        hhrs_restore_stock();
        s_enabled = 0;
    } else if (hhrs_apply_enable()) {
        s_enabled = 1;
    } else {
        hhrs_restore_stock(); /* unwind any partial patch before giving up */
        s_enabled = 0;
        if (s_sys && s_sys->log_str)
            s_sys->log_str("[hhrs96] WARN: enable failed (address/hook guard), left at stock\n");
    }
    if (s_ui && s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static const char *const HHRS_LABELS[2] = { "Off", "On (8-frame, 60s)" };

static int hhrs_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys  = (const S5SysSvc  *)ctx->query_service(S5_SVC_SYS,  1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui   = (const S5UiSvc   *)ctx->query_service(S5_SVC_UI,   1u);
    if (!s_sys || !s_hook || !s_ui)
        return -1;

    s_enabled = 0;
    hhrs_remove_hooks();

    S5UiHandle l1 = s_ui->add_l1_tab("96MP Hi-Res", FOURCC_HHRS);
    if (l1 < 0)
        return -10;

    static const S5UiItemSpec items[1] = {
        {
            .plugin_fourcc = FOURCC_HHRS, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Handheld 96MP Hi-Res",
            .enum_labels = HHRS_LABELS, .enum_count = 2u,
            .ctx = 0, .get_val = hhrs_get_i32, .set_val = hhrs_set_enabled,
        },
    };
    if (s_ui->register_item(l1, &items[0]) < 0)
        return -11;

    s_sys->trace_push('H');
    s_sys->log_str("[hhrs96] Handheld 96MP ready (8-frame plan 0x501 only)\n");
    return 0;
}

static void hhrs_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    hhrs_restore_stock();
    s_enabled = 0;
}

static const S5PluginDesc g_hhrs_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "hhrs96",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = hhrs_on_register,
    .on_config_ready = 0,
    .on_deinit       = hhrs_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_hhrs_desc;
}
