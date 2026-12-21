/* Official Panasonic Menu Wallpaper Plugin: menu_bg.s5p (strict FAT32 8.3)
 *
 * Beautifies ALL OFFICIAL Panasonic Lumix DC-S5 dark menus (NOT Luminol's own menu!)
 * using Core's managed DRAM heap (api->heap_alloc / api->heap_free: 16 MiB Bank-0
 * official DRAM slab on real HW, automatic 4.53 MiB 07_postboot3 cave fallback):
 *   - Lazy allocation: 0 B consumed when disabled; 1,228,800 B (1.17 MiB) allocated
 *     on demand when enabled and freed immediately when switched off or hot-unloaded
 *
 * High-Speed Graphics Pipeline (Zero-Stutter Menu Switching):
 *   - Native 1:1 960x640 top-down RGB565 wallpaper (1,228,800 B = 1.17 MiB, 128B aligned)
 *   - Cached Low-VA framebuffer access (0x0DA0A800 / 0x0DD0A800) instead of uncached
 *     0x8DA0A800 single-word stalls, streamed in 4-row L1-resident strips (15 KiB << 32 KiB L1):
 *       DCIMVAC (invalidate stale lines) -> NEON 8-pixel SIMD -> conditional DCCMVAC (clean only dirty rows!)
 *   - ARMv7-A NEON 8-pixel branchless Smart Text-Protection kernel (zero divisions, zero dly_tsk sleeps)
 *   - Preserves crisp white text, blue icons, amber highlight bars; skips transparent LiveView & Luminol UI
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
#define VA_RTOS_SYSTIM_MS      0x08AB6394u

/* Verified MC801 V2.9 addresses (outside all 47 protected redlines) */
#define VA_PB1_PAGE_COMPOSE_0  0x072895F8u /* BL 0x072890D8 in 05_postboot1.bin */
#define VA_PB1_PAGE_COMPOSE_1  0x0728962Eu /* BL 0x072890D8 in 05_postboot1.bin */
#define VA_VG_FINISH           0x065D92CAu /* vgFinish() — drain DMP jobs before CPU blend */

#define BG_IO_CHUNK_BYTES      64u
#define BG_MODE_COUNT          10u /* 0=Off, 1=Built-in, 2..9 = 01.S5B..08.S5B */
#define BG_OPACITY_COUNT       4u

typedef void (*page_compose_fn)(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3);
typedef void (*vg_finish_fn)(void);

/* Compact relocatable state (Zero-Shim Native ABI v3; 64B L1 D-Cache line aligned DMA) */
static const S5SysSvc   *s_sys   = 0;
static const S5HookSvc  *s_hook  = 0;
static const S5HeapSvc  *s_heap  = 0;
static const S5FsSvc    *s_fs    = 0;
static const S5SchedSvc *s_sched = 0;
static const S5UiSvc    *s_ui    = 0;
static uint8_t           s_io_buf[BG_IO_CHUNK_BYTES] __attribute__((aligned(64)));

static S5HookId         s_hk_comp0   = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_comp1   = S5_HOOK_INVALID_ID;
static S5SchedHandle    s_heal_timer = S5_SCHED_INVALID_HANDLE;
static page_compose_fn  s_next_comp0 = 0;
static page_compose_fn  s_next_comp1 = 0;
static uint32_t         s_stock_comp0_insn = 0u;
static uint32_t         s_stock_comp1_insn = 0u;

/* User-configurable settings (persisted in A:\S5_UD_A/B.BIN via S5_UI_FLAG_PERSIST) */
static volatile int32_t  s_bg_mode     = 0; /* 0=Off, 1=Built-in, 2..9=SD 01..08 */
static volatile int32_t  s_opacity_idx = 1; /* 0=15%, 1=25%, 2=35%, 3=50% */
static volatile uint8_t  s_bg_ready    = 0u;
static volatile uint8_t  s_bg_pending  = 0u;
static uint16_t         *s_bg_buf      = 0; /* 1.17 MiB RGB565 buffer from Core managed DRAM heap */

/* Live frame-time & hit telemetry (observable in UI + DevLink MEM_READ) */
static uint32_t         s_blend_hits      = 0u;
static uint32_t         s_last_blend_ms   = 0u;
static uint32_t         s_last_finish_ms  = 0u;
static uint32_t         s_last_dirty_rows = 0u;

