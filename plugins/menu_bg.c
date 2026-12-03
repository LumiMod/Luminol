/* S5_ALLOW_NEON */
/* Official Panasonic Menu Wallpaper Plugin: menu_bg.s5p (strict FAT32 8.3)
 *
 * Blends wallpaper into Panasonic dark menus and previews it in Luminol
 * using Core's managed DRAM heap (api->heap_alloc / api->heap_free: 16 MiB Bank-0
 * official DRAM slab on real HW, automatic 4.92 MiB 07_postboot3 cave fallback):
 *   - Lazy allocation: 0 B consumed when disabled; 1,228,800 B (1.17 MiB) allocated
 *     on demand when enabled and freed immediately when switched off or hot-unloaded
 *
 * High-Speed Graphics Pipeline (Zero-Stutter Menu Switching):
 *   - Native 1:1 960x640 top-down RGB565 wallpaper (1,228,800 B = 1.17 MiB, 128B aligned)
 *   - Cached Low-VA framebuffer access (0x0DA0A800 / 0x0DD0A800) instead of uncached
 *     0x8DA0A800 single-word stalls, streamed in 4-row L1-resident strips (15 KiB << 32 KiB L1):
 *       DCIMVAC (invalidate stale lines) -> NEON 8-pixel SIMD -> conditional DCCMVAC (clean only dirty rows!)
 *   - ARMv7-A NEON 8-pixel branchless Smart Text-Protection kernel (zero divisions, zero dly_tsk sleeps)
 *   - Preserves bright text, blue icons and amber highlights; skips transparent LiveView
 *   - Built-in real-time 1 ms SYSTIM (0x08AB6394) frame-time profiler shown live in UI
 */
#include <stddef.h>
#include <arm_neon.h>
#include "s5_plugin_abi.h"

#define FOURCC_MNBG            0x47424E4Du /* "MNBG" */
#define S5_BG_FILE_MAGIC       0x47423553u /* "S5BG" */
#define S5_BG_FMT_RGB565       2u

#define BG_W                   960u
#define BG_H                   640u
#define BG_PIXELS              (BG_W * BG_H)             /* 614,400 px */
#define BG_BYTES               (BG_PIXELS * 2u)          /* 1,228,800 B = 1.17 MiB */
#define DMP_FB_STRIDE          1024u
#define DMP_FB0_PA             0x0DA0A800u
#define DMP_FB1_PA             0x0DD0A800u
#define VA_DISP_ACTIVE_IDX     0x0B14BFC0u /* 0=Rear LCD (960x640), 1=LVF/EVF (1024x768) */
#define VA_LCD_PAGE            0x0B352DE8u
#define VA_RTOS_SYSTIM_MS      0x08AB6394u

/* Verified MC801 V2.9 addresses (outside all 47 protected redlines) */
#define VA_PB1_PAGE_COMPOSE_0  0x072895F8u /* BL 0x072890D8 in 05_postboot1.bin */
#define VA_PB1_PAGE_COMPOSE_1  0x0728962Eu /* BL 0x072890D8 in 05_postboot1.bin */
#define VA_EGL_SWAP            0x064C3CDAu /* eglSwapBuffers(dpy, surf) — chained AFTER Core UI */
#define VA_VG_FINISH           0x065D92CAu /* vgFinish() — drain DMP jobs before CPU blend */
#define VA_FS_PARSE_PATH       0x06426DA6u
#define VA_FS_OPEN             0x067DC0D4u
#define VA_FS_READ             0x06432F00u
#define VA_FS_CLOSE            0x067DA160u
#define FS_MODE_READ           0x0001u

#define BG_IO_CHUNK_BYTES      4096u
#define BG_MODE_COUNT          10u /* 0=Off, 1=Built-in, 2..9 = 01.S5B..08.S5B */

