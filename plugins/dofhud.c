/* DOF HUD (Depth-of-Field Scale) Plugin: dofhud.s5p (strict FAT32 8.3)
 *
 * A safe, display-only depth-of-field assistant for the DC-S5 / DC-S5D:
 *   - Reads the live lens focus distance (mm) and the applied aperture (APEX Q8).
 *   - Lets the user enter the lens focal length (the one value not exposed in a
 *     verified CPU-readable status block yet).
 *   - Computes hyperfocal / near / far limits with the standard thin-lens DOF
 *     equations and draws a compact log/diopter scale on the viewfinder HUD:
 *
 *        近 (red)  |  in-focus (green)  |  far (blue)
 *                   ^ current focus
 *
 * Safety:
 *   - Pure display layer (ui_register_hud). No encoder, record, SD, NAND, EEPROM
 *     or sensor writes. Nothing is burned into the recorded video.
 *   - Zero firmware hooks, zero libm, stack well under 1 KiB, .bss under 1 KiB.
 *   - 10 Hz refresh, hidden in playback/menu/Luminol panel.
 *
 * Verified MC801 V2.90 addresses reused from the shipped flash.s5p plugin:
 *   0x08B46B54  u32  lens focus distance in mm (0 / <50 = unavailable,
 *                    >=0xFFFF = infinity, matching flash.s5p semantics)
 *   0x08B44746  i16  applied aperture Av in APEX Q8 (256 = one stop)
 *   0x08B44272  i16  selected aperture fallback (+0x08 = sl_av)
 *   0x08AA0CA7  u8   live-view / playback mode
 *   0x0B392E90  OSD state block (clean-live-view gate)
 *   0x0B392E98  u16  OSD screen id (0x1001 = live view)
 *
 * DFD focus map (read-only probe 2026-12-12, verified on DC-S5 V2.90):
 *   0x08B317F8  24 cells/row x 30 raw rows, 2 bytes/cell, 48-byte stride.
 *               Rows are stored twice (take even raw rows -> 15 native rows).
 *               Each cell is 0..31; 0x1F = no DFD output (low texture or
 *               stopped-down aperture).  The map is produced by the camera's
 *               DFD engine while AF runs and is an absolute log-depth code:
 *
 *                   code = 8 + ~4.5 * log2(object_distance / focus_distance)
 *
 *               so code 8 = current focus plane, <8 = nearer, >8 = farther.
 *               This lets the HUD paint a Sony-style focus map: red = nearer
 *               than the focus plane, green = in focus, blue = farther.
 *               The HUD renders a denoised 2x bilinear grid (48 x 30) with a
 *               five-level colour ramp and 2-D rectangle merging, so it stays
 *               cheap on the Cortex-A7.
 */

#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_DOFH                 0x48464F44u /* "DOFH" */

#define VA_VA_MODE_U8               0x08AA0CA7u /* 1=LV/Rec, 2=Playback */
#define VA_OSD_STATE_BASE           0x0B392E90u
#define VA_OSD_SCREEN_ID            0x0B392E98u /* 0x1001=LiveView */
#define VA_ACT_AE_BASE              0x08B44746u /* +0: act_av (i16, APEX Q8) */
#define VA_SL_AE_BASE               0x08B44272u /* +8: sl_av (i16, APEX Q8) */
#define VA_FOCUS_DIST               0x08B46B54u /* u32 focus distance in mm */
#define VA_LENS_FOCAL_MM            0x08B46BCEu /* u16 lens focal length in mm */
#define VA_LENS_FOCAL_X10           0x08B46BD4u /* u16 lens focal length * 10 (0.1 mm) */

/* DFD depth map (see file header). Native 24 x 15 cells; the raw array stores
 * every cell twice and every row twice, so read byte (r*2, c*2).
 * The HUD renders it on a 2x bilinear grid (48 x 30) so 40 px cell edges
 * become 20 px steps; the underlying data is still 24 x 15. */
#define VA_DFD_MAP_BASE             0x08B317F8u
#define DOF_FMAP_W                  24
#define DOF_FMAP_H                  15
#define DOF_FMAP_STRIDE             48u
#define DOF_FMAP_ANCHOR             8          /* code 8 = current focus plane */
#define DOF_FMAP_INVALID            0x1Fu
#define DOF_FMAP_UP                 2
#define DOF_FMAP_OW                 (DOF_FMAP_W * DOF_FMAP_UP) /* 48 */
#define DOF_FMAP_OH                 (DOF_FMAP_H * DOF_FMAP_UP) /* 30 */
#define DOF_FMAP_MAX_RECTS          260        /* fall back to 3 bands above this */
#define DOF_FMAP_HARD_RECTS         900        /* worst case: skip map, keep panel */

#define DOF_DIST_INVALID            (-2)       /* distinct from 0xFFFFFFFF infinity */
#define DOF_DIST_INF                0xFFFFFFFFu
#define DOF_DIST_INF_MM             0xFFFFu   /* flash.s5p clamps >= 65.5 m to infinity */
#define DOF_MIN_DIST_MM             200u      /* left edge of the scale: 0.2 m */
#define DOF_APEX_INVALID            ((int32_t)-32768)

#define DOF_COC_STANDARD_MM         0.03f     /* full-frame video */
#define DOF_COC_STRICT_MM           0.02f     /* stricter 4K / high-res */

/* RGBA8 is 0xRRGGBBAA on the Luminol HUD surface. */
#define DOF_RGBA_PANEL              0x060A0E00u /* alpha filled at runtime */
#define DOF_RGBA_BORDER             0xA6B8CC66u
#define DOF_RGBA_SHADOW             0x00000080u
#define DOF_RGBA_BAR_BG             0x1A2028C0u
#define DOF_RGBA_NEAR               0xE04040D0u
#define DOF_RGBA_IN_FOCUS           0x40D060D0u
#define DOF_RGBA_FAR                0x4080E0D0u
#define DOF_RGBA_MARKER             0xFFFFFFF0u
#define DOF_RGBA_MARKER_EDGE        0x000000A0u

typedef struct {
    int16_t av_q8;
    uint16_t f_x10;
} DofApertureRow;