static const uint8_t OPACITY_ALPHA[BG_OPACITY_COUNT] = { 38u, 64u, 90u, 128u }; /* 15%, 25%, 35%, 50% */

static const char *const BG_MODE_LABELS[BG_MODE_COUNT] = {
    "关闭(原厂纯黑)", "内置暗纹",
    "壁纸 01", "壁纸 02", "壁纸 03", "壁纸 04",
    "壁纸 05", "壁纸 06", "壁纸 07", "壁纸 08",
};

static const char *const BG_OPACITY_LABELS[BG_OPACITY_COUNT] = {
    "15% (极淡)", "25% (标准)", "35% (清晰)", "50% (浓郁)",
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
    /* Use DCCIMVAC (clean+invalidate) defensively so partial edge lines are never lost */
    uint32_t p = addr & ~63u;
    uint32_t end = (addr + bytes + 63u) & ~63u;
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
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

static int bg_ensure_buf(void) {
    if (__atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE)) return 1;
    if (!s_heap || !s_heap->alloc) return 0;
    uint16_t *p = (uint16_t *)s_heap->alloc(BG_BYTES, 128u);
    __atomic_store_n(&s_bg_buf, p, __ATOMIC_RELEASE);
    return (p != 0) ? 1 : 0;
}

static volatile uint32_t s_draw_in_flight    = 0u;
static volatile uint32_t s_compose_in_flight = 0u;
static volatile uint32_t s_bg_loading        = 0u;
static volatile uint32_t s_deinited          = 0u;

static int bg_acquire_load(uint32_t max_ms) {
    if (__sync_lock_test_and_set(&s_bg_loading, 1u) == 0u)
        return 1;
    for (uint32_t w = 0u; w < max_ms; ++w) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(1u);
        if (__sync_lock_test_and_set(&s_bg_loading, 1u) == 0u)
            return 1;
    }
    return 0;
}

static void bg_release_load(void) {
    __sync_lock_release(&s_bg_loading);
}

static int bg_drain_draw_locked(uint32_t max_ms) {
    __atomic_store_n(&s_bg_ready, 0u, __ATOMIC_RELEASE);
    __asm__ volatile("dmb sy" ::: "memory");
    for (uint32_t w = 0u;
         __atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) != 0u && w < max_ms;
         ++w) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(1u);
    }
    return (__atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) == 0u) ? 1 : 0;
}

static void bg_release_buf_locked(uint32_t max_ms) {
    if (!bg_drain_draw_locked(max_ms))
        return;
    uint16_t *p = __atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE);
    if (p && s_heap && s_heap->free) {
        __atomic_store_n(&s_bg_buf, (uint16_t *)0, __ATOMIC_RELEASE);
        __asm__ volatile("dmb sy" ::: "memory");
        s_heap->free(p);
    }
}

static void bg_release_buf(uint32_t max_ms) {
    if (!bg_acquire_load(max_ms)) return;
    bg_release_buf_locked(max_ms);
    bg_release_load();
}

static int bg_render_builtin(void) {
    if (!bg_ensure_buf()) {
        __atomic_store_n(&s_bg_ready, 0u, __ATOMIC_RELEASE);
        return -11;
    }
    uint16_t *dst = __atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE);
    uint32_t idx = 0u;
    for (uint32_t y = 0u; y < BG_H; ++y) {
        uint32_t gy = (y * 255u) / (BG_H - 1u);
        uint32_t gy2 = gy * 2u;
        uint32_t inv_gy3 = (255u - gy) * 3u;
        uint32_t y_grid = ((y & 31u) == 0u) ? 14u : 0u;
        for (uint32_t x = 0u; x < BG_W; ++x) {
            uint32_t gx = (x * 273u) >> 10; /* exact ~x*255/959 without inner-loop udiv */
            if (gx > 255u) gx = 255u;
            uint32_t warm = ((gx * 3u + gy2) * 51u) >> 8; /* /5 via *51>>8 */
            uint32_t cool = (((255u - gx) * 2u + inv_gy3) * 51u) >> 8;
            uint32_t grid = y_grid ? 14u : (((x & 31u) == 0u) ? 14u : 0u);
            uint32_t r = 18u + ((warm * 175u) >> 8) + grid;
            uint32_t g = 22u + ((warm * 112u + cool * 40u) >> 8) + grid;
            uint32_t b = 36u + ((cool * 155u) >> 8) + grid;
            dst[idx++] = pack_rgb565(r, g, b);
        }
    }
    if (s_sys) s_sys->dcache_clean((uint32_t)(uintptr_t)dst, BG_BYTES);
    return 0;
}