typedef void     (*page_compose_fn)(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3);
typedef uint32_t (*egl_swap_fn)(uint32_t dpy, uint32_t surf);
typedef void     (*vg_finish_fn)(void);
typedef uint32_t (*fs_parse_fn)(const char *path, uint32_t *out_drv, const char **out_rel, uint16_t *out_flag);
typedef uint32_t (*fs_open_fn)(uint32_t drv, uint32_t *out_fd, const char *rel, uint32_t mode);
typedef uint32_t (*fs_read_fn)(uint32_t fd, void *buf, uint32_t flags, uint32_t len, uint32_t z, uint32_t *out_stat);
typedef uint32_t (*fs_close_fn)(uint32_t fd, uint32_t flags);

/* Compact relocatable state (~4.2 KiB .bss total — Zero-libc; 64B L1 D-Cache line aligned DMA) */
static const S5CoreApi *s_api = 0;
static uint8_t          s_io_buf[BG_IO_CHUNK_BYTES] __attribute__((aligned(64)));

static S5HookId         s_hk_comp0    = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_comp1    = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_egl_swap = S5_HOOK_INVALID_ID;
static page_compose_fn  s_next_comp0  = 0;
static page_compose_fn  s_next_comp1  = 0;
static egl_swap_fn      s_next_egl_swap = 0;

/* User-configurable settings (persisted in A:\S5_UD_A/B.BIN via S5_UI_FLAG_PERSIST) */
static int32_t          s_bg_mode     = 0;  /* 0=Off, 1=Built-in, 2..9=SD 01..08 */
static int32_t          s_opacity_pct = 25; /* 5..60% (step 5%, default 25% -> alpha=64) */
static uint8_t          s_bg_ready    = 0u;
static uint16_t        *s_bg_buf      = 0; /* 1.17 MiB RGB565 buffer from Core managed DRAM heap */

/* Live frame-time & hit telemetry (observable in UI + DevLink MEM_READ) */
static uint32_t         s_blend_hits      = 0u;
static uint32_t         s_last_blend_ms   = 0u;
static uint32_t         s_last_finish_ms  = 0u;
static uint32_t         s_last_dirty_rows = 0u;

static const char *const BG_MODE_LABELS[BG_MODE_COUNT] = {
    "OFF", "Built-in",
    "Wallpaper 01", "Wallpaper 02", "Wallpaper 03", "Wallpaper 04",
    "Wallpaper 05", "Wallpaper 06", "Wallpaper 07", "Wallpaper 08",
};

static inline int is_dark_page_marker(uint32_t v) {
    return (v >> 24) == 0xFFu && (v & 0x00FFFFFFu) == 0x010101u;
}

static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos + 1u < cap) dst[(*pos)++] = *s++;
    if (*pos < cap) dst[*pos] = '\0';
}

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos + 1u < cap) dst[(*pos)++] = '0';
        if (*pos < cap) dst[*pos] = '\0';
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = tmp[--n];
    if (*pos < cap) dst[*pos] = '\0';
}

static uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint16_t pack_rgb565(uint32_t r, uint32_t g, uint32_t b) {
    if (r > 255u) r = 255u;
    if (g > 255u) g = 255u;
    if (b > 255u) b = 255u;
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline void dcache_inv_row(uint32_t addr, uint32_t bytes) {
    uint32_t p = addr & ~63u;
    uint32_t end = (addr + bytes + 63u) & ~63u;
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" :: "r"(p) : "memory");
}

static inline void dcache_clean_row(uint32_t addr, uint32_t bytes) {
    uint32_t p = addr & ~63u;
    uint32_t end = (addr + bytes + 63u) & ~63u;
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
}

/* ============================================================================
 * Core-Managed DRAM Wallpaper Storage (960x640 RGB565 = 1.17 MiB, lazy alloc)
 * ============================================================================ */

static int bg_has_heap(void) {
    return (s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, heap_get_stats) + sizeof(s_api->heap_get_stats)) &&
            s_api->heap_alloc && s_api->heap_free && s_api->heap_get_stats) ? 1 : 0;
}