/* Standard 1/3-stop aperture ladder. APEX Av = 2*log2(N), Q8. */
static const DofApertureRow k_dof_apertures[] = {
    {    0,  10 }, /* f/1.0  */
    {   85,  11 }, /* f/1.1  */
    {  171,  12 }, /* f/1.2  */
    {  256,  14 }, /* f/1.4  */
    {  341,  16 }, /* f/1.6  */
    {  427,  18 }, /* f/1.8  */
    {  512,  20 }, /* f/2.0  */
    {  598,  22 }, /* f/2.2  */
    {  683,  25 }, /* f/2.5  */
    {  768,  28 }, /* f/2.8  */
    {  854,  32 }, /* f/3.2  */
    {  939,  35 }, /* f/3.5  */
    { 1024,  40 }, /* f/4.0  */
    { 1110,  45 }, /* f/4.5  */
    { 1195,  50 }, /* f/5.0  */
    { 1280,  56 }, /* f/5.6  */
    { 1366,  63 }, /* f/6.3  */
    { 1451,  71 }, /* f/7.1  */
    { 1536,  80 }, /* f/8.0  */
    { 1622,  90 }, /* f/9.0  */
    { 1707, 100 }, /* f/10   */
    { 1792, 110 }, /* f/11   */
    { 1878, 130 }, /* f/13   */
    { 1963, 140 }, /* f/14   */
    { 2048, 160 }, /* f/16   */
    { 2134, 180 }, /* f/18   */
    { 2219, 200 }, /* f/20   */
    { 2304, 220 }, /* f/22   */
};

typedef struct {
    uint32_t focus_mm;    /* DOF_DIST_INVALID or DOF_DIST_INF allowed */
    int32_t  focal_x10;   /* effective focal length * 10 (0.1 mm) */
    int32_t  ap_x10;      /* aperture * 10, 0 = unavailable */
    float    near_mm;
    float    far_mm;
    uint8_t  focus_inf;
    uint8_t  valid;
} DofResult;

static const S5SysSvc *s_sys = 0;
static const S5UiSvc  *s_ui  = 0;
static S5UiHandle      s_hud_handle = S5_UI_INVALID_HANDLE;
static int32_t         s_enabled    = 1;
static int32_t         s_coc_mode   = 0; /* 0=0.03 mm standard, 1=0.02 mm strict */
static int32_t         s_units      = 0; /* 0=meters, 1=feet */
static int32_t         s_position   = 0; /* 0=bottom, 1=top */
static int32_t         s_bg_alpha   = 55;
static int32_t         s_center     = 1; /* center DOF zone overlay */
static int32_t         s_fmap       = 1; /* DFD focus map overlay */
static int32_t         s_fmap_mode  = 0; /* 0=five-band, 1=in-focus only */
static int32_t         s_fmap_alpha = 60;
static int32_t         s_fmap_anchor = DOF_FMAP_ANCHOR;
static int32_t         s_fmap_tol    = 1;
static int32_t         s_fmap_fine   = 1; /* 2x bilinear grid */
static uint8_t         s_deinited   = 0u;
/* Focus-map filters: raw snapshot, smoothed 24x15, 48x30 Q3 render grid and
 * band ids. 360 + 360 + 1440 + 1440 = 3,600 B, well inside the 64 KiB .bss. */
static uint8_t         s_fmap_raw[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_fmap_smooth[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_fmap_out[DOF_FMAP_OW * DOF_FMAP_OH];
static uint8_t         s_fmap_band[DOF_FMAP_OW * DOF_FMAP_OH];
static uint8_t         s_fmap_done[DOF_FMAP_OW * DOF_FMAP_OH];
static uint8_t         s_fmap_init;

static int32_t dof_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int32_t dof_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static uint8_t dof_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static int32_t dof_read_av_q8(void) {
    int32_t av = (int32_t)*(const volatile int16_t *)(uintptr_t)VA_ACT_AE_BASE;
    if (av >= 0 && av <= 3000) return av;

    av = (int32_t)*(const volatile int16_t *)(uintptr_t)(VA_SL_AE_BASE + 0x08u);
    if (av > 0 && av <= 3000) return av;

    return DOF_APEX_INVALID;
}

static int32_t dof_read_focus_mm(void) {
    int32_t raw = *(const volatile int32_t *)(uintptr_t)VA_FOCUS_DIST;
    if (raw < 50) return DOF_DIST_INVALID;
    if (raw >= (int32_t)DOF_DIST_INF_MM) return (int32_t)DOF_DIST_INF;
    return raw;
}

/* The live lens status block reports both whole-mm and 0.1-mm focal length.
 * Verified on Samyang 35-150: 35 mm -> 35 / 350, 150 mm -> 150 / 1500. */
static int32_t dof_read_lens_focal_x10(void) {
    uint16_t x10 = s5_mmio_rd16(VA_LENS_FOCAL_X10);
    if (x10 >= 50u && x10 <= 20000u) return (int32_t)x10;

    uint16_t mm = s5_mmio_rd16(VA_LENS_FOCAL_MM);
    if (mm >= 5u && mm <= 2000u) return (int32_t)mm * 10;

    return 0;
}

/* Auto-only focal: never use a manual value. If the lens does not report,
 * the HUD shows "--mm" and suppresses DOF rather than guessing. */
static int32_t dof_effective_focal_x10(void) {
    return dof_read_lens_focal_x10();
}

static int32_t dof_ap_x10_from_q8(int32_t av_q8) {
    if (av_q8 == DOF_APEX_INVALID) return 0;

    int32_t best = 0;
    int32_t best_d = 0x7FFFFFFF;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_dof_apertures) / sizeof(k_dof_apertures[0])); ++i) {
        int32_t d = (int32_t)k_dof_apertures[i].av_q8 - av_q8;
        if (d < 0) d = -d;
        if (d < best_d) {
            best_d = d;
            best = (int32_t)k_dof_apertures[i].f_x10;
        }
    }
    return best;
}

static void dof_calc(DofResult *out) {
    out->focus_mm  = (uint32_t)dof_read_focus_mm();
    out->focal_x10 = dof_effective_focal_x10();
    out->ap_x10    = dof_ap_x10_from_q8(dof_read_av_q8());
    out->near_mm   = 0.0f;
    out->far_mm    = 0.0f;
    out->focus_inf = (out->focus_mm == DOF_DIST_INF) ? 1u : 0u;
    out->valid     = 0u;

    if (out->focus_mm == (uint32_t)DOF_DIST_INVALID || out->ap_x10 <= 0 || out->focal_x10 <= 0)
        return;

    float f = (float)out->focal_x10 * 0.1f;
    float n = (float)out->ap_x10 * 0.1f;
    float c = (s_coc_mode == 1) ? DOF_COC_STRICT_MM : DOF_COC_STANDARD_MM;
    float h = (f * f) / (n * c) + f;

    if (out->focus_inf) {
        out->near_mm = h;
        out->far_mm  = (float)DOF_DIST_INF;
    } else {
        float s = (float)out->focus_mm;
        float den_near = h + s - 2.0f * f;
        out->near_mm = (den_near > 1.0f) ? (s * (h - f) / den_near) : s;

        if (h > s + 0.5f) {
            out->far_mm = s * (h - f) / (h - s);
        } else {
            out->far_mm = (float)DOF_DIST_INF;
        }
        if (out->near_mm < 1.0f) out->near_mm = 1.0f;
        if (out->far_mm < out->near_mm) out->far_mm = out->near_mm;
    }
    out->valid = 1u;
}

