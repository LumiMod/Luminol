/* Lumix DC-S5 (V2.9) Authentic Solid-Silhouette OpenVG Vector Icon Library
 *
 * 100% original geometric vector paths authored for Luminol's S5-Native UI theme:
 *   - ZERO extracted Panasonic proprietary ROM assets (clean MIT open-source)
 *   - ZERO VGPath handle creation/destruction (uses DMP immediate-mode s5_fw_vg_draw_path_dmp)
 *   - ZERO FPU/VFP instructions (pure int16_t integer coordinates + IEEE-754 float32 constants)
 *   - Stack usage strictly minimal (<= 64 B per helper; safely under 1,024 B Gate 3 ceiling)
 *   - Resolution-independent hardware anti-aliasing across LCD (960x640), EVF (1024x768), HDMI
 */
#ifndef S5_UI_ICONS_H
#define S5_UI_ICONS_H

/* Built-in plugin & system FourCC constants for unified L1/L2 icon mapping */
#define S5_ICO_FOURCC_SYS   0x53595335u /* "5SYS" - 全局设置 */
#define S5_ICO_FOURCC_LUT17 0x3731544Cu /* "LT17" - LUT */
#define S5_ICO_FOURCC_VPAT  0x54415056u /* "VPAT" - 视频解锁 */
#define S5_ICO_FOURCC_SFX   0x58465353u /* "SSFX" - 提示音 */
#define S5_ICO_FOURCC_MNBG  0x47424E4Du /* "MNBG" - 菜单美化 */
#define S5_ICO_FOURCC_LEYE  0x4559454Cu /* "LEYE" - LidarEye */
#define S5_ICO_FOURCC_NEON  0x4E4F454Eu /* "NEON" - NEON测试 */

#define F32_3_0             0x40400000u
#define F32_3_5             0x40600000u

static void ui_ico_poly(int32_t surf_h, int32_t cx, int32_t cy,
                        const int8_t *pts, uint32_t n, const uint32_t *col) {
    if (n < 3u || n > 8u) return;
    uint8_t segs[9];
    int16_t coords[16];
    segs[0] = SEG_MOVE_TO;
    for (uint32_t i = 0u; i < n; ++i) {
        if (i > 0u) segs[i] = SEG_LINE_TO;
        coords[i * 2u]      = (int16_t)(cx + (int32_t)pts[i * 2u]);
        coords[i * 2u + 1u] = (int16_t)(surf_h - (cy + (int32_t)pts[i * 2u + 1u]));
    }
    segs[n] = SEG_CLOSE;
    ui_set_solid(g_ui_state.paint_fill, col);
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0,
                           (int32_t)(n + 1u), segs, coords, VG_FILL_PATH);
}

static void ui_ico_stroke_poly(int32_t surf_h, int32_t cx, int32_t cy,
                               const int8_t *pts, uint32_t n,
                               uint32_t lw_f32, const uint32_t *col) {
    if (n < 2u || n > 8u) return;
    uint8_t segs[8];
    int16_t coords[16];
    segs[0] = SEG_MOVE_TO;
    for (uint32_t i = 0u; i < n; ++i) {
        if (i > 0u) segs[i] = SEG_LINE_TO;
        coords[i * 2u]      = (int16_t)(cx + (int32_t)pts[i * 2u]);
        coords[i * 2u + 1u] = (int16_t)(surf_h - (cy + (int32_t)pts[i * 2u + 1u]));
    }
    ui_set_solid(g_ui_state.paint_stroke, col);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, lw_f32);
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0,
                           (int32_t)n, segs, coords, VG_STROKE_PATH);
}

/* Authentic Panasonic S5D Headphone Volume open V-chevron (pixel-measured from 02_hpvol_slider.png):
 * 50x28px sharp-miter 7px vertical-thickness chevron drawn as a filled 6-vert polygon. */
static void ui_draw_s5_gauge_chevron(int32_t surf_h, int32_t cx, int32_t cy, int down, const uint32_t *col) {
    static const int8_t chev_up[12] = {
          0, -14,   25,  14,   19,  14,
          0,  -7,  -19,  14,  -25,  14,
    };
    static const int8_t chev_dn[12] = {
        -25, -14,  -19, -14,    0,   7,
         19, -14,   25, -14,    0,  14,
    };
    ui_ico_poly(surf_h, cx, cy, down ? chev_dn : chev_up, 6u, col);
}

static void ui_draw_s5_return_icon(int32_t surf_h, int32_t vp_h, const uint32_t *fg_col) {
    int32_t y_top = vp_h - 50; /* 590 on 640px LCD */
    int32_t y_mid = vp_h - 36; /* 604 on 640px LCD */
    int32_t y_bot = vp_h - 22; /* 618 on 640px LCD */
    if (y_top < 20) return;

    /* 1. Subtle bottom-flush arch touch-tab frame (x=12..94, rounded top, open bottom edge) */
    static const uint32_t C_S5_RET_FRAME[4] = { 0x3DB8B8B9u, 0x3DB8B8B9u, 0x3DB8B8B9u, F32_1_0 }; /* #171717 (23/255) */
    int16_t fx0 = 12, fx1 = 94;
    int16_t fy_top = (int16_t)(surf_h - (vp_h - 75));
    int16_t fy_bot = (int16_t)(surf_h - (vp_h - 2));
    int16_t fr = 10;
    static const uint8_t tab_segs[6] = {
        SEG_MOVE_TO, SEG_LINE_TO, SEG_QUAD_TO, SEG_LINE_TO, SEG_QUAD_TO, SEG_LINE_TO
    };
    int16_t tab_coords[16] = {
        fx0, fy_bot,
        fx0, (int16_t)(fy_top - fr),
        fx0, fy_top,  (int16_t)(fx0 + fr), fy_top,
        (int16_t)(fx1 - fr), fy_top,
        fx1, fy_top,  fx1, (int16_t)(fy_top - fr),
        fx1, fy_bot,
    };
    ui_set_solid(g_ui_state.paint_stroke, C_S5_RET_FRAME);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_3_0);
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0, 6, tab_segs, tab_coords, VG_STROKE_PATH);

    /* 2. Sleek filled left-pointing arrowhead: tip=(27, y_top), right edge x=42, y_top +/- 8 */
    static const int8_t head[6] = { -15, 0,  0, -8,  0, 8 };
    ui_ico_poly(surf_h, 42, y_top, head, 3u, fg_col);

    /* 3. Smooth semicircular U-turn stem (4.5px stroke, top y=590 -> arc right x=79 -> bottom y=618 -> x=31) */
    ui_set_solid(g_ui_state.paint_stroke, fg_col);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, 0x40900000u); /* 4.5f */
    int16_t yt = (int16_t)(surf_h - y_top);
    int16_t ym = (int16_t)(surf_h - y_mid);
    int16_t yb = (int16_t)(surf_h - y_bot);
    static const uint8_t u_segs[5] = {
        SEG_MOVE_TO, SEG_LINE_TO, SEG_QUAD_TO, SEG_QUAD_TO, SEG_LINE_TO
    };
    int16_t u_coords[14] = {
        40, yt,
        65, yt,
        79, yt,  79, ym,
        79, yb,  65, yb,
        31, yb,
    };
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0, 5, u_segs, u_coords, VG_STROKE_PATH);
}

#endif /* S5_UI_ICONS_H */