static int bg_ensure_buf(void) {
    if (s_bg_buf) return 1;
    if (!bg_has_heap()) return 0;
    s_bg_buf = (uint16_t *)s_api->heap_alloc(BG_BYTES, 128u);
    return (s_bg_buf != 0) ? 1 : 0;
}

static void bg_release_buf(void) {
    s_bg_ready = 0u;
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_bg_buf && bg_has_heap()) {
        s_api->heap_free(s_bg_buf);
        s_bg_buf = 0;
    }
}

static int bg_render_builtin(void) {
    if (!bg_ensure_buf()) {
        s_bg_ready = 0u;
        return -11;
    }
    uint16_t *dst = s_bg_buf;
    uint32_t idx = 0u;
    for (uint32_t y = 0u; y < BG_H; ++y) {
        uint32_t gy = (y * 255u) / (BG_H - 1u);
        for (uint32_t x = 0u; x < BG_W; ++x) {
            uint32_t gx = (x * 255u) / (BG_W - 1u);
            uint32_t warm = (gx * 3u + gy * 2u) / 5u;
            uint32_t cool = ((255u - gx) * 2u + (255u - gy) * 3u) / 5u;
            uint32_t grid = (((x & 31u) == 0u) || ((y & 31u) == 0u)) ? 14u : 0u;
            uint32_t r = 18u + (warm * 175u) / 255u + grid;
            uint32_t g = 22u + (warm * 112u) / 255u + (cool * 40u) / 255u + grid;
            uint32_t b = 36u + (cool * 155u) / 255u + grid;
            dst[idx++] = pack_rgb565(r, g, b);
        }
    }
    if (s_api) s_api->dcache_clean((uint32_t)(uintptr_t)dst, BG_BYTES);
    s_bg_ready = 1u;
    return 0;
}

static int bg_load_sd_slot(uint32_t slot_1_to_8) {
    fs_parse_fn f_parse = (fs_parse_fn)(uintptr_t)(VA_FS_PARSE_PATH | 1u);
    fs_open_fn  f_open  = (fs_open_fn)(uintptr_t)(VA_FS_OPEN | 1u);
    fs_read_fn  f_read  = (fs_read_fn)(uintptr_t)(VA_FS_READ | 1u);
    fs_close_fn f_close = (fs_close_fn)(uintptr_t)(VA_FS_CLOSE | 1u);

    char path[20];
    uint32_t drv = 0u, fd = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    int opened = 0;

    for (uint32_t d = 0u; d < 2u; ++d) {
        path[0]  = (d == 0u) ? 'A' : 'B';
        path[1]  = ':'; path[2]  = '\\'; path[3]  = 'B';
        path[4]  = 'G'; path[5]  = '\\';
        path[6]  = '0';
        path[7]  = (char)('0' + slot_1_to_8);
        path[8]  = '.'; path[9]  = 'S';  path[10] = '5';
        path[11] = 'B'; path[12] = '\0';
        if (f_parse(path, &drv, &rel, &flag) == 0u &&
            f_open(drv, &fd, rel, FS_MODE_READ) == 0u) {
            opened = 1;
            break;
        }
    }
    if (!opened) return -10;

    if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_buf, BG_IO_CHUNK_BYTES);
    uint32_t stat[2] = { 0u, 0u };
    if (f_read(fd, s_io_buf, 0u, BG_IO_CHUNK_BYTES, 0u, stat) != 0u || stat[1] < 16u) {
        f_close(fd, 0u);
        return -2;
    }
    if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_buf, stat[1]);

    uint32_t magic = rd_u32le(s_io_buf + 0u);
    uint16_t w     = rd_u16le(s_io_buf + 4u);
    uint16_t h     = rd_u16le(s_io_buf + 6u);
    uint32_t fmt   = rd_u32le(s_io_buf + 8u);
    if (magic != S5_BG_FILE_MAGIC || fmt != S5_BG_FMT_RGB565 || w != BG_W || h != BG_H) {
        f_close(fd, 0u);
        return -3;
    }

    if (!bg_ensure_buf()) {
        f_close(fd, 0u);
        s_bg_ready = 0u;
        return -11;
    }

    uint8_t *dst = (uint8_t *)s_bg_buf;
    uint32_t first_px = stat[1] - 16u;
    if (first_px > BG_BYTES) first_px = BG_BYTES;
    for (uint32_t i = 0u; i < first_px; ++i)
        dst[i] = s_io_buf[16u + i];
    uint32_t copied = first_px;

    while (copied < BG_BYTES) {
        uint32_t rem = BG_BYTES - copied;
        uint32_t want = (rem > BG_IO_CHUNK_BYTES) ? BG_IO_CHUNK_BYTES : rem;
        if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_buf, want);
        stat[0] = 0u; stat[1] = 0u;
        if (f_read(fd, s_io_buf, 0u, want, 0u, stat) != 0u || stat[1] == 0u)
            break;
        if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_buf, stat[1]);
        uint32_t take = (stat[1] > rem) ? rem : stat[1];
        for (uint32_t i = 0u; i < take; ++i)
            dst[copied + i] = s_io_buf[i];
        copied += take;
    }
    f_close(fd, 0u);

    if (copied < BG_BYTES) return -5;

    if (s_api) s_api->dcache_clean((uint32_t)(uintptr_t)dst, BG_BYTES);
    s_bg_ready = 1u;
    return 0;
}