static void dof_append_pad2(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    if (v < 10u) s5_str_append_ch(buf, pos, cap, '0');
    s5_str_append_u32(buf, pos, cap, v);
}

static void dof_fmt_dist(float mm_f, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    if (mm_f <= 0.0f) {
        s5_str_append(buf, &pos, cap, "N/A");
        return;
    }
    if (mm_f >= 999999.0f) {
        /* HUD text goes through the FDL vector font, which is ASCII-only:
         * U+221E renders as a tofu box on the real camera. */
        s5_str_append(buf, &pos, cap, "INF");
        return;
    }

    uint32_t mm = (uint32_t)(mm_f + 0.5f);
    if (mm == 0u) mm = 1u;

    if (s_units == 0) {
        if (mm < 100000u) {
            uint32_t mm10 = (mm + 5u) / 10u; /* round to 1 cm */
            uint32_t whole = mm10 / 100u;
            uint32_t frac  = mm10 % 100u;
            s5_str_append_u32(buf, &pos, cap, whole);
            s5_str_append_ch(buf, &pos, cap, '.');
            dof_append_pad2(buf, &pos, cap, frac);
            s5_str_append(buf, &pos, cap, "m");
        } else {
            s5_str_append_u32(buf, &pos, cap, (mm + 500u) / 1000u);
            s5_str_append(buf, &pos, cap, "m");
        }
    } else {
        uint32_t ft100 = (mm * 1000u + 1524u) / 3048u;
        if (ft100 < 10000u) {
            uint32_t whole = ft100 / 100u;
            uint32_t frac  = ft100 % 100u;
            s5_str_append_u32(buf, &pos, cap, whole);
            s5_str_append_ch(buf, &pos, cap, '.');
            dof_append_pad2(buf, &pos, cap, frac);
            s5_str_append(buf, &pos, cap, "ft");
        } else {
            s5_str_append_u32(buf, &pos, cap, ft100 / 100u);
            s5_str_append(buf, &pos, cap, "ft");
        }
    }
}

static void dof_fmt_aperture(int32_t ap_x10, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    if (!buf || cap < 4u) return;
    buf[0] = '\0';
    if (ap_x10 <= 0) {
        s5_str_append(buf, &pos, cap, "N?");
        return;
    }
    s5_str_append(buf, &pos, cap, "N");
    s5_str_append_u32(buf, &pos, cap, (uint32_t)(ap_x10 / 10));
    uint32_t frac = (uint32_t)(ap_x10 % 10);
    if (frac != 0u) {
        s5_str_append_ch(buf, &pos, cap, '.');
        s5_str_append_u32(buf, &pos, cap, frac);
    }
}

static void dof_fmt_focal(int32_t focal_x10, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    if (!buf || cap < 4u) return;
    buf[0] = '\0';
    if (focal_x10 <= 0) {
        s5_str_append(buf, &pos, cap, "--");
        return;
    }
    s5_str_append_u32(buf, &pos, cap, (uint32_t)(focal_x10 / 10));
    uint32_t frac = (uint32_t)(focal_x10 % 10);
    if (frac != 0u) {
        s5_str_append_ch(buf, &pos, cap, '.');
        s5_str_append_u32(buf, &pos, cap, frac);
    }
}

static int dof_is_clean_live_view(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open()) return 0;
    if (dof_rd8(VA_VA_MODE_U8) == 2u) return 0;
    if (s5_mmio_rd16(VA_OSD_SCREEN_ID) != 0x1001u) return 0;
    if (dof_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        dof_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        dof_rd8(VA_OSD_STATE_BASE + 2u) != 0u) return 0;
    if (s5_mmio_rd16(VA_OSD_STATE_BASE + 4u) != 0u) return 0;
    if (dof_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        dof_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u) return 0;
    return 1;
}

/* Keep the near/far band readable even for very shallow DOF: show a window
 * that is 5x the DOF width, centered on the near/far band. Red is the closer
 * 2x band, green is the actual DOF, blue is the farther 2x band. */
static void dof_window(const DofResult *r, float *lo, float *hi) {
    *lo = (float)DOF_MIN_DIST_MM;
    *hi = 10000.0f;
    if (!r->valid) return;

    float near = r->near_mm;
    float far  = r->far_mm;
    float span;
    if (far >= 999999.0f) {
        span = (near > 200.0f) ? (near * 0.25f) : 100.0f;
        *lo = near - 2.0f * span;
        *hi = near + 4.0f * span; /* far=infinity, green reaches the right edge */
    } else {
        span = far - near;
        if (span < 1.0f) span = 1.0f;
        *lo = near - 2.0f * span;
        *hi = far  + 2.0f * span;
    }
    if (*lo < 100.0f) *lo = 100.0f;
    if (*hi <= *lo + 1.0f) *hi = *lo + 100.0f;
}

static int32_t dof_scale_x(float mm_f, float lo, float hi, int32_t bar_x, int32_t bar_w) {
    if (bar_w <= 1 || hi <= lo) return bar_x;
    float unit = (mm_f - lo) / (hi - lo);
    if (unit < 0.0f) unit = 0.0f;
    if (unit > 1.0f) unit = 1.0f;
    return bar_x + (int32_t)(unit * (float)(bar_w - 1) + 0.5f);
}

/* Center DOF-zone legend. This is deliberately a distance-zone gauge, not a
 * per-pixel scene-depth map: it shows the three optical ranges around the
 * current focus plane without pretending to know where objects are. */
