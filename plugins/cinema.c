/* Cinema Mode (True-Zero V-Log Sharpening & Noise Reduction): cinema.s5p (ABI v3)
 * Strict FAT32 8.3 Filename: cinema.s5p
 *
 * Ported from rileydeacon/s5-unlocker and the Lucas-Qh-Lai/lumix-s5-all-in-one
 * fork's mod/mod_cinema.c, which disassembly-verified these 12 halfwords on
 * stock Lumix DC-S5 (MC801 V2.90) 03_program.bin:
 *   - 11 halfwords zero V-Log's in-camera YC sharpening and 2D/RAW noise
 *     reduction at the firmware's own lowest NR slider step.
 *   - 1 halfword (0x06514FBC) atomically bypasses the hardware 3D temporal
 *     noise reduction block (yctdnr) that runs even at NR = 0.
 * None of these addresses fall inside any Luminol redline range (they are
 * deep inside V-Log-specific ISP code, untouched by the Stage-1/2 loader or
 * any other plugin here) -- verified by inspection, not re-disassembled from
 * scratch in this repo.
 *
 * Pure volatile RAM: toggling this plugin off restores the exact original
 * stock bytes it read at enable time. Pulling the SD card or power-cycling
 * without saving also returns the camera to 100% stock (the patch is never
 * written to NAND).
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_CINE 0x454E4943u /* "CINE" */

typedef struct {
    uint32_t va;
    uint16_t stock;
    uint16_t patch;
} CinePatch;

/* Disassembly-verified addresses, MC801 V2.90 03_program.bin (unchanged from
 * the s5-unlocker / all-in-one lineage -- see header comment above). */
static const CinePatch k_cine_patches[12] = {
    { 0x06514FBCu, 0xD006u, 0xE006u }, /* yctdnr_hw_bypass (3D temporal NR) */
    { 0x0652DA84u, 0x201Du, 0x200Bu }, /* vlog_main_yc_sharp */
    { 0x067CD284u, 0x201Eu, 0x200Bu }, /* vlog_sec_edge_sharp */
    { 0x065256B4u, 0x4879u, 0x2301u }, /* vlog_nr_55c6_0 */
    { 0x065256B6u, 0xF24Du, 0xE7F9u }, /* vlog_nr_55c6_1 */
    { 0x065256B8u, 0x433Cu, 0xBF00u }, /* vlog_nr_55c6_2 */
    { 0x067C936Au, 0x488Bu, 0x2001u }, /* vlog_nr_9332_0 */
    { 0x067C936Cu, 0xF64Du, 0xE0B5u }, /* vlog_nr_9332_1 */
    { 0x067C936Eu, 0x734Eu, 0xBF00u }, /* vlog_nr_9332_2 */
    { 0x06524AA8u, 0x4891u, 0x2001u }, /* vlog_nr_4572_0 */
    { 0x06524AAAu, 0xF64Eu, 0xE006u }, /* vlog_nr_4572_1 */
    { 0x06524AACu, 0x61F4u, 0xBF00u }, /* vlog_nr_4572_2 */
};
#define CINE_PATCH_COUNT (sizeof(k_cine_patches) / sizeof(k_cine_patches[0]))

static const S5SysSvc *s_sys  = 0;
static const S5UiSvc   *s_ui  = 0;
static int32_t          s_enabled = 0;

static int cine_write_verified(uint32_t va, uint16_t val) {
    volatile uint16_t *p = (volatile uint16_t *)(uintptr_t)va;
    *p = val;
    s5_dmb_sy();
    if (s_sys && s_sys->dcache_clean_inv)
        s_sys->dcache_clean_inv(va & ~3u, 8u);
    if (s_sys && s_sys->icache_sync_smp)
        s_sys->icache_sync_smp(va & ~3u, 8u);
    return (*p == val) ? 1 : 0;
}

/* Every address must currently read as either the known stock value or the
 * known patched value -- anything else means a different plugin, a
 * different firmware revision, or NAND corruption, and we must not touch it. */
static int cine_addresses_sane(void) {
    for (uint32_t i = 0u; i < CINE_PATCH_COUNT; ++i) {
        uint16_t cur = s5_mmio_rd16(k_cine_patches[i].va);
        if (cur != k_cine_patches[i].stock && cur != k_cine_patches[i].patch)
            return 0;
    }
    return 1;
}

static int cine_apply(int enable) {
    if (!cine_addresses_sane())
        return 0;
    for (uint32_t i = 0u; i < CINE_PATCH_COUNT; ++i) {
        uint16_t want = enable ? k_cine_patches[i].patch : k_cine_patches[i].stock;
        if (s5_mmio_rd16(k_cine_patches[i].va) == want)
            continue;
        if (!cine_write_verified(k_cine_patches[i].va, want))
            return 0;
    }
    return 1;
}

static void cine_restore_stock(void) {
    for (uint32_t i = 0u; i < CINE_PATCH_COUNT; ++i) {
        if (s5_mmio_rd16(k_cine_patches[i].va) != k_cine_patches[i].stock)
            (void)cine_write_verified(k_cine_patches[i].va, k_cine_patches[i].stock);
    }
}

static int32_t cine_get_i32(void *ctx) {
    (void)ctx;
    return s_enabled;
}

static void cine_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    int want = v ? 1 : 0;
    if (want == s_enabled)
        return;
    if (cine_apply(want)) {
        s_enabled = want;
    } else if (s_sys && s_sys->log_str) {
        s_sys->log_str("[cinema] WARN: address sanity check failed, left unchanged\n");
    }
    if (s_ui && s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static const char *const CINE_LABELS[2] = { "Off", "On (zero sharpen/NR)" };

static int cine_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_ui  = (const S5UiSvc  *)ctx->query_service(S5_SVC_UI,  1u);
    if (!s_sys || !s_ui)
        return -1;
    s_enabled = 0;

    S5UiHandle l1 = s_ui->add_l1_tab("Cinema Mode", FOURCC_CINE);
    if (l1 < 0)
        return -10;

    static const S5UiItemSpec items[1] = {
        {
            .plugin_fourcc = FOURCC_CINE, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Cinema Mode (zero NR/sharpen)",
            .enum_labels = CINE_LABELS, .enum_count = 2u,
            .ctx = 0, .get_val = cine_get_i32, .set_val = cine_set_enabled,
        },
    };
    if (s_ui->register_item(l1, &items[0]) < 0)
        return -11;

    s_sys->trace_push('C');
    s_sys->log_str("[cinema] Cinema Mode ready (12-halfword V-Log NR/sharpen bypass)\n");
    return 0;
}

static void cine_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    cine_restore_stock();
    s_enabled = 0;
}

static const S5PluginDesc g_cine_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "cinema",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = cine_on_register,
    .on_config_ready = 0,
    .on_deinit       = cine_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_cine_desc;
}