static int bg_load_sd_slot(uint32_t slot_1_to_8) {
    if (!s_fs || !s_fs->open || !s_fs->read || !s_fs->close) return -10;
    char path[20];
    uint32_t fd = 0u;
    int opened = 0;

    for (uint32_t d = 0u; d < 2u; ++d) {
        path[0]  = (d == 0u) ? 'A' : 'B';
        path[1]  = ':'; path[2]  = '\\'; path[3]  = 'B';
        path[4]  = 'G'; path[5]  = '\\';
        path[6]  = '0';
        path[7]  = (char)('0' + slot_1_to_8);
        path[8]  = '.'; path[9]  = 'S';  path[10] = '5';
        path[11] = 'B'; path[12] = '\0';
        if (s_fs->open(path, S5_FOPEN_READ, &fd) == 0) {
            opened = 1;
            break;
        }
    }
    if (!opened) return -10;

    uint32_t got = s_fs->read(fd, s_io_buf, 16u);
    if (got < 16u) {
        s_fs->close(fd);
        return -2;
    }

    uint32_t magic = rd_u32le(s_io_buf + 0u);
    uint16_t w     = rd_u16le(s_io_buf + 4u);
    uint16_t h     = rd_u16le(s_io_buf + 6u);
    uint32_t fmt   = rd_u32le(s_io_buf + 8u);
    if (magic != S5_BG_FILE_MAGIC || fmt != S5_BG_FMT_RGB565 || w != BG_W || h != BG_H) {
        s_fs->close(fd);
        return -3;
    }

    if (!bg_ensure_buf()) {
        s_fs->close(fd);
        __atomic_store_n(&s_bg_ready, 0u, __ATOMIC_RELEASE);
        return -11;
    }

    uint8_t *dst = (uint8_t *)__atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE);
    /* Single streaming read into 128B-aligned heap buffer -> hits Core 64 KiB zero-copy DMA! */
    uint32_t copied = s_fs->read(fd, dst, BG_BYTES);
    s_fs->close(fd);

    if (copied < BG_BYTES) return -5;

    if (s_sys) s_sys->dcache_clean((uint32_t)(uintptr_t)dst, BG_BYTES);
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
                               uint8_t alpha, uint8_t slope_q7) {
    const uint8x8_t v_ff    = vdup_n_u8(0xFFu);
    const uint8x8_t v_fe    = vdup_n_u8(0xFEu);
    const uint8x8_t v_96    = vdup_n_u8(96u);
    const uint8x8_t v_28    = vdup_n_u8(28u);
    const uint8x8_t v_alpha = vdup_n_u8(alpha);
    const uint8x8_t v_slope = vdup_n_u8(slope_q7);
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
        uint8x8_t ramp  = vqshrn_n_u16(vmull_u8(rem, v_slope), 7);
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
    const uint16_t *bg  = __atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE);
    if (!bg) return;

    int32_t op_i = __atomic_load_n(&s_opacity_idx, __ATOMIC_ACQUIRE);
    if (op_i < 0) op_i = 0;
    if (op_i >= (int32_t)BG_OPACITY_COUNT) op_i = (int32_t)(BG_OPACITY_COUNT - 1u);
    uint8_t alpha    = OPACITY_ALPHA[op_i];
    uint8_t slope_q7 = (uint8_t)(((uint32_t)alpha * 128u + 67u) / 68u);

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

static void bg_load_pending_once(int wait_lock);