static void dof_draw_center_zones(const DofResult *r, const char *near_s,
                                  const char *far_s, int32_t vp_w, int32_t vp_h) {
    if (!s_center || !s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text)
        return;

    int32_t w = (vp_w * 3) / 5;
    if (w > 360) w = 360;
    if (w < 220) w = 220;
    int32_t h = 104;
    int32_t x = (vp_w - w) / 2;
    int32_t y = (vp_h - h) / 2;
    if (x < 4) x = 4;
    if (y < 4) y = 4;

    uint32_t bg = 0x060A0E00u | 40u;
    s_ui->gfx_fill_rrect(x + 2, y + 3, w, h, 8, DOF_RGBA_SHADOW);
    s_ui->gfx_fill_rrect(x, y, w, h, 8, bg);
    s_ui->gfx_fill_rrect(x, y, w, 1, 0, DOF_RGBA_BORDER);
    s_ui->gfx_fill_rrect(x, y + h - 1, w, 1, 0, DOF_RGBA_BORDER);
    s_ui->gfx_fill_rrect(x, y, 1, h, 0, DOF_RGBA_BORDER);
    s_ui->gfx_fill_rrect(x + w - 1, y, 1, h, 0, DOF_RGBA_BORDER);

    s_ui->gfx_draw_text(x + 12, y + 5, 1u, S5_UI_COL_WHITE, "DOF ZONES");

    int32_t bx = x + 14;
    int32_t by = y + 28;
    int32_t bw = w - 28;
    int32_t bh = 34;
    int32_t w1 = (bw * 30) / 100;
    int32_t w2 = (bw * 40) / 100;
    int32_t w3 = bw - w1 - w2;

    if (r->valid) {
        s_ui->gfx_fill_rrect(bx, by, w1, bh, 3, 0xE04040B0u);
        s_ui->gfx_fill_rrect(bx + w1, by, w2, bh, 0, 0x40D060B0u);
        s_ui->gfx_fill_rrect(bx + w1 + w2, by, w3, bh, 3, 0x4080E0B0u);

        int32_t cx = bx + w1 + w2 / 2;
        /* Tick below the band, so it never cuts through the DOF label. */
        s_ui->gfx_fill_rrect(cx - 1, by + bh - 4, 3, 10, 1, DOF_RGBA_MARKER_EDGE);
        s_ui->gfx_fill_rrect(cx, by + bh - 4, 1, 10, 0, DOF_RGBA_MARKER);
    } else {
        s_ui->gfx_fill_rrect(bx, by, bw, bh, 3, 0x70788080u);
    }

    s_ui->gfx_draw_text(bx + (w1 / 2) - 16, by + 9, 1u, S5_UI_COL_WHITE, "NEAR");
    s_ui->gfx_draw_text(bx + w1 + (w2 / 2) - 12, by + 9, 1u, S5_UI_COL_WHITE, "DOF");
    s_ui->gfx_draw_text(bx + w1 + w2 + (w3 / 2) - 11, by + 7, 1u, S5_UI_COL_WHITE, "FAR");

    s_ui->gfx_draw_text(bx, y + 72, 1u, S5_UI_COL_RED, near_s);
    int32_t tw = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(1u, far_s) : 0;
    if (tw <= 0) tw = 40;
    s_ui->gfx_draw_text(bx + bw - tw, y + 72, 1u, S5_UI_COL_CYAN, far_s);
}

/* Sony-style DFD focus map.
 *
 * Native data is 24 x 15 codes where 8 is the current focus plane and 0x1F
 * means "no DFD output". The HUD renders that on a 2x bilinear grid (48 x 30)
 * so cell edges are 20 px instead of 40 px, and classifies each grid cell into
 * five bands so the map shows depth gradient, not three hard blocks:
 *
 *   band 1  deep near  (red)
 *   band 2  near edge   (orange)
 *   band 3  in focus    (green)
 *   band 4  far edge    (light blue)
 *   band 5  deep far    (blue)
 *   band 0  no DFD      (not drawn)
 *
 * Flicker control: 3x3 median on the native grid (kills isolated cells) plus a
 * 3:1 temporal IIR.
 * Draw cost control, in order:
 *   - greedy 2-D rectangle merge (one rect per same-band area);
 *   - if that needs more than DOF_FMAP_MAX_RECTS, collapse to three bands;
 *   - if still too many, fall back to per-row runs;
 *   - if even that exceeds DOF_FMAP_HARD_RECTS, skip the map for this frame.
 * Worst case stays well inside the Core's 4 ms heartbeat budget. */

static uint8_t dof_fmap_median3(int32_t r, int32_t c) {
    uint8_t v[9];
    uint32_t n = 0u;

    for (int32_t dr = -1; dr <= 1; ++dr) {
        for (int32_t dc = -1; dc <= 1; ++dc) {
            int32_t rr = r + dr;
            int32_t cc = c + dc;
            if (rr < 0 || rr >= DOF_FMAP_H || cc < 0 || cc >= DOF_FMAP_W)
                continue;
            uint8_t x = s_fmap_raw[(uint32_t)rr * DOF_FMAP_W + (uint32_t)cc];
            if (x == DOF_FMAP_INVALID || x > 0x1Eu)
                continue;
            v[n++] = x;
        }
    }

    if (n == 0u)
        return DOF_FMAP_INVALID;
    if (n < 5u) {
        uint8_t ctr = s_fmap_raw[(uint32_t)r * DOF_FMAP_W + (uint32_t)c];
        return (ctr == DOF_FMAP_INVALID || ctr > 0x1Eu) ? DOF_FMAP_INVALID : ctr;
    }

    for (uint32_t i = 1u; i < n; ++i) {
        uint8_t key = v[i];
        uint32_t j = i;
        while (j > 0u && v[j - 1u] > key) {
            v[j] = v[j - 1u];
            --j;
        }
        v[j] = key;
    }
    return v[n / 2u];
}

/* Q3 code (code * 8, max 240) or 0xFF for "no DFD here". */
static uint16_t dof_fmap_q3(int32_t r, int32_t c) {
    uint8_t v = s_fmap_smooth[(uint32_t)r * DOF_FMAP_W + (uint32_t)c];
    return (v == DOF_FMAP_INVALID) ? 0xFFu : (uint16_t)((uint16_t)v * 8u);
}

static uint16_t dof_fmap_mix(uint16_t a, uint16_t b, int32_t w) {
    if (a == 0xFFu) return b;
    if (b == 0xFFu) return a;
    return (uint16_t)(((uint32_t)a * (uint32_t)(8 - w) +
                       (uint32_t)b * (uint32_t)w + 4u) >> 3);
}

