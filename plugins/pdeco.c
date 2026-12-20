/* Direct SOOC Photo Frame, Center-Align & Retro Date Stamp Plugin: pdeco.s5p (ABI v3 S5P3, FAT32 8.3)
 *
 * Hooks Core's unified Photo Processing Pipeline (S5_SVC_PHOTO v2) in the
 * S5_PHOTO_FLAG_POST_COMPOSE stage (strictly AFTER lut17 / spktr color grading,
 * ONLY on full !decimated standard frames, zero direct CDU/DAG hooks of its own!).
 *
 * Features:
 *   1. Zero-extra-buffer In-Place Center Alignment ("画心对齐"):
 *        - Asymmetric borders shift inner pixels in-place via 3-Core SMP + NEON so
 *          the original optical center (W/2, H/2) lands precisely on the inner
 *          window center with 1:1 pixel sharpness.
 *   2. Curated Styles:
 *        - Modern White Bar (semi-utils inspired: LUMIX logo + DC-S5 + Av/Tv/ISO + Filter + Time)
 *        - Minimalist Textless White Mat (centered generous mat + subtle rounded corners + selectable inset/outset shadow)
 *        - Vintage 35mm Film (matte black rebate + rounded sprockets + dynamic ISO + dust & aging)
 *   3. Standalone & Overlaid 35mm Retro Quartz Red Date/Time Stamp (migrated from lut17.s5p):
 *        - Exact NEON optical PSF + H-D photographic shoulder glow (NV16 & NV12, Landscape & Portrait).
 *        - Works standalone (style=OFF) with tight ROI D-Cache sync OR overlaid inside frame corners.
 *   4. Manual Orientation (Landscape / Portrait-R EXIF 6 / Portrait-L EXIF 8) +
 *      Live View Composition Safety-Frame HUD (symmetric kept-FOV preview + 画心 crosshair).
 *
 * Strict FAT32 8.3 | ABI v3 S5P3 | NEON-VFPv4 (softfp) | 3-Core SMP | Power-Off & Hot-Unload Safe.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "s5_prof.h"
#include "common/s5_common.h"
#include "common/s5_photo_cdu.h"
#include "common/s5_smp_pool.h"
#include "pdeco_inc/pdeco_render.h"

#define FOURCC_PDEC          0x43454450u /* "PDEC" */

#define VA_PB1_OSD_DESC      0x0B352DE8u /* [0..3]: active mode; +0x0C+mode*0x1C: vp_w/vp_h */
#define VA_OSD_MOVIE_REC     0x0B3939D8u /* u8: 1=actively recording movie */
#define VA_OSD_VIDEO_MODE_U8 0x0B397588u /* u8: bit2 (0x04) = video mode */

/* Viewfinder HUD colors (0xRRGGBBAA) */
#define PF_HUD_VEIL          0x0000004Cu /* ~30% translucent dark mask outside kept FOV */
#define PF_HUD_LINE          0xF5F5F5D8u /* Crisp translucent white guide hairline */
#define PF_HUD_SHADOW        0x00000090u /* 1px contrast drop-shadow */
#define PF_HUD_ACCENT        0xF0AD14E8u /* Lumix amber bottom-edge / center-mark indicator */

typedef struct {
    PfFrame   fr;
    PfLayout  lo;
    uint32_t  tile_w;    /* 64B-aligned column tile width (Landscape shift) */
    uint32_t  n_tiles;   /* Total column tiles (ensures final tile reaches exact x_hi) */
    uint32_t  row_base;  /* Starting physical row (Portrait shift) */
    uint32_t  row_end;   /* Ending physical row (Portrait shift) */
} PfShiftJob;

/* ============================================================================
 * Persistent Static State (.bss <= 14 KiB — well within 64 KiB budget)
 * ============================================================================ */
static S5CoreApi        s_api_store;
static const S5CoreApi *s_api         = 0;
static S5PhotoHandle    s_photo_h     = S5_PHOTO_INVALID_HANDLE;
static S5UiHandle       s_hud_h       = S5_UI_INVALID_HANDLE;
static volatile uint8_t s_deinited    = 0u;

static PfConfig s_cfg = {
    .style        = PF_STYLE_OFF,
    .orient       = PF_ORIENT_LAND,
    .dust         = 0,
    .stamp_fmt    = 0,
    .stamp_size   = 1,
    .show_filter  = 1,
    .mat_shadow   = PF_SHADOW_INSET,
};
static int32_t s_hud_guide = 1; /* Live View composition safety frame (auto-hidden when style==OFF) */
static int32_t s_smp_en    = 1; /* 3-Core SMP acceleration toggle */

/* Static scratch buffers (~11 KiB total in .bss) */
static uint8_t        s_w_stk[2][4096] __attribute__((aligned(8)));
static S5SmpPool      s_smp;
static PfShiftJob     s_shift_job;
static PfStampScratch s_stamp_sc;

/* Live runtime telemetry */
static uint32_t s_hits        = 0u;
static uint32_t s_last_dt_ms  = 0u;
static uint32_t s_last_w      = 0u;
static uint32_t s_last_h      = 0u;
static char     s_last_filter[32];

/* ============================================================================
 * Inline Cache Helpers (64-byte Cortex-A7 L1 D-Cache line granularity)
 * ============================================================================ */

static inline void pf_dcache_clean_inv_nodsb(uint32_t addr, uint32_t bytes) {
    uint32_t p   = addr & ~63u;
    uint32_t end = addr + bytes;
    while (p < end) {
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
        p += 64u;
    }
}