/* ============================================================================
 * Fast Official Dark-Menu Detection & ARMv7 NEON Cached Smart-Blend Kernel
 * ============================================================================ */

static int is_fullscreen_opaque_menu(const volatile uint32_t *fb_nc) {
    /* ALL 4 extreme corners (4,4), (955,4), (4,635), (955,635) MUST have alpha >= 0xF0
     * (matches both fresh DMP 0xFF and menu_bg-tagged 0xFE, rejects transparent LiveView/HUD!). */
    uint32_t c0 = fb_nc[4u   * DMP_FB_STRIDE + 4u];
    uint32_t c1 = fb_nc[4u   * DMP_FB_STRIDE + 955u];
    uint32_t c2 = fb_nc[635u * DMP_FB_STRIDE + 4u];
    uint32_t c3 = fb_nc[635u * DMP_FB_STRIDE + 955u];
    return (((c0 & c1 & c2 & c3) & 0xF0u) == 0xF0u) ? 1 : 0;
}

/* Blend one 960-pixel row in cached RAM using ARMv7 NEON (8 pixels/iter, 120 iters).
 * Per-pixel alpha=0xFE sentinel eliminates heuristic probes & fill_only branching:
 *   - da == 0xFF : freshly rendered opaque DMP pixel -> apply full smooth smart-blend, tag 0xFE
 *   - da == 0xFE : already blended on a prior frame -> skip 100% (0 double-tint even on dark wallpapers!)
 *   - da <  0xFE : transparent LiveView pixel -> skip 100%
 * Returns 1 if any pixel in the row was modified (caller skips DCCMVAC on clean rows). */