/* Build the 48 x 30 render grid from the 24 x 15 smoothed map. */
static void dof_fmap_build(void) {
    int32_t fine = s_fmap_fine ? 1 : 0;

    for (int32_t R = 0; R < DOF_FMAP_OH; ++R) {
        int32_t sy = R * 4 - 2; /* Q3 source-row position: R/2 - 0.25 cells */
        int32_t ry;
        int32_t wy;
        if (sy <= 0) {
            ry = 0;
            wy = 0;
        } else {
            ry = sy >> 3;
            wy = sy & 7;
            if (ry > DOF_FMAP_H - 1) ry = DOF_FMAP_H - 1;
            if (ry == DOF_FMAP_H - 1) wy = 0;
        }
        int32_t ry2 = (ry + 1 < DOF_FMAP_H) ? (ry + 1) : ry;
        uint32_t dst = (uint32_t)R * DOF_FMAP_OW;

        if (!fine) {
            /* Nearest neighbour: output R maps to source row R/2 (the cell
             * centre sits at output R = 2r + 0.5, so floor(R/2)). Using the
             * bilinear floor row `ry` here would stretch source row 0 across
             * the first three output rows and shift the whole map up. */
            int32_t rn = R >> 1;
            for (int32_t C = 0; C < DOF_FMAP_OW; ++C) {
                uint8_t v = s_fmap_smooth[(uint32_t)rn * DOF_FMAP_W + (uint32_t)(C >> 1)];
                s_fmap_out[dst + (uint32_t)C] =
                    (v == DOF_FMAP_INVALID) ? 0xFFu : (uint8_t)((uint32_t)v * 8u);
            }
            continue;
        }

        for (int32_t C = 0; C < DOF_FMAP_OW; ++C) {
            int32_t sx = C * 4 - 2;
            int32_t cx;
            int32_t wx;
            if (sx <= 0) {
                cx = 0;
                wx = 0;
            } else {
                cx = sx >> 3;
                wx = sx & 7;
                if (cx > DOF_FMAP_W - 1) cx = DOF_FMAP_W - 1;
                if (cx == DOF_FMAP_W - 1) wx = 0;
            }
            int32_t cx2 = (cx + 1 < DOF_FMAP_W) ? (cx + 1) : cx;

            uint16_t a = dof_fmap_q3(ry,  cx);
            uint16_t b = dof_fmap_q3(ry,  cx2);
            uint16_t c = dof_fmap_q3(ry2, cx);
            uint16_t d = dof_fmap_q3(ry2, cx2);

            uint16_t top = dof_fmap_mix(a, b, wx);
            uint16_t bot = dof_fmap_mix(c, d, wx);
            uint16_t v   = dof_fmap_mix(top, bot, wy);

            s_fmap_out[dst + (uint32_t)C] = (v == 0xFFu) ? 0xFFu : (uint8_t)v;
        }
    }
}

/* bands = 5: red / orange / green / light blue / blue.
 * bands = 3: red / green / blue (cost fallback). */
static void dof_fmap_classify(int32_t bands, int32_t lo_q3, int32_t hi_q3) {
    uint32_t n = (uint32_t)DOF_FMAP_OW * (uint32_t)DOF_FMAP_OH;

    for (uint32_t i = 0u; i < n; ++i) {
        uint8_t v = s_fmap_out[i];
        if (v == 0xFFu) {
            s_fmap_band[i] = 0u;
            continue;
        }
        int32_t q = (int32_t)v;
        if (bands == 5) {
            if (q < lo_q3 - 8)       s_fmap_band[i] = 1u;
            else if (q < lo_q3)      s_fmap_band[i] = 2u;
            else if (q <= hi_q3)     s_fmap_band[i] = 3u;
            else if (q <= hi_q3 + 8) s_fmap_band[i] = 4u;
            else                     s_fmap_band[i] = 5u;
        } else {
            if (q < lo_q3)           s_fmap_band[i] = 1u;
            else if (q <= hi_q3)     s_fmap_band[i] = 3u;
            else                     s_fmap_band[i] = 5u;
        }
    }
}

static uint32_t dof_fmap_rgb(uint8_t band) {
    switch (band) {
        case 1u: return 0xD8342C00u; /* deep near  */
        case 2u: return 0xE07A3000u; /* near edge  */
        case 4u: return 0x3AA0E000u; /* far edge   */
        case 5u: return 0x2A56C800u; /* deep far   */
        default: return 0x38C85C00u; /* in focus   */
    }
}

/* Proportional cell boundaries. Computing them from the viewport each time
 * (instead of a fixed cell_w * index) keeps the overlay edge-to-edge on any
 * viewport: 640 / 30 truncates to 21, which would leave a 10 px strip at the
 * bottom and drift every row upward. */
static int32_t dof_fmap_px(int32_t i, int32_t vp, int32_t n) {
    return (i * vp) / n;
}

/* Row-wise run-length fallback, used only if the 2-D mesh exceeds its budget.
 * Counts with draw=0 so the caller can enforce the hard cap before painting. */
static int32_t dof_fmap_rows(int32_t vp_w, int32_t vp_h, uint32_t alpha, int32_t draw) {
    int32_t rects = 0;

    for (int32_t R = 0; R < DOF_FMAP_OH; ++R) {
        uint32_t row = (uint32_t)R * DOF_FMAP_OW;
        int32_t y0 = dof_fmap_px(R, vp_h, DOF_FMAP_OH);
        int32_t y1 = dof_fmap_px(R + 1, vp_h, DOF_FMAP_OH);
        int32_t start = -1;
        uint8_t cur = 0u;

        for (int32_t C = 0; C <= DOF_FMAP_OW; ++C) {
            uint8_t b = (C < DOF_FMAP_OW) ? s_fmap_band[row + (uint32_t)C] : 0u;

            if (start >= 0 && b != cur) {
                if (cur == 3u || s_fmap_mode == 0) {
                    ++rects;
                    if (draw && s_ui && s_ui->gfx_fill_rrect) {
                        int32_t x0 = dof_fmap_px(start, vp_w, DOF_FMAP_OW);
                        int32_t x1 = dof_fmap_px(C, vp_w, DOF_FMAP_OW);
                        s_ui->gfx_fill_rrect(x0, y0, x1 - x0, y1 - y0, 0,
                                             dof_fmap_rgb(cur) | alpha);
                    }
                }
                start = -1;
            }
            if (b != 0u && start < 0) {
                start = C;
                cur = b;
            }
        }
    }
    return rects;
}

/* Greedy 2-D rectangle merge: one rectangle covers the largest same-band area
 * it can, so large uniform regions become a single tall rect with no internal
 * seams (per-cell rects would double-composite at shared edges and show as
 * scanlines). Returns the rectangle count; draws only when draw != 0. */