static inline void pf_dcache_clean_nodsb(uint32_t addr, uint32_t bytes) {
    uint32_t p   = addr & ~63u;
    uint32_t end = addr + bytes;
    while (p < end) {
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
        p += 64u;
    }
}

/* Banded ROI cache maintenance (64-byte aligned, NV12 even-row safe, cooperative Core-0 yield
 * on multi-megabyte passes so Core 0 never starves RTOS timers or bursts). */
static void pf_sync_rect_cache(const PfFrame *fr, uint32_t x0, uint32_t y0,
                               uint32_t x1, uint32_t y1, int do_inv) {
    if ((!fr->y_cached && !fr->c_cached) || x0 >= x1 || y0 >= y1)
        return;
    if (x1 > fr->w) x1 = fr->w;
    if (y1 > fr->h) y1 = fr->h;
    if (!fr->is_nv16) {
        y0 &= ~1u;
        y1 = (y1 + 1u) & ~1u;
        if (y1 > fr->h) y1 = fr->h;
    }
    uint32_t bx0  = x0 & ~63u;
    uint32_t bx1  = (x1 + 63u) & ~63u;
    uint32_t span = (bx1 > bx0) ? (bx1 - bx0) : 64u;
    uint32_t y_va = (uint32_t)(uintptr_t)fr->y_base + bx0;
    uint32_t c_va = (uint32_t)(uintptr_t)fr->c_base + bx0;
    uint32_t last_yield = s5_prof_tick_ms();

    for (uint32_t y = y0; y < y1; ++y) {
        if (fr->y_cached) {
            if (do_inv) pf_dcache_clean_inv_nodsb(y_va + y * fr->ys, span);
            else        pf_dcache_clean_nodsb(y_va + y * fr->ys, span);
        }
        if (fr->c_cached && (fr->is_nv16 || (y & 1u) == 0u)) {
            uint32_t cy = fr->is_nv16 ? y : (y >> 1);
            if (do_inv) pf_dcache_clean_inv_nodsb(c_va + cy * fr->cs, span);
            else        pf_dcache_clean_nodsb(c_va + cy * fr->cs, span);
        }
        if (((y - y0) & 127u) == 127u && s_api && s_api->yield_ms) {
            uint32_t now = s5_prof_tick_ms();
            if ((uint32_t)(now - last_yield) >= 16u) {
                __asm__ volatile("dsb sy" ::: "memory");
                s_api->yield_ms(1u);
                last_yield = s5_prof_tick_ms();
            }
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ============================================================================
 * 3-Core SMP In-Place Center-Alignment Shift Workers
 * ============================================================================ */

static void pf_smp_shift_land_chunk(void *user_ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    (void)worker_idx;
    const PfShiftJob *j = (const PfShiftJob *)user_ctx;
    uint32_t x_lo = j->lo.left;
    uint32_t x_hi = j->fr.w - j->lo.right;

    for (uint32_t t = u0; t < u1; ++t) {
        uint32_t c0 = (t == 0u) ? x_lo : ((x_lo + t * j->tile_w) & ~63u);
        uint32_t c1 = (t + 1u >= j->n_tiles) ? x_hi : ((x_lo + (t + 1u) * j->tile_w) & ~63u);
        if (c0 < x_lo) c0 = x_lo;
        if (c1 > x_hi) c1 = x_hi;
        if (c0 < c1)
            pf_shift_land_col_strip(&j->fr, &j->lo, c0, c1);
    }
}

static void pf_smp_shift_port_chunk(void *user_ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    (void)worker_idx;
    const PfShiftJob *j = (const PfShiftJob *)user_ctx;
    uint32_t r0 = j->row_base + u0;
    uint32_t r1 = j->row_base + u1;
    if (r1 > j->row_end) r1 = j->row_end;
    if (r0 < r1)
        pf_shift_port_row_strip(&j->fr, &j->lo, r0, r1);
}

/* ============================================================================
 * Core Photo Pipeline Integration (Stage 1: S5_PHOTO_FLAG_POST_COMPOSE)
 * ============================================================================ */

static int pdeco_is_active(void) {
    return (s_cfg.style != PF_STYLE_OFF || s_cfg.stamp_fmt > 0 || s_cfg.dust > 0) ? 1 : 0;
}

static void pdeco_format_exif_note(char *out, uint32_t cap) {
    uint32_t pos = 0u;
    if (cap == 0u) return;
    out[0] = '\0';
    switch (s_cfg.style) {
    case PF_STYLE_MODERN:   pf_str_append(out, &pos, cap, "Frame:Modern");   break;
    case PF_STYLE_POLAROID: pf_str_append(out, &pos, cap, "Frame:WhiteMat"); break;
    case PF_STYLE_INSTANT:  pf_str_append(out, &pos, cap, "Frame:Polaroid"); break;
    case PF_STYLE_FILM:     pf_str_append(out, &pos, cap, "Frame:Film");     break;
    default: break;
    }
    if (s_cfg.style == PF_STYLE_OFF && s_cfg.dust > 0) {
        pf_str_append(out, &pos, cap, "Dust");
    }
    if (s_cfg.stamp_fmt > 0) {
        if (pos > 0u) pf_str_append(out, &pos, cap, "+");
        pf_str_append(out, &pos, cap, "TimeStamp");
    }
}

static void pdeco_on_exif(void *ctx, char *out_note, uint32_t cap) {
    (void)ctx;
    pdeco_format_exif_note(out_note, cap);
}

static void pdeco_sync_state(void) {
    int active = pdeco_is_active();
    if (s_api && s_photo_h != S5_PHOTO_INVALID_HANDLE) {
        (void)s_api->photo_set_active(s_photo_h, active);
        s_api->photo_notify_cfg_changed(s_photo_h);
        if (s_api->photo_set_exif) {
            char note[S5_PHOTO_EXIF_NOTE_MAX];
            pdeco_format_exif_note(note, (uint32_t)sizeof(note));
            (void)s_api->photo_set_exif(s_photo_h, note[0] ? note : 0);
        }
    }
    if (s_api && s_hud_h >= 0) {
        int show_hud = (s_hud_guide != 0 && s_cfg.style != PF_STYLE_OFF) ? 1 : 0;
        (void)s_api->ui_set_hud_visible(s_hud_h, show_hud);
    }
}

static void pdeco_on_photo_pass(void *ctx, S5PhotoPass *pass) {
    (void)ctx;
    if (!pass || s_deinited || pass->decimated || !pass->y_va || !pass->c_va)
        return;
    /* Defensive guard: skip 96MP / High-Res extended-geometry JPEGs */
    if (pass->extended_geometry || pass->w > 6144u)
        return;
    if (!pdeco_is_active())
        return;

    uint32_t t0 = s5_prof_tick_ms();

    PfFrame fr;
    fr.y_base   = (uint8_t *)(uintptr_t)pass->y_va;
    fr.c_base   = (int8_t  *)(uintptr_t)pass->c_va;
    fr.w        = pass->w;
    fr.h        = pass->phys_h ? pass->phys_h : pass->h;
    fr.ys       = pass->y_stride;
    fr.cs       = pass->c_stride;
    fr.is_nv16  = pass->is_nv16;
    fr.y_cached = pass->y_cached;
    fr.c_cached = pass->c_cached;
    fr.orient   = (uint8_t)((s_cfg.orient >= 0 && s_cfg.orient < PF_ORIENT_COUNT) ? s_cfg.orient : 0);

    PfLayout lo;
    pf_compute_layout(fr.w, fr.h, s_cfg.style, (int32_t)fr.orient, &lo);

    const S5PhotoExposure *exp = &pass->exposure;
    const char *color_note     = pass->color_note;

    /* Snapshot filter label for UI telemetry */
    {
        uint32_t p = 0u;
        s_last_filter[0] = '\0';
        if (color_note && color_note[0] != '\0')
            pf_str_append(s_last_filter, &p, (uint32_t)sizeof(s_last_filter), color_note);
        else
            pf_str_append(s_last_filter, &p, (uint32_t)sizeof(s_last_filter),
                          pf_photo_style_name(exp->photo_style));
    }

    /* Deterministic per-shot seed from RTC (consistent across main + MPF preview) */
    uint32_t seed = 0x51A7F31Du ^
                    ((uint32_t)exp->year << 16) ^
                    ((uint32_t)exp->month << 12) ^
                    ((uint32_t)exp->day << 7) ^
                    ((uint32_t)exp->hour << 4) ^
                    ((uint32_t)exp->min) ^
                    ((uint32_t)exp->sec * 2654435761u);

    int did_modify = 0;

    /* Fast standalone Quartz Date Stamp path (style==OFF && dust==0):
     * Only clean/invalidate the exact tight physical stamp bounding box (25-100x faster!). */
    int stamp_only = (s_cfg.style == PF_STYLE_OFF && s_cfg.dust == 0 && s_cfg.stamp_fmt > 0);
    if (stamp_only) {
        PfStampBox sbox;
        if (pf_compute_stamp_box(&fr, &lo, exp, s_cfg.stamp_fmt, s_cfg.stamp_size,
                                 &s_stamp_sc, 0, &sbox)) {
            pf_sync_rect_cache(&fr, sbox.px0, sbox.py0, sbox.px1, sbox.py1, 1);
            did_modify = pf_render_quartz_stamp(&fr, &lo, exp, s_cfg.stamp_fmt, s_cfg.stamp_size, &s_stamp_sc);
            if (did_modify) {
                pf_sync_rect_cache(&fr, sbox.px0, sbox.py0, sbox.px1, sbox.py1, 0);
                pass->modified        = 1u;
                pass->touched_partial = 1u;
            }
        }
    } else {
        /* Full frame cache sync before in-place shift + dust + border + stamp */
        pf_sync_rect_cache(&fr, 0u, 0u, fr.w, fr.h, 1);

        /* 1. In-place center-alignment shift ("画心对齐") with 3-Core SMP */
        if (lo.shift > 0u) {
            s_shift_job.fr = fr;
            s_shift_job.lo = lo;
            if (fr.orient == PF_ORIENT_LAND) {
                uint32_t span = fr.w - lo.left - lo.right;
                uint32_t n_tiles = 24u;
                uint32_t tw = ((span / n_tiles) + 63u) & ~63u;
                if (tw < 128u) tw = 128u;
                n_tiles = (span + tw - 1u) / tw;
                s_shift_job.tile_w  = tw;
                s_shift_job.n_tiles = n_tiles;
                if (s_smp_en && fr.h >= 256u && n_tiles >= 3u)
                    s5_smp_pool_run(&s_smp, 1, n_tiles, 1u, 3u, pf_smp_shift_land_chunk, &s_shift_job, 0);
                else
                    pf_shift_land_col_strip(&fr, &lo, lo.left, fr.w - lo.right);
            } else {
                uint32_t r0 = (fr.orient == PF_ORIENT_PORT_R) ? lo.right : lo.left;
                uint32_t r1 = fr.h - ((fr.orient == PF_ORIENT_PORT_R) ? lo.left : lo.right);
                s_shift_job.row_base = r0;
                s_shift_job.row_end  = r1;
                if (s_smp_en && (r1 - r0) >= 64u)
                    s5_smp_pool_run(&s_smp, 1, r1 - r0, 16u, 64u, pf_smp_shift_port_chunk, &s_shift_job, 0);
                else
                    pf_shift_port_row_strip(&fr, &lo, r0, r1);
            }
        }

        /* 2. Surface dust, fine fibers & vintage aging */
        if (s_cfg.dust > 0)
            pf_apply_dust_and_aging(&fr, &lo, s_cfg.dust, seed);

        /* 3. Border / Frame overlay */
        if (s_cfg.style == PF_STYLE_MODERN)
            pf_render_modern(&fr, &lo, exp, color_note, s_cfg.show_filter);
        else if (s_cfg.style == PF_STYLE_POLAROID || s_cfg.style == PF_STYLE_INSTANT)
            pf_render_polaroid_minimal(&fr, &lo, s_cfg.mat_shadow);
        else if (s_cfg.style == PF_STYLE_FILM)
            pf_render_film_border(&fr, &lo, exp, seed);

        /* 4. Optional Quartz Date Stamp (anchored inside inner visible window!) */
        if (s_cfg.stamp_fmt > 0)
            (void)pf_render_quartz_stamp(&fr, &lo, exp, s_cfg.stamp_fmt, s_cfg.stamp_size, &s_stamp_sc);

        pf_sync_rect_cache(&fr, 0u, 0u, fr.w, fr.h, 0);
        did_modify            = 1;
        pass->modified        = 1u;
        pass->touched_partial = (s_cfg.style == PF_STYLE_MODERN) ? 1u : 0u;
    }

    if (pass->set_exif) {
        if (did_modify) {
            char note[S5_PHOTO_EXIF_NOTE_MAX];
            pdeco_format_exif_note(note, (uint32_t)sizeof(note));
            pass->set_exif(pass, note[0] ? note : 0);
        } else {
            pass->set_exif(pass, 0);
        }
    }

    if (did_modify) {
        uint32_t dt = s5_prof_tick_ms() - t0;
        s_hits++;
        if (s_last_w == 0u || (fr.w * fr.h) >= (s_last_w * s_last_h)) {
            s_last_w     = fr.w;
            s_last_h     = fr.h;
            s_last_dt_ms = dt;
        }
    }
}

/* ============================================================================
 * Viewfinder Composition Safety-Frame HUD (api->ui_register_hud, 0 extra hooks)
 * ============================================================================ */

static void pf_hud_hline(int32_t x, int32_t y, int32_t w, uint32_t rgba) {
    if (w <= 0) return;
    s_api->gfx_fill_rrect(x, y + 2, w, 1, 0, PF_HUD_SHADOW);
    s_api->gfx_fill_rrect(x, y,     w, 2, 0, rgba);
}

static void pf_hud_vline(int32_t x, int32_t y, int32_t h, uint32_t rgba) {
    if (h <= 0) return;
    s_api->gfx_fill_rrect(x + 2, y, 1, h, 0, PF_HUD_SHADOW);
    s_api->gfx_fill_rrect(x,     y, 2, h, 0, rgba);
}

static void pf_hud_resolve_viewport(int32_t surf_w, int32_t surf_h,
                                    int32_t *out_vw, int32_t *out_vh) {
    int32_t vw = surf_w;
    int32_t vh = surf_h;
    /* Match Core's verified 05_postboot1 viewport descriptor @ 0x0B352DE8 (LCD 960x640 vs 1024x768) */
    uint32_t mode = s5_mmio_rd32(VA_PB1_OSD_DESC);
    if (mode < 4u) {
        uint32_t entry = VA_PB1_OSD_DESC + 0x0Cu + mode * 0x1Cu;
        int32_t pv_w = (int32_t)s5_mmio_rd32(entry + 0u);
        int32_t pv_h = (int32_t)s5_mmio_rd32(entry + 4u);
        if (pv_w >= 320 && pv_w <= surf_w && pv_h >= 240 && pv_h <= surf_h) {
            vw = pv_w;
            vh = pv_h;
        }
    }
    *out_vw = vw;
    *out_vh = vh;
}

static void pdeco_hud_render(void *ctx, int32_t surf_w, int32_t surf_h) {
    (void)ctx;
    if (!s_api || s_deinited || !s_hud_guide || s_cfg.style == PF_STYLE_OFF)
        return;
    if (s_api->ui_is_open && s_api->ui_is_open())
        return;
    /* Hide in menus, playback, and active video recording */
    if (s_api->is_live_shooting_view && !s_api->is_live_shooting_view())
        return;
    if (*(const volatile uint8_t *)(uintptr_t)VA_OSD_MOVIE_REC == 1u ||
        (*(const volatile uint8_t *)(uintptr_t)VA_OSD_VIDEO_MODE_U8 & 0x04u) != 0u)
        return;

    int32_t vw = 960, vh = 640;
    pf_hud_resolve_viewport(surf_w, surf_h, &vw, &vh);
    if (vw < 160 || vh < 120)
        return;

    /* Compute exact 3:2 active photo rect inside viewport */
    int32_t aw, ah;
    if (vw * 2 <= vh * 3) {
        aw = vw;
        ah = (vw * 2) / 3;
    } else {
        ah = vh;
        aw = (vh * 3) / 2;
    }
    int32_t ax = (vw - aw) / 2;
    int32_t ay = (vh - ah) / 2;

    PfLayout lo;
    pf_compute_layout((uint32_t)aw, (uint32_t)ah, s_cfg.style, s_cfg.orient, &lo);

    /* Because the photo is center-aligned to 画心, the TRUE preserved FOV in the viewfinder
     * is ALWAYS symmetrically centered at (ax + aw/2, ay + ah/2) with dimensions (keep_w, keep_h)! */
    int32_t keep_w = (s_cfg.orient == PF_ORIENT_LAND) ? (int32_t)lo.in_w : (int32_t)lo.in_h;
    int32_t keep_h = (s_cfg.orient == PF_ORIENT_LAND) ? (int32_t)lo.in_h : (int32_t)lo.in_w;
    if (keep_w < 32 || keep_h < 32 || keep_w > aw || keep_h > ah)
        return;

    int32_t kx0 = ax + (aw - keep_w) / 2;
    int32_t ky0 = ay + (ah - keep_h) / 2;
    int32_t kx1 = kx0 + keep_w;
    int32_t ky1 = ky0 + keep_h;

    /* 1. Translucent dark veil over the cropped outer margin bands */
    if (ky0 > ay)
        s_api->gfx_fill_rrect(ax, ay, aw, ky0 - ay, 0, PF_HUD_VEIL);
    if (ay + ah > ky1)
        s_api->gfx_fill_rrect(ax, ky1, aw, (ay + ah) - ky1, 0, PF_HUD_VEIL);
    if (kx0 > ax)
        s_api->gfx_fill_rrect(ax, ky0, kx0 - ax, keep_h, 0, PF_HUD_VEIL);
    if (ax + aw > kx1)
        s_api->gfx_fill_rrect(kx1, ky0, (ax + aw) - kx1, keep_h, 0, PF_HUD_VEIL);

    /* 2. Crisp kept-FOV safety frame outline */
    pf_hud_hline(kx0, ky0,     keep_w, PF_HUD_LINE);
    pf_hud_hline(kx0, ky1 - 2, keep_w, PF_HUD_LINE);
    pf_hud_vline(kx0, ky0,     keep_h, PF_HUD_LINE);
    pf_hud_vline(kx1 - 2, ky0, keep_h, PF_HUD_LINE);

    /* 3. Small Lumix amber indicator tick along the active bottom-bar edge (shows manual orientation!) */
    int32_t tick_len = 56;
    if (s_cfg.orient == PF_ORIENT_LAND) {
        if (tick_len > keep_w / 2) tick_len = keep_w / 2;
        s_api->gfx_fill_rrect(kx0 + (keep_w - tick_len) / 2, ky1 - 3, tick_len, 4, 0, PF_HUD_ACCENT);
    } else if (s_cfg.orient == PF_ORIENT_PORT_R) {
        if (tick_len > keep_h / 2) tick_len = keep_h / 2;
        s_api->gfx_fill_rrect(kx1 - 3, ky0 + (keep_h - tick_len) / 2, 4, tick_len, 0, PF_HUD_ACCENT);
    } else {
        if (tick_len > keep_h / 2) tick_len = keep_h / 2;
        s_api->gfx_fill_rrect(kx0 - 1, ky0 + (keep_h - tick_len) / 2, 4, tick_len, 0, PF_HUD_ACCENT);
    }

    /* 4. Subtle center 画心 crosshair (+) */
    int32_t cx = ax + aw / 2;
    int32_t cy = ay + ah / 2;
    pf_hud_hline(cx - 8, cy - 1, 17, PF_HUD_ACCENT);
    pf_hud_vline(cx - 1, cy - 8, 17, PF_HUD_ACCENT);
}

/* ============================================================================
 * Bilingual i18n Table (ZH / EN — registered via S5_API_REG_TR)
 * ============================================================================ */

static const S5TrEntry k_pdec_tr[] = {
    TRANSLATION("pdec.dust_hi",      S5_LANG_ZH, "重度"),
    TRANSLATION("pdec.dust_hi",      S5_LANG_EN, "Heavy"),
    TRANSLATION("pdec.dust_lo",      S5_LANG_ZH, "轻度"),
    TRANSLATION("pdec.dust_lo",      S5_LANG_EN, "Light"),
    TRANSLATION("pdec.dust_md",      S5_LANG_ZH, "中度"),
    TRANSLATION("pdec.dust_md",      S5_LANG_EN, "Medium"),
    TRANSLATION("pdec.it_dust",      S5_LANG_ZH, "蒙尘做旧"),
    TRANSLATION("pdec.it_dust",      S5_LANG_EN, "Film Dust"),
    TRANSLATION("pdec.it_hud",       S5_LANG_ZH, "取景构图框"),
    TRANSLATION("pdec.it_hud",       S5_LANG_EN, "Frame Guide HUD"),
    TRANSLATION("pdec.it_msh",       S5_LANG_ZH, "白框阴影"),
    TRANSLATION("pdec.it_msh",       S5_LANG_EN, "Mat Shadow"),
    TRANSLATION("pdec.it_orient",    S5_LANG_ZH, "边框方向"),
    TRANSLATION("pdec.it_orient",    S5_LANG_EN, "Orientation"),
    TRANSLATION("pdec.it_smp",       S5_LANG_ZH, "多核SMP加速"),
    TRANSLATION("pdec.it_smp",       S5_LANG_EN, "3-Core SMP"),
    TRANSLATION("pdec.it_stamp",     S5_LANG_ZH, "时间水印"),
    TRANSLATION("pdec.it_stamp",     S5_LANG_EN, "Date Stamp"),
    TRANSLATION("pdec.it_stat",      S5_LANG_ZH, "运行状态"),
    TRANSLATION("pdec.it_stat",      S5_LANG_EN, "Status"),
    TRANSLATION("pdec.it_stsz",      S5_LANG_ZH, "水印大小"),
    TRANSLATION("pdec.it_stsz",      S5_LANG_EN, "Stamp Size"),
    TRANSLATION("pdec.it_style",     S5_LANG_ZH, "边框风格"),
    TRANSLATION("pdec.it_style",     S5_LANG_EN, "Frame Style"),
    TRANSLATION("pdec.off",          S5_LANG_ZH, "关闭"),
    TRANSLATION("pdec.off",          S5_LANG_EN, "Off"),
    TRANSLATION("pdec.or_land",      S5_LANG_ZH, "横屏底边"),
    TRANSLATION("pdec.or_land",      S5_LANG_EN, "Landscape"),
    TRANSLATION("pdec.or_port_l",    S5_LANG_ZH, "竖拍左底 (270度)"),
    TRANSLATION("pdec.or_port_l",    S5_LANG_EN, "Portrait (270 CW)"),
    TRANSLATION("pdec.or_port_r",    S5_LANG_ZH, "竖拍右底 (90度)"),
    TRANSLATION("pdec.or_port_r",    S5_LANG_EN, "Portrait (90 CW)"),
    TRANSLATION("pdec.sh_inset",     S5_LANG_ZH, "向内 (默认)"),
    TRANSLATION("pdec.sh_inset",     S5_LANG_EN, "Inset (Default)"),
    TRANSLATION("pdec.sh_outset",    S5_LANG_ZH, "向外"),
    TRANSLATION("pdec.sh_outset",    S5_LANG_EN, "Outset"),
    TRANSLATION("pdec.st_film",      S5_LANG_ZH, "老式胶片 (35mm)"),
    TRANSLATION("pdec.st_film",      S5_LANG_EN, "35mm Film"),
    TRANSLATION("pdec.st_modern",    S5_LANG_ZH, "现代白底 (LUMIX)"),
    TRANSLATION("pdec.st_modern",    S5_LANG_EN, "Modern (LUMIX)"),
    TRANSLATION("pdec.st_polaroid",  S5_LANG_ZH, "经典拍立得 (下宽)"),
    TRANSLATION("pdec.st_polaroid",  S5_LANG_EN, "Polaroid (Classic)"),
    TRANSLATION("pdec.st_whitemat",  S5_LANG_ZH, "极简白框 (居中)"),
    TRANSLATION("pdec.st_whitemat",  S5_LANG_EN, "White Mat (Center)"),
    TRANSLATION("pdec.stat_hits",    S5_LANG_ZH, "拍:"),
    TRANSLATION("pdec.stat_hits",    S5_LANG_EN, "Shots:"),
    TRANSLATION("pdec.stat_off",     S5_LANG_ZH, "已关闭 (可单开时间水印)"),
    TRANSLATION("pdec.stat_off",     S5_LANG_EN, "Off (Stamp works alone)"),
    TRANSLATION("pdec.stat_ready",   S5_LANG_ZH, "就绪 拍:0张"),
    TRANSLATION("pdec.stat_ready",   S5_LANG_EN, "Ready (0 shots)"),
    TRANSLATION("pdec.sz_lg",        S5_LANG_ZH, "大"),
    TRANSLATION("pdec.sz_lg",        S5_LANG_EN, "Large"),
    TRANSLATION("pdec.sz_md",        S5_LANG_ZH, "中"),
    TRANSLATION("pdec.sz_md",        S5_LANG_EN, "Medium"),
    TRANSLATION("pdec.sz_sm",        S5_LANG_ZH, "小"),
    TRANSLATION("pdec.sz_sm",        S5_LANG_EN, "Small"),
    TRANSLATION("pdec.tab",          S5_LANG_ZH, "相框水印"),
    TRANSLATION("pdec.tab",          S5_LANG_EN, "Photo Frame"),
};

/* ============================================================================
 * Declarative Luminol UI Callbacks
 * ============================================================================ */

static const char *const STYLE_LABELS[PF_STYLE_COUNT] = {
    "pdec.off",
    "pdec.st_modern",
    "pdec.st_whitemat",
    "pdec.st_polaroid",
    "pdec.st_film",
};

static const char *const ORIENT_LABELS[PF_ORIENT_COUNT] = {
    "pdec.or_land",
    "pdec.or_port_r",
    "pdec.or_port_l",
};

static const char *const DUST_LABELS[4] = {
    "pdec.off",
    "pdec.dust_lo",
    "pdec.dust_md",
    "pdec.dust_hi",
};

static const char *const STAMP_SIZE_LABELS[3] = {
    "pdec.sz_sm",
    "pdec.sz_md",
    "pdec.sz_lg",
};

static const char *const MAT_SHADOW_LABELS[PF_SHADOW_COUNT] = {
    "pdec.sh_inset",
    "pdec.sh_outset",
    "pdec.off",
};

static int32_t get_i32(void *ctx) { return *(int32_t *)ctx; }
static int is_stamp_visible(void *ctx) { (void)ctx; return (s_cfg.stamp_fmt > 0) ? 1 : 0; }
static int is_frame_visible(void *ctx) { (void)ctx; return (s_cfg.style != PF_STYLE_OFF) ? 1 : 0; }
static int is_polaroid_visible(void *ctx) {
    (void)ctx;
    return (s_cfg.style == PF_STYLE_POLAROID || s_cfg.style == PF_STYLE_INSTANT) ? 1 : 0;
}

static void set_style(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v >= PF_STYLE_COUNT) v = PF_STYLE_COUNT - 1;
    int32_t prev = s_cfg.style;
    s_cfg.style = v;
    /* Auto-enable subtle dust when switching into Vintage 35mm Film if dust was off */
    if (v == PF_STYLE_FILM && prev != PF_STYLE_FILM && s_cfg.dust == 0)
        s_cfg.dust = 2;
    else if (v != PF_STYLE_FILM && prev == PF_STYLE_FILM)
        s_cfg.dust = 0;
    pdeco_sync_state();
}

static void set_orient(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v >= PF_ORIENT_COUNT) v = PF_ORIENT_COUNT - 1;
    s_cfg.orient = v;
    pdeco_sync_state();
}

static void set_dust(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 3) v = 3;
    s_cfg.dust = v;
    pdeco_sync_state();
}