__attribute__((optimize("O3")))
static uint32_t blend_row_neon(uint32_t *drow, const uint16_t *srow,
                               uint8_t alpha, uint16_t slope_q7) {
    const uint8x8_t v_ff    = vdup_n_u8(0xFFu);
    const uint8x8_t v_fe    = vdup_n_u8(0xFEu);
    const uint8x8_t v_96    = vdup_n_u8(96u);
    const uint8x8_t v_28    = vdup_n_u8(28u);
    const uint8x8_t v_alpha = vdup_n_u8(alpha);
    const uint16x8_t v_slope = vdupq_n_u16(slope_q7);
    const uint8x8_t v_f8    = vdup_n_u8(0xF8u);
    const uint8x8_t v_3f    = vdup_n_u8(0x3Fu);
    const uint8x8_t v_1f    = vdup_n_u8(0x1Fu);
    const uint16x8_t v_256  = vdupq_n_u16(256u);

    uint32_t dirty = 0u;

    for (uint32_t x = 0u; x < BG_W; x += 8u) {
        __builtin_prefetch(drow + x + 32u, 1, 1);
        __builtin_prefetch(srow + x + 32u, 0, 1);

        uint8x8x4_t d = vld4_u8((const uint8_t *)(drow + x));
        uint8x8_t da = d.val[0];

        /* Fast exit when all 8 pixels are already tagged 0xFE or transparent */
        uint8x8_t m_fresh = vceq_u8(da, v_ff);
        if (vget_lane_u64(vreinterpret_u64_u8(m_fresh), 0) == 0ULL)
            continue;

        uint8x8_t db = d.val[1];
        uint8x8_t dg = d.val[2];
        uint8x8_t dr = d.val[3];
        uint8x8_t mx = vmax_u8(vmax_u8(dr, dg), db);

        /* Unified smooth smart text-protection (full & partial redraws alike):
         *   mx >= 96     -> 0 (crisp white/gray text, blue icons, amber highlight untouched)
         *   28 < mx < 96 -> smooth Q7 anti-aliased edge ramp
         *   mx <= 28     -> full alpha (0x000000 black, 0x111111 frosted zebra, any dark panel) */
        uint8x8_t mx_c  = vmax_u8(mx, v_28);
        uint8x8_t rem   = vqsub_u8(v_96, mx_c);
        uint8x8_t ramp  = vqshrn_n_u16(vmulq_u16(vmovl_u8(rem), v_slope), 7);
        uint8x8_t eff_a = vand_u8(vmin_u8(v_alpha, ramp), m_fresh);

        if (vget_lane_u64(vreinterpret_u64_u8(eff_a), 0) == 0ULL)
            continue;

        /* Unpack 8 RGB565 wallpaper pixels -> 8-bit sr, sg, sb */
        uint16x8_t p    = vld1q_u16(srow + x);
        uint8x8_t sr_hi = vand_u8(vshrn_n_u16(p, 8), v_f8);
        uint8x8_t sg6   = vand_u8(vshrn_n_u16(p, 5), v_3f);
        uint8x8_t sb5   = vand_u8(vmovn_u16(p), v_1f);
        uint8x8_t sr    = vorr_u8(sr_hi, vshr_n_u8(sr_hi, 5));
        uint8x8_t sg    = vorr_u8(vshl_n_u8(sg6, 2), vshr_n_u8(sg6, 4));
        uint8x8_t sb    = vorr_u8(vshl_n_u8(sb5, 3), vshr_n_u8(sb5, 2));

        /* Exact (dst * (256 - eff_a) + src * eff_a) >> 8; tag blended pixels alpha=0xFE */
        uint16x8_t a16   = vmovl_u8(eff_a);
        uint16x8_t inv16 = vsubq_u16(v_256, a16);
        uint8x8_t m_nz   = vtst_u8(eff_a, eff_a);

        uint8x8_t or_ = vshrn_n_u16(vmlaq_u16(vmull_u8(sr, eff_a), vmovl_u8(dr), inv16), 8);
        uint8x8_t og_ = vshrn_n_u16(vmlaq_u16(vmull_u8(sg, eff_a), vmovl_u8(dg), inv16), 8);
        uint8x8_t ob_ = vshrn_n_u16(vmlaq_u16(vmull_u8(sb, eff_a), vmovl_u8(db), inv16), 8);

        d.val[0] = vbsl_u8(m_nz, v_fe, da);
        d.val[1] = vbsl_u8(m_nz, ob_, db);
        d.val[2] = vbsl_u8(m_nz, og_, dg);
        d.val[3] = vbsl_u8(m_nz, or_, dr);
        vst4_u8((uint8_t *)(drow + x), d);
        dirty = 1u;
    }

    return dirty;
}