static int32_t dof_fmap_mesh(int32_t vp_w, int32_t vp_h, uint32_t alpha, int32_t draw) {
    uint32_t n = (uint32_t)DOF_FMAP_OW * (uint32_t)DOF_FMAP_OH;

    for (uint32_t i = 0u; i < n; ++i)
        s_fmap_done[i] = 0u;

    int32_t rects = 0;
    for (uint8_t band = 1u; band <= 5u; ++band) {
        if (s_fmap_mode == 1 && band != 3u)
            continue;

        for (int32_t R = 0; R < DOF_FMAP_OH; ++R) {
            for (int32_t C = 0; C < DOF_FMAP_OW; ++C) {
                uint32_t idx = (uint32_t)R * DOF_FMAP_OW + (uint32_t)C;
                if (s_fmap_done[idx] || s_fmap_band[idx] != band)
                    continue;

                int32_t e = C;
                while (e < DOF_FMAP_OW) {
                    uint32_t p = (uint32_t)R * DOF_FMAP_OW + (uint32_t)e;
                    if (s_fmap_done[p] || s_fmap_band[p] != band)
                        break;
                    ++e;
                }

                int32_t r2 = R + 1;
                while (r2 < DOF_FMAP_OH) {
                    int32_t k = C;
                    uint32_t row = (uint32_t)r2 * DOF_FMAP_OW;
                    while (k < e) {
                        uint32_t p = row + (uint32_t)k;
                        if (s_fmap_done[p] || s_fmap_band[p] != band)
                            break;
                        ++k;
                    }
                    if (k < e)
                        break;
                    ++r2;
                }

                for (int32_t rr = R; rr < r2; ++rr) {
                    uint32_t row = (uint32_t)rr * DOF_FMAP_OW;
                    for (int32_t cc = C; cc < e; ++cc)
                        s_fmap_done[row + (uint32_t)cc] = 1u;
                }

                ++rects;
                if (draw && s_ui && s_ui->gfx_fill_rrect) {
                    int32_t x0 = dof_fmap_px(C,  vp_w, DOF_FMAP_OW);
                    int32_t x1 = dof_fmap_px(e,  vp_w, DOF_FMAP_OW);
                    int32_t y0 = dof_fmap_px(R,  vp_h, DOF_FMAP_OH);
                    int32_t y1 = dof_fmap_px(r2, vp_h, DOF_FMAP_OH);
                    s_ui->gfx_fill_rrect(x0, y0, x1 - x0, y1 - y0, 0,
                                         dof_fmap_rgb(band) | alpha);
                }
            }
        }
    }
    return rects;
}

static void dof_draw_focus_map(int32_t vp_w, int32_t vp_h) {
    if (!s_fmap || !s_ui || !s_ui->gfx_fill_rrect)
        return;
    if (vp_w / DOF_FMAP_OW < 2 || vp_h / DOF_FMAP_OH < 2)
        return;

    int32_t anchor = dof_clamp_i32(s_fmap_anchor, 3, 15);
    int32_t tol    = dof_clamp_i32(s_fmap_tol, 0, 4);
    uint32_t alpha = (uint32_t)dof_clamp_i32(s_fmap_alpha, 20, 90);
    int32_t lo_q3  = (anchor - tol) * 8;
    int32_t hi_q3  = (anchor + tol) * 8;

    /* 1. Snapshot the raw 24x15 codes. */
    for (int32_t r = 0; r < DOF_FMAP_H; ++r) {
        for (int32_t c = 0; c < DOF_FMAP_W; ++c) {
            s_fmap_raw[(uint32_t)r * DOF_FMAP_W + (uint32_t)c] =
                dof_rd8(VA_DFD_MAP_BASE +
                        (uint32_t)(r * 2) * DOF_FMAP_STRIDE +
                        (uint32_t)c * 2u);
        }
    }

    /* 2. 3x3 median + temporal IIR. Invalid cells stay invalid. */
    int32_t valid_cells = 0;
    for (int32_t r = 0; r < DOF_FMAP_H; ++r) {
        for (int32_t c = 0; c < DOF_FMAP_W; ++c) {
            uint32_t i = (uint32_t)r * DOF_FMAP_W + (uint32_t)c;
            uint8_t m = dof_fmap_median3(r, c);
            if (m == DOF_FMAP_INVALID) {
                s_fmap_smooth[i] = DOF_FMAP_INVALID;
            } else if (!s_fmap_init || s_fmap_smooth[i] == DOF_FMAP_INVALID) {
                s_fmap_smooth[i] = m;
                ++valid_cells;
            } else {
                s_fmap_smooth[i] = (uint8_t)(((uint32_t)s_fmap_smooth[i] * 3u + m + 2u) >> 2);
                ++valid_cells;
            }
        }
    }
    s_fmap_init = 1u;

    /* Stopped-down aperture / featureless scene: DFD outputs nothing. Skip the
     * whole render path instead of classifying 1,440 empty cells. */
    if (valid_cells == 0)
        return;

    /* 3. Upsample, classify, and bound the draw cost. */
    dof_fmap_build();
    dof_fmap_classify(5, lo_q3, hi_q3);

    int32_t rects = dof_fmap_mesh(vp_w, vp_h, alpha, 0);
    if (rects > DOF_FMAP_MAX_RECTS) {
        /* Dense scene: coarser bands first, then row runs if still too costly. */
        dof_fmap_classify(3, lo_q3, hi_q3);
        rects = dof_fmap_mesh(vp_w, vp_h, alpha, 0);
    }

    if (rects <= DOF_FMAP_MAX_RECTS) {
        (void)dof_fmap_mesh(vp_w, vp_h, alpha, 1);
        return;
    }

    /* Still too dense: row runs are strictly bounded per row. If even that
     * exceeds the hard cap (pathological noise), drop the map this frame and
     * keep the DOF panel responsive. */
    rects = dof_fmap_rows(vp_w, vp_h, alpha, 0);
    if (rects <= DOF_FMAP_HARD_RECTS)
        (void)dof_fmap_rows(vp_w, vp_h, alpha, 1);
}