static void set_stamp_fmt(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 6) v = 6;
    s_cfg.stamp_fmt = v;
    pdeco_sync_state();
}

static void format_stamp_fmt(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    if (s_cfg.stamp_fmt <= 0) {
        uint32_t p = 0u;
        pf_str_append(buf, &p, max_len, S5_API_TR(s_api, "pdec.off"));
        return;
    }
    S5PhotoExposure exp;
    s5_memzero(&exp, sizeof(exp));
    if (s_api && s_api->photo_get_exposure)
        (void)s_api->photo_get_exposure(&exp);
    (void)pf_format_quartz_text(s_cfg.stamp_fmt, &exp, buf, max_len);
}

static void set_stamp_size(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 2) v = 2;
    s_cfg.stamp_size = v;
    pdeco_sync_state();
}

static void set_hud_guide(void *ctx, int32_t v) {
    (void)ctx;
    s_hud_guide = v ? 1 : 0;
    pdeco_sync_state();
}

static void set_mat_shadow(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v >= PF_SHADOW_COUNT) v = PF_SHADOW_COUNT - 1;
    s_cfg.mat_shadow = v;
    pdeco_sync_state();
}

static void set_smp_en(void *ctx, int32_t v) {
    (void)ctx;
    s_smp_en = v ? 1 : 0;
}