__attribute__((optimize("O3")))
static void blend_official_menu_fb(uint32_t fb_low_va) {
    uint32_t *fb_cached = (uint32_t *)(uintptr_t)fb_low_va;
    const uint16_t *bg  = s_bg_buf;
    if (!bg) return;

    int32_t pct = s_opacity_pct;
    if (pct < 5) pct = 5;
    if (pct > 60) pct = 60;
    uint8_t alpha    = (uint8_t)(((uint32_t)pct * 255u + 50u) / 100u);
    uint16_t slope_q7 = (uint16_t)(((uint32_t)alpha * 128u + 67u) / 68u);

    uint32_t dirty_rows = 0u;

    /* Stream in 4-row strips (4 x 3,840 B = 15 KiB << 32 KiB L1 D-cache):
     * keeps every pixel 100% hot in L1 across inv -> NEON blend -> conditional clean! */
    for (uint32_t y0 = 0u; y0 < BG_H; y0 += 4u) {
        for (uint32_t r = 0u; r < 4u; ++r) {
            uint32_t row_va = fb_low_va + (y0 + r) * DMP_FB_STRIDE * 4u;
            dcache_inv_row(row_va, BG_W * 4u);
        }
        __asm__ volatile("dsb sy" ::: "memory");

        uint32_t strip_dirty_mask = 0u;
        for (uint32_t r = 0u; r < 4u; ++r) {
            uint32_t y = y0 + r;
            uint32_t *drow = fb_cached + y * DMP_FB_STRIDE;
            const uint16_t *srow = bg + y * BG_W;
            if (blend_row_neon(drow, srow, alpha, slope_q7)) {
                strip_dirty_mask |= (1u << r);
                dirty_rows++;
            }
        }

        if (strip_dirty_mask != 0u) {
            for (uint32_t r = 0u; r < 4u; ++r) {
                if (strip_dirty_mask & (1u << r)) {
                    uint32_t row_va = fb_low_va + (y0 + r) * DMP_FB_STRIDE * 4u;
                    dcache_clean_row(row_va, BG_W * 4u);
                }
            }
        }
    }

    __asm__ volatile("dsb sy" ::: "memory");
    s_last_dirty_rows = dirty_rows;
    s_blend_hits++;
}

static uint32_t bg_lcd_framebuffer(uint32_t page, uint32_t egl_surf) {
    if (page < 0x06000000u || page >= 0x40000000u || (page & 3u) != 0u ||
        *(const volatile uint32_t *)(uintptr_t)VA_DISP_ACTIVE_IDX != 0u ||
        *(const volatile uint32_t *)(uintptr_t)(page + 0x18u) != BG_W ||
        *(const volatile uint32_t *)(uintptr_t)(page + 0x1Cu) != BG_H)
        return 0u;

    uint32_t win = *(const volatile uint32_t *)(uintptr_t)(page + 0x2Cu);
    if (win < 0x06000000u || win >= 0x40000000u || (win & 3u) != 0u)
        return 0u;
    if (egl_surf != 0u && *(const volatile uint32_t *)(uintptr_t)(win + 4u) != egl_surf)
        return 0u;

    uint32_t idx = *(const volatile uint16_t *)(uintptr_t)(win + 0x0Eu);
    uint32_t fb_low = *(const volatile uint32_t *)(uintptr_t)(win + (idx ? 0x10u : 0x14u)) & 0x3FFFFFFFu;
    return (fb_low == DMP_FB0_PA || fb_low == DMP_FB1_PA) ? fb_low : 0u;
}

static void bg_blend_finished_frame(uint32_t fb_low) {
    if (fb_low == 0u) return;

    uint32_t t0 = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
    vg_finish_fn f_finish = (vg_finish_fn)(uintptr_t)(VA_VG_FINISH | 1u);
    f_finish();
    uint32_t t1 = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;

    uint32_t fb_nc = 0x80000000u | fb_low;
    if (!is_fullscreen_opaque_menu((const volatile uint32_t *)(uintptr_t)fb_nc))
        return; /* Transparent frame (e.g. LiveView), never blend */

    blend_official_menu_fb(fb_low);
    uint32_t t2 = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;

    s_last_finish_ms = t1 - t0;
    s_last_blend_ms  = t2 - t1;
}