static void handle_page_compose(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3,
                                page_compose_fn next_fn) {
    uint32_t fb_low = 0u;
    int eligible = 0;

    int32_t cur_mode  = __atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE);
    uint8_t cur_rdy   = __atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE);
    uint8_t cur_pend  = __atomic_load_n(&s_bg_pending, __ATOMIC_ACQUIRE);
    uint16_t *cur_buf = __atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE);

    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) == 0u &&
        cur_mode > 0 && ((cur_rdy && cur_buf != 0) || cur_pend) &&
        page >= 0x06000000u && page < 0x40000000u &&
        (page & 3u) == 0u && !(s_ui && s_ui->is_open && s_ui->is_open())) {
        /* Auto-disable when LVF/EVF (disp_idx != 0) or non-960x640 viewport (EVF 1024x768, HDMI) is active */
        uint32_t disp_idx = *(const volatile uint32_t *)(uintptr_t)VA_DISP_ACTIVE_IDX;
        uint32_t vis_w    = *(const volatile uint32_t *)(uintptr_t)(page + 0x18u);
        uint32_t vis_h    = *(const volatile uint32_t *)(uintptr_t)(page + 0x1Cu);
        if (disp_idx == 0u && vis_w == BG_W && vis_h == BG_H) {
            uint32_t surf = *(const volatile uint32_t *)(uintptr_t)(page + 0x2Cu);
            if (surf >= 0x06000000u && surf < 0x40000000u && (surf & 3u) == 0u) {
                uint32_t p74 = *(const volatile uint32_t *)(uintptr_t)(page + 0x74u);
                uint32_t p7c = *(const volatile uint32_t *)(uintptr_t)(page + 0x7Cu);
                if (is_dark_page_marker(p74) || is_dark_page_marker(p7c)) {
                    uint32_t idx = (uint32_t)*(const volatile uint16_t *)(uintptr_t)(surf + 0x0Eu);
                    uint32_t fb_pa = (idx != 0u)
                        ? *(const volatile uint32_t *)(uintptr_t)(surf + 0x10u)
                        : *(const volatile uint32_t *)(uintptr_t)(surf + 0x14u);
                    fb_low = fb_pa & 0x3FFFFFFFu;
                    if (fb_low == DMP_FB0_PA || fb_low == DMP_FB1_PA)
                        eligible = 1;
                }
            }
        }
    }

    if (next_fn)
        next_fn(page, a1, a2, a3);

    if (!eligible)
        return;

    /* Track the entire post-compose window so hot-unload cannot zero code or free heap mid-load */
    (void)__sync_add_and_fetch(&s_compose_in_flight, 1u);
    __asm__ volatile("dmb sy" ::: "memory");
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) != 0u)
        goto out_compose;

    uint32_t t0 = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
    vg_finish_fn f_finish = (vg_finish_fn)(uintptr_t)(VA_VG_FINISH | 1u);
    f_finish();
    uint32_t t1 = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;

    uint32_t fb_nc = 0x80000000u | fb_low;
    if (!is_fullscreen_opaque_menu((const volatile uint32_t *)(uintptr_t)fb_nc))
        goto out_compose; /* Transparent frame (e.g. LiveView), never blend */

    /* Just-in-time wake/boot load: if the user opened the official dark menu BEFORE the
     * 350 ms deferred loader fired (e.g. MENU was the very first key after sleep wake),
     * load synchronously now (outside s_draw_in_flight) so the FIRST menu frame is blended! */
    if (__atomic_load_n(&s_bg_pending, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE) > 0 &&
        __atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) == 0u) {
        bg_load_pending_once(1);
    }

    (void)__sync_add_and_fetch(&s_draw_in_flight, 1u);
    __asm__ volatile("dmb sy" ::: "memory");
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE)) {
        (void)__sync_sub_and_fetch(&s_draw_in_flight, 1u);
        goto out_compose;
    }

    uint32_t tb0 = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
    blend_official_menu_fb(fb_low);
    uint32_t tb1 = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
    (void)__sync_sub_and_fetch(&s_draw_in_flight, 1u);

    s_last_finish_ms = t1 - t0;
    s_last_blend_ms  = tb1 - tb0;

out_compose:
    (void)__sync_sub_and_fetch(&s_compose_in_flight, 1u);
}

static void hook_page_compose_0(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3) {
    handle_page_compose(page, a1, a2, a3, s_next_comp0);
}

static void hook_page_compose_1(uint32_t page, uint32_t a1, uint32_t a2, uint32_t a3) {
    handle_page_compose(page, a1, a2, a3, s_next_comp1);
}