static void dof_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinited || !s_enabled || !s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text)
        return;
    if (vp_w < 200 || vp_h < 160)
        return;
    if (!dof_is_clean_live_view())
        return;

    DofResult r;
    dof_calc(&r);

    char title[64];
    char near_s[16];
    char focus_s[16];
    char far_s[16];
    char near_lbl[24];
    char far_lbl[24];
    char focal_s[8];
    char ap_s[8];
    uint32_t tp = 0u;

    dof_fmt_aperture(r.ap_x10, ap_s, sizeof(ap_s));
    dof_fmt_focal(r.focal_x10, focal_s, sizeof(focal_s));
    if (r.focus_mm == (uint32_t)DOF_DIST_INVALID) {
        uint32_t fp = 0u;
        s5_str_append(focus_s, &fp, sizeof(focus_s), "N/A");
    } else {
        dof_fmt_dist((r.focus_mm == DOF_DIST_INF) ? 1.0e9f : (float)r.focus_mm,
                     focus_s, sizeof(focus_s));
    }
    if (r.valid) {
        dof_fmt_dist(r.near_mm, near_s, sizeof(near_s));
        dof_fmt_dist(r.far_mm, far_s, sizeof(far_s));
    } else {
        s5_str_append(near_s, &tp, sizeof(near_s), "N/A"); tp = 0u;
        s5_str_append(far_s, &tp, sizeof(far_s), "N/A");
    }

    tp = 0u;
    s5_str_append(title, &tp, sizeof(title), "DOF  ");
    s5_str_append(title, &tp, sizeof(title), focal_s);
    s5_str_append(title, &tp, sizeof(title), "mm  ");
    s5_str_append(title, &tp, sizeof(title), ap_s);
    s5_str_append(title, &tp, sizeof(title), "  FOCUS @");
    s5_str_append(title, &tp, sizeof(title), focus_s);

    tp = 0u;
    s5_str_append(near_lbl, &tp, sizeof(near_lbl), "NEAR ");
    s5_str_append(near_lbl, &tp, sizeof(near_lbl), near_s);
    tp = 0u;
    s5_str_append(far_lbl, &tp, sizeof(far_lbl), "FAR ");
    s5_str_append(far_lbl, &tp, sizeof(far_lbl), far_s);

    /* The DFD map replaces the center legend: it shows where objects really
     * are, not just the optical distance bands. Fall back to the legend when
     * the focus map is switched off. */
    if (s_fmap)
        dof_draw_focus_map(vp_w, vp_h);
    else
        dof_draw_center_zones(&r, near_s, far_s, vp_w, vp_h);

    int32_t panel_w = vp_w - 24;
    if (panel_w > 620) panel_w = 620;
    if (panel_w < 240) panel_w = vp_w - 8;
    int32_t panel_h = 78;
    int32_t x = (vp_w - panel_w) / 2;
    int32_t y = (s_position == 0) ? (vp_h - panel_h - 14) : 14;
    if (y < 4) y = 4;

    uint32_t bg = DOF_RGBA_PANEL | ((uint32_t)dof_clamp_i32(s_bg_alpha, 20, 80) & 0xFFu);

    s_ui->gfx_fill_rrect(x + 2, y + 3, panel_w, panel_h, 8, DOF_RGBA_SHADOW);
    s_ui->gfx_fill_rrect(x, y, panel_w, panel_h, 8, bg);
    s_ui->gfx_fill_rrect(x, y, panel_w, 1, 0, DOF_RGBA_BORDER);
    s_ui->gfx_fill_rrect(x, y + panel_h - 1, panel_w, 1, 0, DOF_RGBA_BORDER);
    s_ui->gfx_fill_rrect(x, y, 1, panel_h, 0, DOF_RGBA_BORDER);
    s_ui->gfx_fill_rrect(x + panel_w - 1, y, 1, panel_h, 0, DOF_RGBA_BORDER);

    s_ui->gfx_draw_text(x + 12, y + 6, 1u, S5_UI_COL_WHITE, title);

    int32_t bar_x = x + 14;
    int32_t bar_y = y + 30;
    int32_t bar_w = panel_w - 28;
    int32_t bar_h = 14;

    s_ui->gfx_fill_rrect(bar_x, bar_y, bar_w, bar_h, 3, DOF_RGBA_BAR_BG);

    if (r.valid) {
        float lo = 0.0f;
        float hi = 0.0f;
        dof_window(&r, &lo, &hi);

        int32_t x_near  = dof_scale_x(r.near_mm, lo, hi, bar_x, bar_w);
        int32_t x_far   = dof_scale_x(r.far_mm, lo, hi, bar_x, bar_w);
        int32_t x_focus = dof_scale_x((r.focus_mm == DOF_DIST_INF) ? 1.0e9f : (float)r.focus_mm,
                                      lo, hi, bar_x, bar_w);

        if (x_near < bar_x) x_near = bar_x;
        if (x_near > bar_x + bar_w) x_near = bar_x + bar_w;
        if (x_far < x_near) x_far = x_near;
        if (x_far > bar_x + bar_w) x_far = bar_x + bar_w;
        if (x_focus < bar_x) x_focus = bar_x;
        if (x_focus > bar_x + bar_w) x_focus = bar_x + bar_w;

        if (x_near > bar_x)
            s_ui->gfx_fill_rrect(bar_x, bar_y, x_near - bar_x, bar_h, 3, DOF_RGBA_NEAR);
        else if (x_far > bar_x)
            s_ui->gfx_fill_rrect(bar_x, bar_y, 2, bar_h, 1, DOF_RGBA_NEAR);

        if (x_far > x_near)
            s_ui->gfx_fill_rrect(x_near, bar_y, x_far - x_near, bar_h, 0, DOF_RGBA_IN_FOCUS);
        if (x_far < bar_x + bar_w)
            s_ui->gfx_fill_rrect(x_far, bar_y, (bar_x + bar_w) - x_far, bar_h, 3, DOF_RGBA_FAR);

        s_ui->gfx_fill_rrect(x_focus - 1, bar_y - 4, 3, bar_h + 8, 1, DOF_RGBA_MARKER_EDGE);
        s_ui->gfx_fill_rrect(x_focus, bar_y - 4, 1, bar_h + 8, 0, DOF_RGBA_MARKER);
    } else {
        s_ui->gfx_fill_rrect(bar_x, bar_y, bar_w, bar_h, 3, 0x70788080u);
    }

    int32_t ty = y + 52;
    int32_t tw_far = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(1u, far_lbl) : 0;
    if (tw_far <= 0) tw_far = 56;

    s_ui->gfx_draw_text(bar_x, ty, 1u, S5_UI_COL_RED, near_lbl);
    s_ui->gfx_draw_text(bar_x + bar_w - tw_far, ty, 1u, S5_UI_COL_CYAN, far_lbl);
}

static void dof_fmt_live(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!buf || cap < 16u) return;
    uint32_t pos = 0u;
    buf[0] = '\0';

    DofResult r;
    dof_calc(&r);
    char ap_s[8], near_s[16], far_s[16], focal_s[8];
    dof_fmt_aperture(r.ap_x10, ap_s, sizeof(ap_s));
    dof_fmt_focal(r.focal_x10, focal_s, sizeof(focal_s));
    if (r.valid) {
        dof_fmt_dist(r.near_mm, near_s, sizeof(near_s));
        dof_fmt_dist(r.far_mm, far_s, sizeof(far_s));
    } else {
        uint32_t p = 0u;
        s5_str_append(near_s, &p, sizeof(near_s), "N/A"); p = 0u;
        s5_str_append(far_s, &p, sizeof(far_s), "N/A");
    }
    s5_str_append(buf, &pos, cap, focal_s);
    s5_str_append(buf, &pos, cap, "mm ");
    s5_str_append(buf, &pos, cap, ap_s);
    s5_str_append(buf, &pos, cap, " | near ");
    s5_str_append(buf, &pos, cap, near_s);
    s5_str_append(buf, &pos, cap, " | far ");
    s5_str_append(buf, &pos, cap, far_s);
}

static void dof_fmt_focal_live(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!buf || cap < 24u) return;
    uint32_t pos = 0u;
    buf[0] = '\0';

    DofResult r;
    dof_calc(&r);
    char focal_s[8];
    dof_fmt_focal(r.focal_x10, focal_s, sizeof(focal_s));
    s5_str_append(buf, &pos, cap, focal_s);
    s5_str_append(buf, &pos, cap, " mm");
}