static void handle_page_compose(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3,
                                page_compose_fn next_fn) {
    uint32_t fb_low = 0u;
    if (s_bg_mode > 0 && s_bg_ready && s_bg_buf &&
        !(s_api && s_api->ui_is_open && s_api->ui_is_open())) {
        fb_low = bg_lcd_framebuffer(page, 0u);
        if (fb_low != 0u &&
            !is_dark_page_marker(*(const volatile uint32_t *)(uintptr_t)(page + 0x74u)) &&
            !is_dark_page_marker(*(const volatile uint32_t *)(uintptr_t)(page + 0x7Cu)))
            fb_low = 0u;
    }
    if (next_fn) next_fn(page, a1, a2, a3);
    bg_blend_finished_frame(fb_low);
}

static void hook_page_compose_0(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3) {
    handle_page_compose(page, a1, a2, a3, s_next_comp0);
}

static void hook_page_compose_1(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3) {
    handle_page_compose(page, a1, a2, a3, s_next_comp1);
}

static void ensure_compose_hook(uint32_t site, uint16_t stock_suffix, page_compose_fn hook,
                                 S5HookId *id, page_compose_fn *next) {
    const volatile uint16_t *insn = (const volatile uint16_t *)(uintptr_t)site;
    if (insn[0] != 0xF7FFu || insn[1] != stock_suffix) return;
    if (*id != S5_HOOK_INVALID_ID) {
        if (s_api->hook_remove(*id) != S5_HOOK_OK) return;
        *id = S5_HOOK_INVALID_ID;
    }
    (void)s_api->hook_bl(site, (void *)hook, id, (void **)next);
}

static void ensure_pb1_hooks(void) {
    /* Postboot1 can load after the plugin or overwrite previously installed sites. */
    ensure_compose_hook(VA_PB1_PAGE_COMPOSE_0, 0xFD6Eu, hook_page_compose_0, &s_hk_comp0, &s_next_comp0);
    ensure_compose_hook(VA_PB1_PAGE_COMPOSE_1, 0xFD53u, hook_page_compose_1, &s_hk_comp1, &s_next_comp1);
}

/* Chained AFTER Core's ui_hook_egl_swap (FIFO tail-append on 0x064C3CDA):
 * blends the active RGB565 wallpaper onto Luminol's S5 Sub-Page / Main Menu too,
 * giving seamless visual continuity with Panasonic's official dark sub-pages
 * AND real-time live preview while adjusting Menu Wallpaper / Opacity! */
static uint32_t hook_egl_swap(uint32_t dpy, uint32_t surf) {
    if (surf != 0u && s_bg_mode > 0 && s_bg_ready && s_bg_buf) {
        ensure_pb1_hooks();
        if (s_api->ui_is_open && s_api->ui_is_open())
            bg_blend_finished_frame(bg_lcd_framebuffer(VA_LCD_PAGE, surf));
    }
    return s_next_egl_swap ? s_next_egl_swap(dpy, surf) : 0u;
}

static int bg_apply_current(void) {
    if (s_bg_mode <= 0) {
        bg_release_buf();
        return 0;
    }
    ensure_pb1_hooks();
    if (s_bg_mode == 1) {
        return bg_render_builtin();
    }
    int rc = bg_load_sd_slot((uint32_t)(s_bg_mode - 1));
    if (rc != 0) bg_release_buf();
    return rc;
}

static void menubg_on_deinit(void) {
    s_bg_mode  = 0;
    s_bg_ready = 0u;
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_api) {
        if (s_hk_comp0 != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_hk_comp0);
            s_hk_comp0 = S5_HOOK_INVALID_ID;
        }
        if (s_hk_comp1 != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_hk_comp1);
            s_hk_comp1 = S5_HOOK_INVALID_ID;
        }
        if (s_hk_egl_swap != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_hk_egl_swap);
            s_hk_egl_swap = S5_HOOK_INVALID_ID;
        }
    }
    bg_release_buf();
}

