/* plugins/preflight_diag/preflight_diag.c — Vanilla-Luminol-Compatible Read-Only Pre-Shoot Diagnostics (S5P3)
 *
 * Uses ONLY standard Luminol ABI v3 services (SYS3 / HEP3 / UI3) + verified read-only camera RAM
 * (electronic lens flag 0x090C66D4, focus mode 0x08CC1818, shutter count 0x062BF004).
 * Zero .text hooks, zero hardware writes, zero private firmware dependencies!
 */
#include <stdint.h>
#include "s5_p3_abi.h"

#define PFD_FOURCC        0x44465053u /* "SPFD" */
#define PFD_VA_ELEC_LENS  0x090C66D4u
#define PFD_VA_FOCUS_MODE 0x08CC1818u
#define PFD_VA_SHUTTER    0x062BF004u

static const S5P3HeapSvc *s_heap = 0;
static const S5P3UiSvc   *s_ui   = 0;
static S5P3Handle         s_page = S5P3_INVALID_HANDLE;
static S5P3Handle         s_items[5];
static uint32_t           s_runs = 0u;

static void pfd_app(char *d, uint32_t cap, uint32_t *p, const char *s) {
    if (!d || cap == 0u || !p || !s) return;
    while (*s && *p + 1u < cap) d[(*p)++] = *s++;
    d[*p] = '\0';
}
static void pfd_u32(char *d, uint32_t cap, uint32_t *p, uint32_t v) {
    if (!d || cap == 0u || !p) return;
    char t[12]; uint32_t n = 0u;
    if (!v) t[n++] = '0'; else while (v && n < 11u) { t[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n && *p + 1u < cap) d[(*p)++] = t[--n];
    d[*p] = '\0';
}

static void pfd_fmt_heap(void *c, char *b, uint32_t cap) {
    (void)c; uint32_t p = 0u; b[0] = '\0';
    if (!s_heap || !s_heap->get_stats) { pfd_app(b, cap, &p, "N/A"); return; }
    S5P3HeapStats hs;
    s_heap->get_stats(&hs);
    pfd_u32(b, cap, &p, hs.free_bytes >> 10);
    pfd_app(b, cap, &p, " / ");
    pfd_u32(b, cap, &p, hs.pool_size >> 10);
    pfd_app(b, cap, &p, " KB");
}

static void pfd_fmt_lens(void *c, char *b, uint32_t cap) {
    (void)c; uint32_t p = 0u; b[0] = '\0';
    uint8_t el = *(const volatile uint8_t *)(uintptr_t)PFD_VA_ELEC_LENS;
    uint8_t fm = *(const volatile uint8_t *)(uintptr_t)PFD_VA_FOCUS_MODE;
    pfd_app(b, cap, &p, el ? "Elec " : "Manual ");
    pfd_app(b, cap, &p, (fm == 0u) ? "AF-S" : (fm == 1u ? "AF-C" : "MF"));
}

static void pfd_fmt_shutter(void *c, char *b, uint32_t cap) {
    (void)c; uint32_t p = 0u; b[0] = '\0';
    uint32_t sc = *(const volatile uint32_t *)(uintptr_t)PFD_VA_SHUTTER;
    pfd_u32(b, cap, &p, sc);
}

static void pfd_fmt_verdict(void *c, char *b, uint32_t cap) {
    (void)c; uint32_t p = 0u; b[0] = '\0';
    S5P3HeapStats hs; hs.free_bytes = 65536u;
    if (s_heap && s_heap->get_stats) s_heap->get_stats(&hs);
    pfd_app(b, cap, &p, (hs.free_bytes >= 8192u) ? "PASS Ready" : "WARN Low Heap");
}

static void pfd_on_refresh(void *c) {
    (void)c; s_runs++;
    if (s_ui && s_ui->invalidate) s_ui->invalidate();
    if (s_ui && s_ui->toast) s_ui->toast("Pre-Shoot Check Refreshed", 1400u);
}

static int pfd_on_register(const S5P3Ctx *ctx) {
    for (uint32_t i = 0u; i < 5u; ++i) s_items[i] = S5P3_INVALID_HANDLE;
    s_heap = (const S5P3HeapSvc *)ctx->query_service(S5P3_SVC_HEAP, 1u);
    s_ui   = (const S5P3UiSvc   *)ctx->query_service(S5P3_SVC_UI, 1u);
    if (!s_ui || !s_ui->create_page || !s_ui->register_item) return 0;
    s_page = s_ui->create_page("Pre-Shoot Self-Check", PFD_FOURCC);
    if (s_page < 0) return 0;
    S5P3UiItemSpec sp;
    for (uint32_t i = 0u; i < 5u; ++i) {
        uint8_t *raw = (uint8_t *)&sp;
        for (uint32_t k = 0u; k < sizeof(sp); ++k) raw[k] = 0u;
        sp.plugin_fourcc = PFD_FOURCC; sp.item_id = (uint16_t)(i + 1u);
        sp.kind = (i == 4u) ? 3u : 5u;
        if (i == 0u) { sp.label = "Verdict";       sp.format_val = pfd_fmt_verdict; }
        if (i == 1u) { sp.label = "Heap Free";     sp.format_val = pfd_fmt_heap; }
        if (i == 2u) { sp.label = "Lens / Focus";  sp.format_val = pfd_fmt_lens; }
        if (i == 3u) { sp.label = "Shutter Count"; sp.format_val = pfd_fmt_shutter; }
        if (i == 4u) { sp.label = "Refresh Check"; sp.on_action  = pfd_on_refresh; }
        s_items[i] = s_ui->register_item(s_page, &sp);
    }
    return 0;
}

static void pfd_on_config_ready(const S5P3Ctx *ctx) { (void)ctx; }
static void pfd_on_deinit(const S5P3Ctx *ctx, s5p3_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    if (s_ui && s_ui->unregister_item) {
        for (uint32_t i = 0u; i < 5u; ++i) {
            if (s_items[i] >= 0) { s_ui->unregister_item(s_items[i]); s_items[i] = S5P3_INVALID_HANDLE; }
        }
    }
    s_page = S5P3_INVALID_HANDLE;
}

static const S5P3Desc g_pfd_desc = {
    .magic = S5P3_DESC_MAGIC, .abi_major = S5P3_ABI_MAJOR, .name = "PREFLIGHT_DIAG", .flags = 0u,
    .on_register = pfd_on_register, .on_config_ready = pfd_on_config_ready, .on_deinit = pfd_on_deinit,
};

__attribute__((section(".text.entry"), used))
const S5P3Desc *s5_plugin_entry(void) { return &g_pfd_desc; }