static void format_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (max_len == 0u) return;
    buf[0] = '\0';

    if (!pdeco_is_active()) {
        S5PhotoExposure exp;
        s5_memzero(&exp, sizeof(exp));
        if (s_api && s_api->photo_get_exposure)
            (void)s_api->photo_get_exposure(&exp);
        char ex[40];
        pf_format_exposure_line(&exp, ex, (uint32_t)sizeof(ex));
        if (ex[0] != '\0')
            pf_str_append(buf, &pos, max_len, ex);
        else
            pf_str_append(buf, &pos, max_len, S5_API_TR(s_api, "pdec.stat_off"));
        return;
    }

    if (s_hits > 0u) {
        pf_str_append(buf, &pos, max_len, S5_API_TR(s_api, "pdec.stat_hits"));
        pf_str_u32(buf, &pos, max_len, s_hits);
        pf_str_append(buf, &pos, max_len, " ");
        pf_str_u32(buf, &pos, max_len, s_last_dt_ms);
        pf_str_append(buf, &pos, max_len, "ms");
        if (s_last_filter[0] != '\0') {
            pf_str_append(buf, &pos, max_len, " ");
            pf_str_append(buf, &pos, max_len, s_last_filter);
        }
    } else {
        S5PhotoExposure exp;
        s5_memzero(&exp, sizeof(exp));
        if (s_api && s_api->photo_get_exposure)
            (void)s_api->photo_get_exposure(&exp);
        char ex[40];
        pf_format_exposure_line(&exp, ex, (uint32_t)sizeof(ex));
        if (ex[0] != '\0')
            pf_str_append(buf, &pos, max_len, ex);
        else
            pf_str_append(buf, &pos, max_len, S5_API_TR(s_api, "pdec.stat_ready"));
    }
}