/* ============================================================================
 * Luminol Declarative UI Callbacks (Simplified: Smart Text-Protect + All Dark Menus)
 * ============================================================================ */

static int32_t bg_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void bg_set_mode(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v >= (int32_t)BG_MODE_COUNT) v = (int32_t)(BG_MODE_COUNT - 1u);
    *(int32_t *)ctx = v;
    int rc = bg_apply_current();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (rc == 0 && v > 0) s_api->ui_toast("Active in Panasonic Menu", 1500u);
        else if (rc == -10)   s_api->ui_toast("Missing A:\\BG\\0X.S5B", 1500u);
        else if (rc != 0)     s_api->ui_toast("Invalid BG (960x640 RGB565)", 1500u);
    }
}

static void bg_set_opacity(void *ctx, int32_t v) {
    if (v < 5) v = 5;
    if (v > 60) v = 60;
    *(int32_t *)ctx = v;
    if (s_api) s_api->ui_invalidate();
}

static void bg_act_reload(void *ctx) {
    (void)ctx;
    int rc = bg_apply_current();
    if (s_api) {
        s_api->ui_invalidate();
        if (rc == 0) s_api->ui_toast(s_bg_ready ? "Wallpaper Reloaded" : "Restored Pure Black Menu", 1500u);
        else if (rc == -10) s_api->ui_toast("Wallpaper File Not Found", 1500u);
        else s_api->ui_toast("Wallpaper Load Failed", 1500u);
    }
}

static void bg_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (cap < 8u) return;
    buf[0] = '\0';
    if (!s_bg_ready || !s_bg_buf) {
        str_append(buf, &pos, cap, "OFF (0KB)");
        return;
    }
    if (bg_has_heap()) {
        S5HeapStats st;
        s_api->heap_get_stats(&st);
        str_append(buf, &pos, cap, st.backend == S5_HEAP_BACKEND_OFFICIAL ? "D" : "C");
    }
    str_append(buf, &pos, cap, "1.17M #");
    str_append_u32(buf, &pos, cap, s_blend_hits);
    str_append(buf, &pos, cap, " ");
    str_append_u32(buf, &pos, cap, s_last_blend_ms);
    str_append(buf, &pos, cap, "ms");
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api = api;

    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit)) &&
        api->register_deinit) {
        (void)api->register_deinit(menubg_on_deinit);
    }

    ensure_pb1_hooks();

    (void)api->hook_inline(VA_EGL_SWAP, (void *)hook_egl_swap, &s_hk_egl_swap, (void **)&s_next_egl_swap);

    S5UiHandle l1 = api->ui_add_l1_tab("Menu Theme", FOURCC_MNBG);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[4] = {
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Menu Wallpaper",
            .enum_labels = BG_MODE_LABELS, .enum_count = BG_MODE_COUNT,
            .ctx = &s_bg_mode, .get_val = bg_get_i32, .set_val = bg_set_mode,
            .help = "Blend a custom RGB565\nwallpaper behind dark\nPanasonic menus.",
        },
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 2u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Opacity",
            .int_min = 5, .int_max = 60, .int_step = 5, .int_fast_step = 15, .int_unit = "%",
            .ctx = &s_opacity_pct, .get_val = bg_get_i32, .set_val = bg_set_opacity,
            .help = "Adjust wallpaper blend\nstrength (5% to 60%)\nwith text protection.",
        },
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "Memory / Time",
            .format_val = bg_fmt_status,
            .help = "Shows DRAM buffer usage\nand real-time NEON\nblend duration.",
        },
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 6u, .kind = S5_UI_ACTION,
            .label = "Reload Wallpaper",
            .on_action = bg_act_reload,
            .help = "Reload the selected\n.S5B wallpaper file\nfrom the SD card.",
        },
    };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (api->ui_register_item(l1, &items[i]) < 0)
            return -11;
    }

    api->trace_push('B');
    api->log_str("[menu_bg] NEON cached official dark-menu wallpaper ready (Core managed DRAM heap)\n");
    return 0;
}