static void ensure_pb1_hooks(void) {
    if (!s_hook) return;
    /* Self-heal if 05_postboot1 was reloaded by firmware and overwrote our BL hooks
     * (use aligned halfword reads: VA_PB1_PAGE_COMPOSE_1 = 0x0728962E is 4n+2 aligned!) */
    const volatile uint16_t *p0 = (const volatile uint16_t *)(uintptr_t)VA_PB1_PAGE_COMPOSE_0;
    const volatile uint16_t *p1 = (const volatile uint16_t *)(uintptr_t)VA_PB1_PAGE_COMPOSE_1;
    uint32_t cur0 = (uint32_t)p0[0] | ((uint32_t)p0[1] << 16);
    uint32_t cur1 = (uint32_t)p1[0] | ((uint32_t)p1[1] << 16);
    if (s_hk_comp0 != S5_HOOK_INVALID_ID && s_stock_comp0_insn != 0u && cur0 == s_stock_comp0_insn) {
        (void)s_hook->hook_remove(s_hk_comp0);
        s_hk_comp0   = S5_HOOK_INVALID_ID;
        s_next_comp0 = 0;
    }
    if (s_hk_comp1 != S5_HOOK_INVALID_ID && s_stock_comp1_insn != 0u && cur1 == s_stock_comp1_insn) {
        (void)s_hook->hook_remove(s_hk_comp1);
        s_hk_comp1   = S5_HOOK_INVALID_ID;
        s_next_comp1 = 0;
    }
    if (s_hk_comp0 == S5_HOOK_INVALID_ID && cur0 != 0u) {
        if (s_stock_comp0_insn == 0u) s_stock_comp0_insn = cur0;
        (void)s_hook->hook_bl(VA_PB1_PAGE_COMPOSE_0,
                              (void *)hook_page_compose_0, &s_hk_comp0, (void **)&s_next_comp0);
    }
    if (s_hk_comp1 == S5_HOOK_INVALID_ID && cur1 != 0u) {
        if (s_stock_comp1_insn == 0u) s_stock_comp1_insn = cur1;
        (void)s_hook->hook_bl(VA_PB1_PAGE_COMPOSE_1,
                              (void *)hook_page_compose_1, &s_hk_comp1, (void **)&s_next_comp1);
    }
}

static int bg_load_pixels_locked(int32_t mode) {
    /* Always drain active frame blends before overwriting/DMA-writing s_bg_buf */
    if (!bg_drain_draw_locked(200u))
        return -12;
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) != 0u) {
        bg_release_buf_locked(200u);
        return -13;
    }
    if (mode <= 0) {
        bg_release_buf_locked(200u);
        return 0;
    }
    int rc = (mode == 1) ? bg_render_builtin() : bg_load_sd_slot((uint32_t)(mode - 1));
    if (rc != 0) {
        bg_release_buf_locked(200u);
        return rc;
    }
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) != 0u) {
        bg_release_buf_locked(200u);
        return -13;
    }
    if (__atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE) == mode)
        __atomic_store_n(&s_bg_ready, 1u, __ATOMIC_RELEASE);
    return 0;
}

static void bg_load_pending_once(int wait_lock) {
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&s_bg_pending, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE) <= 0) {
        return;
    }
    /* Deferred job on uiTSK uses non-blocking trylock (0 ms) so it never violates sched budget;
     * handle_page_compose on uiTSK018 waits boundedly so the first menu frame still blends. */
    if (!bg_acquire_load(wait_lock ? 300u : 0u))
        return;
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&s_bg_pending, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE)) {
        int32_t mode = __atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE);
        if (mode > 0) {
            int rc = bg_load_pixels_locked(mode);
            __atomic_store_n(&s_bg_pending, 0u, __ATOMIC_RELEASE);
            if (rc != 0 && rc != -12 && rc != -13)
                (void)__sync_bool_compare_and_swap(&s_bg_mode, mode, 0);
        } else {
            __atomic_store_n(&s_bg_pending, 0u, __ATOMIC_RELEASE);
        }
    }
    bg_release_load();
}

static void bg_deferred_load_job(void *ctx) {
    (void)ctx;
    bg_load_pending_once(0);
}

static void bg_heal_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    if (__atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE) > 0 &&
        __atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE))
        ensure_pb1_hooks();
}