/* ============================================================================
 * ABI v3 (S5P3) 3-Stage Fast-Boot Lifecycle & Entry
 * ============================================================================ */

static void pdeco_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinited          = 1u;
    s_smp.shutting_down = 1u;
    s_smp.running       = 0u;
    s5_dsb_sy();

    if (reason == S5_DEINIT_POWER_OFF) {
        /* Pure-RAM 0 ms teardown: zero blocking sleeps, zero SD I/O */
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
        s_hud_h   = S5_UI_INVALID_HANDLE;
        return;
    }

    /* Full hot-unload cleanup: unregister photo/HUD & drain SMP workers cleanly */
    if (s_api && s_photo_h != S5_PHOTO_INVALID_HANDLE) {
        (void)s_api->photo_unregister(s_photo_h);
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
    }
    if (s_api && s_hud_h >= 0) {
        (void)s_api->ui_set_hud_visible(s_hud_h, 0);
        s_hud_h = S5_UI_INVALID_HANDLE;
    }
    (void)s5_smp_pool_shutdown(&s_smp, s_api);
}

static void pdeco_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (!s_deinited)
        pdeco_sync_state();
}

static int pdeco_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    /* Require S5_SVC_PHOTO v2 (provides S5PhotoPass.exposure/color_note + photo_get_exposure) */
    if (!ctx->query_service || !ctx->query_service(S5_SVC_PHOTO, 2u))
        return -2;
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -2;

    const S5CoreApi *api = &s_api_store;
    if (!api->photo_register || !api->photo_get_exposure || !api->ui_add_l1_tab)
        return -2;

    s_api            = api;
    s_deinited       = 0u;
    s_last_filter[0] = '\0';

    /* Initialize 3-Core SMP transient worker pool (pri 222 bg band, zero idle CPU) */
    s5_smp_pool_init(&s_smp, s_w_stk[0], (uint32_t)sizeof(s_w_stk[0]), S5_SMP_BG_WORKER_PRI);

    /* Register Post-Compose stage photo effect (ALWAYS runs after lut17/spktr on full !decimated frames) */
    static const S5PhotoEffectSpec photo_spec = {
        .plugin_fourcc = FOURCC_PDEC,
        .flags         = S5_PHOTO_FLAG_POST_COMPOSE | S5_PHOTO_FLAG_NV12,
        .min_w         = 1024u,
        .min_h         = 512u,
        .ctx           = 0,
        .process       = pdeco_on_photo_pass,
        .on_exif       = pdeco_on_exif,
    };
    s_photo_h = api->photo_register(&photo_spec);
    if (s_photo_h == S5_PHOTO_INVALID_HANDLE)
        return -3;

    /* Register Viewfinder Composition Safety-Frame HUD */
    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_PDEC,
        .name          = "PDecoGuide",
        .refresh_ms    = 0u,
        .ctx           = 0,
        .on_render     = pdeco_hud_render,
        .on_key        = 0,
    };
    s_hud_h = api->ui_register_hud(&hud_spec);

    /* Register ZH/EN i18n translations (auto-unregistered on hot-unload) */
    S5_API_REG_TR(api, k_pdec_tr);

    /* Register Luminol L1 Tab ("相框水印" / "Photo Frame") */
    S5UiHandle l1 = api->ui_add_l1_tab("pdec.tab", FOURCC_PDEC);
    if (l1 < 0)
        return -4;

    static const S5UiItemSpec it_style = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 1u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "pdec.it_style",
        .enum_labels = STYLE_LABELS, .enum_count = PF_STYLE_COUNT,
        .ctx = &s_cfg.style, .get_val = get_i32, .set_val = set_style,
    };
    static const S5UiItemSpec it_orient = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 2u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "pdec.it_orient",
        .enum_labels = ORIENT_LABELS, .enum_count = PF_ORIENT_COUNT,
        .ctx = &s_cfg.orient, .get_val = get_i32, .set_val = set_orient,
    };
    static const S5UiItemSpec it_dust = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 3u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "pdec.it_dust",
        .enum_labels = DUST_LABELS, .enum_count = 4u,
        .ctx = &s_cfg.dust, .get_val = get_i32, .set_val = set_dust,
    };
    static const S5UiItemSpec it_stamp = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 4u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
        .refresh_ms = 1000u,
        .label = "pdec.it_stamp",
        .int_min = 0, .int_max = 6, .int_step = 1, .int_fast_step = 1,
        .ctx = &s_cfg.stamp_fmt, .get_val = get_i32, .set_val = set_stamp_fmt,
        .format_val = format_stamp_fmt,
    };
    static const S5UiItemSpec it_stsz = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 5u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "pdec.it_stsz",
        .enum_labels = STAMP_SIZE_LABELS, .enum_count = 3u,
        .ctx = &s_cfg.stamp_size, .get_val = get_i32, .set_val = set_stamp_size,
        .is_visible = is_stamp_visible,
    };
    static const S5UiItemSpec it_hud = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 6u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "pdec.it_hud",
        .ctx = &s_hud_guide, .get_val = get_i32, .set_val = set_hud_guide,
        .is_visible = is_frame_visible,
    };
    static const S5UiItemSpec it_msh = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 7u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "pdec.it_msh",
        .enum_labels = MAT_SHADOW_LABELS, .enum_count = PF_SHADOW_COUNT,
        .ctx = &s_cfg.mat_shadow, .get_val = get_i32, .set_val = set_mat_shadow,
        .is_visible = is_polaroid_visible,
    };
    static const S5UiItemSpec it_smp = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 8u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "pdec.it_smp",
        .ctx = &s_smp_en, .get_val = get_i32, .set_val = set_smp_en,
    };
    static const S5UiItemSpec it_stat = {
        .plugin_fourcc = FOURCC_PDEC, .item_id = 9u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
        .label = "pdec.it_stat",
        .format_val = format_status,
    };

    if (api->ui_register_item(l1, &it_style)  < 0) return -10;
    if (api->ui_register_item(l1, &it_orient) < 0) return -11;
    if (api->ui_register_item(l1, &it_dust)   < 0) return -12;
    if (api->ui_register_item(l1, &it_stamp)  < 0) return -13;
    if (api->ui_register_item(l1, &it_stsz)   < 0) return -14;
    if (api->ui_register_item(l1, &it_hud)    < 0) return -15;
    if (api->ui_register_item(l1, &it_msh)    < 0) return -16;
    if (api->ui_register_item(l1, &it_smp)    < 0) return -17;
    if (api->ui_register_item(l1, &it_stat)   < 0) return -18;

    pdeco_sync_state();
    S5_API_LOG(api, "[pdeco] initialized (ABI v3 S5P3 + POST_COMPOSE + LUMIX/WhiteMat/Polaroid/Film + Stamp + HUD)\n");
    return 0;
}

static const S5PluginDesc g_pdeco_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "pdeco",
    .flags           = 0u,
    .on_register     = pdeco_on_register,
    .on_config_ready = pdeco_on_config_ready,
    .on_deinit       = pdeco_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_pdeco_desc;
}