static void dof_refresh_panel(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open() && s_ui->invalidate)
        s_ui->invalidate();
}

static void dof_set_enabled(void *ctx, int32_t v) {
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    if (s_ui && s_hud_handle >= 0 && s_ui->set_hud_visible)
        (void)s_ui->set_hud_visible(s_hud_handle, en);
    dof_refresh_panel();
}

static void dof_set_coc(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 0, 1);
    dof_refresh_panel();
}

static void dof_set_center(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    dof_refresh_panel();
}

static void dof_set_fmap(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    s_fmap_init = 0u;
    dof_refresh_panel();
}

static void dof_set_fmap_mode(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 0, 1);
    s_fmap_init = 0u;
    dof_refresh_panel();
}

static void dof_set_fmap_alpha(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 20, 90);
    dof_refresh_panel();
}

static void dof_set_fmap_anchor(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 3, 15);
    dof_refresh_panel();
}

static void dof_set_fmap_tol(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 0, 4);
    dof_refresh_panel();
}

static void dof_set_fmap_fine(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    s_fmap_init = 0u;
    dof_refresh_panel();
}

static void dof_set_units(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 0, 1);
    dof_refresh_panel();
}

static void dof_set_position(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 0, 1);
    dof_refresh_panel();
}

static void dof_set_alpha(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 20, 80);
    dof_refresh_panel();
}

static void dof_on_deinit(void) {
    s_deinited = 1u;
    if (s_ui && s_hud_handle >= 0 && s_ui->set_hud_visible)
        (void)s_ui->set_hud_visible(s_hud_handle, 0);
    s_hud_handle = S5_UI_INVALID_HANDLE;
}

static const char *const DOF_FMAP_MODE_LABELS[2] = {
    "三色 (近/合焦/远)", "仅合焦",
};
static const char *const DOF_COC_LABELS[2] = {
    "标准 (0.03mm)", "严格 (0.02mm)",
};
static const char *const DOF_UNIT_LABELS[2] = {
    "米 (m)", "英尺 (ft)",
};
static const char *const DOF_POS_LABELS[2] = {
    "底部", "顶部",
};

static int dof_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_ui  = (const S5UiSvc  *)ctx->query_service(S5_SVC_UI,  1u);
    if (!s_sys || !s_ui || !s_ui->register_hud || !s_ui->add_l1_tab)
        return -1;

    s_enabled  = 1;
    s_center   = 1;
    s_fmap     = 1;
    s_fmap_mode = 0;
    s_fmap_alpha = 60;
    s_fmap_anchor = DOF_FMAP_ANCHOR;
    s_fmap_tol = 1;
    s_fmap_fine = 1;
    s_fmap_init = 0u;
    s_coc_mode = 0;
    s_units    = 0;
    s_position = 0;
    s_bg_alpha = 55;
    s_deinited = 0u;
    s_hud_handle = S5_UI_INVALID_HANDLE;

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_DOFH,
        .name          = "DOF Scale HUD",
        .refresh_ms    = 100u,
        .ctx           = 0,
        .on_render     = dof_hud_render,
        .on_key        = 0,
    };
    s_hud_handle = s_ui->register_hud(&hud_spec);
    if (s_hud_handle >= 0 && s_ui->set_hud_visible)
        (void)s_ui->set_hud_visible(s_hud_handle, 1);

    S5UiHandle l1 = s_ui->add_l1_tab("景深标尺", FOURCC_DOFH);
    if (l1 < 0) {
        dof_on_deinit();
        return -10;
    }

    static const S5UiItemSpec items[14] = {
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "显示景深标尺",
            .ctx = &s_enabled, .get_val = dof_get_i32, .set_val = dof_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 10u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "中心景深色带",
            .ctx = &s_center, .get_val = dof_get_i32, .set_val = dof_set_center,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 20u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "DFD 焦点图",
            .ctx = &s_fmap, .get_val = dof_get_i32, .set_val = dof_set_fmap,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 21u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "焦点图模式",
            .enum_labels = DOF_FMAP_MODE_LABELS, .enum_count = 2u,
            .ctx = &s_fmap_mode, .get_val = dof_get_i32, .set_val = dof_set_fmap_mode,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 25u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "焦点图细化",
            .ctx = &s_fmap_fine, .get_val = dof_get_i32, .set_val = dof_set_fmap_fine,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 22u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "焦点图透明度",
            .int_min = 20, .int_max = 90, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
            .ctx = &s_fmap_alpha, .get_val = dof_get_i32, .set_val = dof_set_fmap_alpha,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 23u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "焦点图基准",
            .int_min = 3, .int_max = 15, .int_step = 1, .int_fast_step = 3,
            .ctx = &s_fmap_anchor, .get_val = dof_get_i32, .set_val = dof_set_fmap_anchor,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 24u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "合焦判定范围",
            .int_min = 0, .int_max = 4, .int_step = 1, .int_fast_step = 4,
            .ctx = &s_fmap_tol, .get_val = dof_get_i32, .set_val = dof_set_fmap_tol,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 3u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "景深标准",
            .enum_labels = DOF_COC_LABELS, .enum_count = 2u,
            .ctx = &s_coc_mode, .get_val = dof_get_i32, .set_val = dof_set_coc,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 4u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "距离单位",
            .enum_labels = DOF_UNIT_LABELS, .enum_count = 2u,
            .ctx = &s_units, .get_val = dof_get_i32, .set_val = dof_set_units,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 5u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "标尺位置",
            .enum_labels = DOF_POS_LABELS, .enum_count = 2u,
            .ctx = &s_position, .get_val = dof_get_i32, .set_val = dof_set_position,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 6u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "背景不透明度",
            .int_min = 20, .int_max = 80, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
            .ctx = &s_bg_alpha, .get_val = dof_get_i32, .set_val = dof_set_alpha,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 9u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 100u,
            .label = "当前焦距",
            .format_val = dof_fmt_focal_live,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 7u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "实时景深",
            .format_val = dof_fmt_live,
        },
    };
    for (uint32_t i = 0u; i < 14u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            dof_on_deinit();
            return -11;
        }
    }

    s_sys->trace_push('O');
    if (s_sys->log_str)
        s_sys->log_str("[dofhud] DOF scale + DFD focus map ready (24x15 depth codes @0x08B317F8)\n");
    return 0;
}

static void dof_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    (void)reason;
    dof_on_deinit();
}

static const S5PluginDesc g_dof_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "dofhud",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = dof_on_register,
    .on_config_ready = 0,
    .on_deinit       = dof_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_dof_desc;
}