static int bg_apply_current(void) {
    int32_t mode = __atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE);
    if (mode > 0)
        ensure_pb1_hooks();
    if (!bg_acquire_load(300u))
        return -12;
    mode = __atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE);
    int rc = bg_load_pixels_locked(mode);
    bg_release_load();
    return rc;
}

static void menubg_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    __atomic_store_n(&s_deinited, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_bg_mode, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_bg_ready, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_bg_pending, 0u, __ATOMIC_RELEASE);
    __asm__ volatile("dmb sy" ::: "memory");
    /* Fast power-off path (dram_sleep @ 0x0644F9BE): pure RAM state reset only —
     * NEVER call hook_remove, del_timer, yield_ms, or s_heap->free()! */
    if (reason == S5_DEINIT_POWER_OFF) {
        s_heal_timer = S5_SCHED_INVALID_HANDLE;
        s_hk_comp0   = S5_HOOK_INVALID_ID;
        s_hk_comp1   = S5_HOOK_INVALID_ID;
        s_bg_buf     = 0;
        return;
    }
    /* On S5_DEINIT_UNLOAD, Core already removed timers & hooks owned by menu_bg,
     * so no new callers can enter handle_page_compose(); drain in-flight compose/draw
     * BEFORE acquiring s_bg_loading so the wait order (compose -> bg_loading -> draw)
     * is strictly acyclic, then free s_bg_buf cleanly. */
    s_heal_timer = S5_SCHED_INVALID_HANDLE;
    s_hk_comp0   = S5_HOOK_INVALID_ID;
    s_hk_comp1   = S5_HOOK_INVALID_ID;
    for (uint32_t w = 0u;
         (__atomic_load_n(&s_compose_in_flight, __ATOMIC_ACQUIRE) != 0u ||
          __atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) != 0u) && w < 2000u;
         ++w) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(1u);
    }
    int got_load = bg_acquire_load(2000u);
    if (got_load) {
        if (__atomic_load_n(&s_compose_in_flight, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) == 0u) {
            bg_release_buf_locked(200u);
        }
        bg_release_load();
    }
}

/* ============================================================================
 * Luminol Declarative UI Callbacks (Simplified: Smart Text-Protect + All Dark Menus)
 * ============================================================================ */

static int32_t bg_get_i32(void *ctx) {
    return __atomic_load_n((volatile int32_t *)ctx, __ATOMIC_ACQUIRE);
}

static void bg_set_mode(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v >= (int32_t)BG_MODE_COUNT) v = (int32_t)(BG_MODE_COUNT - 1u);
    volatile int32_t *slot = (volatile int32_t *)ctx;
    int32_t prev = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    __atomic_store_n(slot, v, __ATOMIC_RELEASE);

    /* Boot-time KV replay (UI closed): defer 1.17 MiB SD/CPU wallpaper load off s5_devkit_main! */
    if (s_ui && s_ui->is_open && !s_ui->is_open()) {
        if (v <= 0) {
            __atomic_store_n(&s_bg_pending, 0u, __ATOMIC_RELEASE);
            bg_release_buf(300u);
        } else {
            ensure_pb1_hooks();
            __atomic_store_n(&s_bg_pending, 1u, __ATOMIC_RELEASE);
        }
        return;
    }

    __atomic_store_n(&s_bg_pending, 0u, __ATOMIC_RELEASE);
    int rc = bg_apply_current();
    if (rc != 0) {
        /* Revert failed slot so UI & KV never persist a broken/missing wallpaper */
        __atomic_store_n(slot, prev, __ATOMIC_RELEASE);
        if (prev > 0) {
            if (bg_apply_current() != 0)
                __atomic_store_n(slot, 0, __ATOMIC_RELEASE);
        }
    }
    if (s_ui && s_ui->is_open && s_ui->is_open()) {
        s_ui->invalidate();
        if (rc == 0 && v > 0) s_ui->toast("退出回到官方菜单即生效", 1500u);
        else if (rc == -10)   s_ui->toast("未找到 A:\\BG\\0X.S5B", 1500u);
        else if (rc == -11)   s_ui->toast("动态内存池不足(需1.17MB)", 1600u);
        else if (rc == -12)   s_ui->toast("壁纸加载繁忙，请重试", 1500u);
        else if (rc != 0)     s_ui->toast("壁纸格式无效(需960x640 RGB565)", 1500u);
    }
}

static void bg_set_opacity(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v >= (int32_t)BG_OPACITY_COUNT) v = (int32_t)(BG_OPACITY_COUNT - 1u);
    __atomic_store_n((volatile int32_t *)ctx, v, __ATOMIC_RELEASE);
    if (s_ui) s_ui->invalidate();
}

static void bg_act_reload(void *ctx) {
    (void)ctx;
    int rc = bg_apply_current();
    if (s_ui) {
        s_ui->invalidate();
        if (rc == 0) s_ui->toast(__atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE) ? "官方菜单壁纸已重载" : "已恢复原厂纯黑菜单", 1500u);
        else if (rc == -10) s_ui->toast("未找到对应壁纸文件", 1500u);
        else if (rc == -12) s_ui->toast("壁纸加载繁忙，请重试", 1500u);
        else s_ui->toast("壁纸加载失败", 1500u);
    }
}

static void bg_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (cap < 8u) return;
    buf[0] = '\0';
    if (!__atomic_load_n(&s_bg_ready, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s_bg_buf, __ATOMIC_ACQUIRE)) {
        str_append(buf, &pos, cap, "未启用 (0KB)");
        return;
    }
    if (s_heap && s_heap->get_stats) {
        S5HeapStats st;
        s_heap->get_stats(&st);
        str_append(buf, &pos, cap, st.backend == S5_HEAP_BACKEND_OFFICIAL ? "D" : "C");
    }
    str_append(buf, &pos, cap, "1.17M #");
    str_append_u32(buf, &pos, cap, s_blend_hits);
    str_append(buf, &pos, cap, " ");
    str_append_u32(buf, &pos, cap, s_last_blend_ms);
    str_append(buf, &pos, cap, "ms");
}

static int menubg_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_heap  = (const S5HeapSvc  *)ctx->query_service(S5_SVC_HEAP,  1u);
    s_fs    = (const S5FsSvc    *)ctx->query_service(S5_SVC_FS,    1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    if (!s_sys || !s_hook || !s_heap || !s_fs || !s_ui)
        return -1;

    s_deinited          = 0u;
    s_compose_in_flight = 0u;
    s_draw_in_flight    = 0u;
    s_bg_loading        = 0u;
    /* Register UI BEFORE installing hooks/timers so UI failure never leaks live hooks! */
    S5UiHandle l1 = s_ui->add_l1_tab("菜单美化", FOURCC_MNBG);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[4] = {
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "官方菜单壁纸",
            .enum_labels = BG_MODE_LABELS, .enum_count = BG_MODE_COUNT,
            .ctx = (void *)&s_bg_mode, .get_val = bg_get_i32, .set_val = bg_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "壁纸不透明度",
            .enum_labels = BG_OPACITY_LABELS, .enum_count = BG_OPACITY_COUNT,
            .ctx = (void *)&s_opacity_idx, .get_val = bg_get_i32, .set_val = bg_set_opacity,
        },
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "壁纸内存/耗时",
            .format_val = bg_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_MNBG, .item_id = 6u, .kind = S5_UI_ACTION,
            .label = "重新加载当前壁纸",
            .on_action = bg_act_reload,
        },
    };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11;
    }

    ensure_pb1_hooks();
    /* Use Core unified scheduler timer (ZERO direct 0x06475E62 heartbeat hook!) */
    if (s_sched && s_sched->add_timer)
        s_heal_timer = s_sched->add_timer(1000u, bg_heal_timer_cb, 0);

    s_sys->trace_push('B');
    s_sys->log_str("[menu_bg] NEON cached official dark-menu wallpaper ready (Native ABI v3)\n");
    return 0;
}

static void menubg_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (__atomic_load_n(&s_bg_pending, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s_bg_mode, __ATOMIC_ACQUIRE) > 0 &&
        s_sched && s_sched->post_deferred) {
        (void)s_sched->post_deferred(350u, S5_SCHED_PRIO_LOW, bg_deferred_load_job, 0);
    }
}

static const S5PluginDesc g_menubg_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "menu_bg",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = menubg_on_register,
    .on_config_ready = menubg_on_config_ready,
    .on_deinit       = menubg_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_menubg_desc;
}
