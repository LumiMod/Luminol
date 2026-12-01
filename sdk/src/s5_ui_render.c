/* Lumix DC-S5 (V2.9) DevKit Pure-Black Minimal OpenVG 1.0.1 / DMP Renderer
 *
 * Strictly follows LUMIX_UI_DESIGN_SPEC.md + Real-Hardware DMP Constraints:
 *   - Pure Black (#000000) via hardware vgClear() (100% opaque coverage even if native
 *     menu left VG_MASKING=0x1130 or VG_SCISSORING=0x1131 active!)
 *   - Solid Panasonic Amber (#F0AD14) highlight (ZERO gradients)
 *   - Native Official Panasonic FDL Vector Font Engine (05_postboot1 @ 0x072A09B7 /
 *     0x072A09F1 / 0x072A09BF + global FDL context @ 0x0B14BF4C):
 *       * ZERO embedded font blob (-536 KB .rodata!) -> S5_DK.BIN shrinks to ~32 KB!
 *       * ZERO 220 KB bitmap glyph cache (-220 KB .bss!) & ZERO intra-frame COVF evictions!
 *       * Full 10 MiB official osdover.bin multi-language vector glyph set (SC/TC/JA/EN)
 *         rendered natively in the same OpenVG eglSwapBuffers pass!
 *   - Complete OpenVG state save/restore (13 scalar/paint states + VG_CLEAR_COLOR + 4 matrices)
 *   - Zero FPU/VFP instructions in Core, zero malloc, zero per-frame GPU handle leaks
 */
#include "s5_ui_abi.h"
#include "s5_sdk.h"

/* Khronos OpenVG 1.1 / EGL 1.4 hardware-verified constants (0x064DC988 / 0x064C3952) */
#define EGL_SUCCESS            0x3000u
#define EGL_HEIGHT             0x3056u
#define EGL_WIDTH              0x3057u
#define EGL_DRAW               0x3059u
#define EGL_OPENVG_API         0x30A1u

#define VG_MATRIX_MODE         0x1100u
#define VG_FILL_RULE           0x1101u
#define VG_IMAGE_QUALITY       0x1102u
#define VG_RENDERING_QUALITY   0x1103u
#define VG_BLEND_MODE          0x1104u
#define VG_IMAGE_MODE          0x1105u
#define VG_STROKE_LINE_WIDTH   0x1110u
#define VG_STROKE_JOIN_STYLE   0x1112u
#define VG_CLEAR_COLOR         0x1121u
#define VG_MASKING             0x1130u
#define VG_SCISSORING          0x1131u
#define VG_COLOR_TRANSFORM     0x1170u

#define VG_MATRIX_PATH_U2S     0x1400u
#define VG_MATRIX_IMAGE_U2S    0x1401u
#define VG_MATRIX_FILL_P2U     0x1402u
#define VG_MATRIX_STROKE_P2U   0x1403u

#define VG_NON_ZERO            0x1901u
#define VG_RENDERING_BETTER    0x1202u
#define VG_BLEND_SRC_OVER      0x2001u
#define VG_DRAW_IMAGE_NORMAL   0x1F00u
#define VG_IMAGE_QUAL_BETTER   0x0004u

#define VG_STROKE_PATH         1u
#define VG_FILL_PATH           2u

#define VG_PAINT_TYPE          0x1A00u
#define VG_PAINT_COLOR         0x1A01u
#define VG_PAINT_TYPE_COLOR    0x1B00u

#define VG_FMT_SRGBA_8888_PRE  0xC2u

#define SEG_CLOSE              0x00u
#define SEG_MOVE_TO            0x02u
#define SEG_LINE_TO            0x04u
#define SEG_QUAD_TO            0x0Au
#define VG_PATH_DATATYPE_S_16  1u

#define F32_0_0                0x00000000u
#define F32_1_0                0x3F800000u
#define F32_NEG_1_0            0xBF800000u
#define F32_1_5                0x3FC00000u
#define F32_2_0                0x40000000u

/* Official Panasonic V2.90 FDL Vector Font Engine (05_postboot1) */
#define S5_FDL_CTX_PTR_VA      0x0B14BF4Cu
#define S5_FDL_ENTRY_VA        0x072A09B6u
#define S5_FDL_SIZE_MAIN       26u  /* Style 0: Header / list labels & values */
#define S5_FDL_SIZE_SUB        20u  /* Style 1: Sub-captions / toast / hints */

/* Design Tokens (IEEE-754 float32 bit patterns — ZERO FPU/VFP!) */
static const uint32_t C_BLACK[4]        = { F32_0_0,     F32_0_0,     F32_0_0,     F32_1_0 };
static const uint32_t C_DIALOG_SCRIM[4] = { F32_0_0,     F32_0_0,     F32_0_0,     0x3F3851ECu }; /* 72% black scrim */
static const uint32_t C_DIALOG_BG[4]    = { 0x3D9E9E9Fu, 0x3DAEB0B1u, 0x3DC8C8C9u, F32_1_0 };     /* #14161A card */
static const uint32_t C_DIVIDER[4]      = { 0x3E2E2E2Fu, 0x3E323233u, 0x3E3C3C3Du, F32_1_0 };
static const uint32_t C_DIVIDER_HI[4]   = { 0x3E808081u, 0x3E848485u, 0x3E909091u, F32_1_0 };
static const uint32_t C_HIGHLIGHT[4]    = { 0x3F70F0F1u, 0x3F2D2D2Eu, 0x3DA0A0A1u, F32_1_0 };
static const uint32_t C_TAB_ACT[4]      = { 0x3E121213u, 0x3E161617u, 0x3E1E1E1Fu, F32_1_0 }; /* #24262A active rail tab */
static const uint32_t C_TAB_PREVIEW[4]  = { 0x3DD8D8D9u, 0x3DE0E0E1u, 0x3DF0F0F1u, F32_1_0 }; /* #1B1C1E L2 preview */
static const uint32_t C_MUTED_ICON[4]   = { 0x3EE0E0E1u, 0x3EE8E8E9u, 0x3EF4F4F5u, F32_1_0 };
static const uint32_t C_DARK_ICON[4]    = { 0x3D404041u, 0x3D484849u, 0x3D505051u, F32_1_0 };
static const uint32_t C_TRACK[4]        = { 0x3DF0F0F1u, 0x3DF0F0F1u, 0x3E088889u, F32_1_0 };
static const uint32_t C_THUMB[4]        = { 0x3EF0F0F1u, 0x3EF4F4F5u, 0x3F000000u, F32_1_0 };
static const uint32_t C_KEYCAP_BG[4]    = { 0x3E088889u, 0x3E0E0E0Fu, 0x3E161617u, F32_1_0 };
static const uint32_t C_KEYCAP_BD[4]    = { 0x3EC0C0C1u, 0x3EC8C8C9u, 0x3ED4D4D5u, F32_1_0 };
static const uint32_t C_TOAST_BG[4]     = { 0x3DF0F0F1u, 0x3E000000u, 0x3E141415u, 0x3F733333u };

static volatile uint32_t s_render_busy = 0u;
static int32_t           s_cur_surf_h = 640;
static S5UiHandle        s_render_vis_ids[S5_UI_MAX_ITEMS];
static S5UiRailView      s_render_rail;

/* Exact integer -> IEEE-754 float32 bit-pattern converter (ZERO VFP/FPU!) */
static uint32_t ui_i32_to_f32(int32_t v) {
    if (v == 0) return 0u;
    uint32_t sign = 0u;
    uint32_t u = (uint32_t)v;
    if (v < 0) {
        sign = 0x80000000u;
        u = (uint32_t)(-v);
    }
    uint32_t lz = (uint32_t)__builtin_clz(u);
    uint32_t exp = 31u - lz;
    uint32_t mant = (exp <= 23u) ? (u << (23u - exp)) : (u >> (exp - 23u));
    return sign | ((exp + 127u) << 23) | (mant & 0x007FFFFFu);
}

static uint32_t ui_u8_to_f32(uint8_t v) {
    if (v == 0u) return 0x00000000u;
    if (v == 255u) return 0x3F800000u;
    uint32_t m = (uint32_t)v;
    int exp = 127 - 1;
    while ((m & 0x80u) == 0u) {
        m <<= 1;
        exp--;
    }
    return ((uint32_t)exp << 23) | ((m & 0x7Fu) << 16);
}

/* ========================= GPU ASSET LIFECYCLE & ERROR CAPTURE ========================= */

static void ui_reset_gpu_handles(void) {
    g_ui_state.gpu_ready    = 0u;
    g_ui_state.paint_fill   = 0u;
    g_ui_state.paint_stroke = 0u;
    g_ui_state.img_white    = 0u;
    g_ui_state.img_dark     = 0u;
    g_ui_state.img_muted    = 0u;
    g_ui_state.gpu_ctx      = 0u;
    g_ui_state.gpu_dpy      = 0u;
    g_ui_state.gpu_epoch    = 0u;
}

int s5_ui_is_rendering(void) {
    return s_render_busy ? 1 : 0;
}

void s5_ui_on_egl_context_lost(uint32_t dpy, uint32_t ctx, int is_terminate) {
    if (is_terminate) {
        uint32_t old_ctx = g_ui_state.gpu_ctx;
        g_ui_state.egl_terminate_cnt++;
        g_ui_state.egl_epoch++;
        ui_reset_gpu_handles();
        s5_ui_diag_event("ETRM", dpy, old_ctx, g_ui_state.visible);
        return;
    }

    g_ui_state.egl_destroy_ctx_cnt++;
    int matched = (g_ui_state.gpu_ready != 0u) &&
                  (ctx == g_ui_state.gpu_ctx || g_ui_state.gpu_ctx == 0u || ctx == 0u);
    if (matched) {
        g_ui_state.egl_epoch++;
        ui_reset_gpu_handles();
    }
    s5_ui_diag_event("EDST", dpy, ctx, (uint32_t)matched);
}

static uint32_t ui_check_vg_err(uint32_t stage, uint32_t ctx, uint32_t surf) {
    uint32_t err = s5_fw_vg_get_error();
    if (err != 0u) {
        g_ui_state.vg_err_cnt++;
        g_ui_state.last_vg_err   = err;
        g_ui_state.last_vg_stage = stage;
        s5_ui_diag_event("VGER", (stage << 16) | (err & 0xFFFFu), ctx, surf);
    }
    return err;
}

static int ui_ensure_gpu_assets(uint32_t dpy, uint32_t cur_ctx) {
    if (g_ui_state.gpu_ready) {
        if (g_ui_state.gpu_ctx == cur_ctx &&
            g_ui_state.gpu_dpy == dpy &&
            g_ui_state.gpu_epoch == g_ui_state.egl_epoch &&
            g_ui_state.paint_fill != 0u &&
            g_ui_state.paint_stroke != 0u) {
            return 1;
        }
        /* Context changed or EGL epoch advanced without our hook clearing handles first */
        s5_ui_diag_event("GCTX", g_ui_state.gpu_ctx, cur_ctx,
                         (g_ui_state.gpu_epoch << 16) | (g_ui_state.egl_epoch & 0xFFFFu));
        ui_reset_gpu_handles();
    }

    uint32_t pf = s5_fw_vg_create_paint();
    uint32_t ps = s5_fw_vg_create_paint();

    if (pf == 0u || ps == 0u) {
        uint32_t vge = ui_check_vg_err(S5_UI_VG_STAGE_INIT, cur_ctx, 0u);
        uint32_t ege = s5_fw_egl_get_error();
        if (ege != EGL_SUCCESS) g_ui_state.last_egl_err = ege;
        if (pf != 0u) s5_fw_vg_destroy_paint(pf);
        if (ps != 0u) s5_fw_vg_destroy_paint(ps);
        ui_reset_gpu_handles();
        s5_ui_diag_event("GERR", (vge << 16) | (ege & 0xFFFFu), (pf << 16) | (ps & 0xFFFFu), 0u);
        return 0;
    }

    g_ui_state.paint_fill   = pf;
    g_ui_state.paint_stroke = ps;
    g_ui_state.img_white    = 0u; /* Native FDL vector font: zero bitmap texture needed! */
    g_ui_state.img_dark     = 0u;
    g_ui_state.img_muted    = 0u;
    g_ui_state.gpu_ctx      = cur_ctx;
    g_ui_state.gpu_dpy      = dpy;
    g_ui_state.gpu_epoch    = g_ui_state.egl_epoch;
    g_ui_state.gpu_ready    = 1u;
    g_ui_state.gpu_reinit_cnt++;
    s5_ui_diag_event("GINI", cur_ctx, (pf << 16) | (ps & 0xFFFFu), 0u);
    return 1;
}

/* ========================= LOW-LEVEL VECTOR PRIMITIVES ========================= */

static void ui_set_solid(uint32_t paint, const uint32_t *rgba) {
    s5_fw_vg_set_param_i(paint, VG_PAINT_TYPE, (int32_t)VG_PAINT_TYPE_COLOR);
    s5_fw_vg_set_param_fv(paint, VG_PAINT_COLOR, 4, rgba);
}

static void ui_draw_rect(int32_t surf_h, int32_t x, int32_t y_top, int32_t w, int32_t h, uint32_t modes) {
    if (w <= 0 || h <= 0) return;
    int16_t x0 = (int16_t)x, x1 = (int16_t)(x + w);
    int16_t y0 = (int16_t)(surf_h - y_top - h), y1 = (int16_t)(surf_h - y_top);
    static const uint8_t segs[5] = { SEG_MOVE_TO, SEG_LINE_TO, SEG_LINE_TO, SEG_LINE_TO, SEG_CLOSE };
    int16_t coords[8] = { x0, y0,  x1, y0,  x1, y1,  x0, y1 };
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0, 5, segs, coords, modes);
}

static void ui_draw_rrect(int32_t surf_h, int32_t x, int32_t y_top, int32_t w, int32_t h,
                          int32_t r, uint32_t modes) {
    if (w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int16_t x0 = (int16_t)x, x1 = (int16_t)(x + w);
    int16_t y0 = (int16_t)(surf_h - y_top - h), y1 = (int16_t)(surf_h - y_top);
    int16_t rr = (int16_t)r;
    static const uint8_t segs[10] = {
        SEG_MOVE_TO, SEG_LINE_TO, SEG_QUAD_TO,
        SEG_LINE_TO, SEG_QUAD_TO,
        SEG_LINE_TO, SEG_QUAD_TO,
        SEG_LINE_TO, SEG_QUAD_TO, SEG_CLOSE
    };
    int16_t coords[26] = {
        (int16_t)(x0 + rr), y0,
        (int16_t)(x1 - rr), y0,
        x1, y0,  x1, (int16_t)(y0 + rr),
        x1, (int16_t)(y1 - rr),
        x1, y1,  (int16_t)(x1 - rr), y1,
        (int16_t)(x0 + rr), y1,
        x0, y1,  x0, (int16_t)(y1 - rr),
        x0, (int16_t)(y0 + rr),
        x0, y0,  (int16_t)(x0 + rr), y0,
    };
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0, 10, segs, coords, modes);
}

static void ui_fill_solid_rect(int32_t surf_h, int32_t x, int32_t y_top, int32_t w, int32_t h,
                               const uint32_t *col) {
    ui_set_solid(g_ui_state.paint_fill, col);
    ui_draw_rect(surf_h, x, y_top, w, h, VG_FILL_PATH);
}

static void ui_draw_chevron(int32_t surf_h, int32_t cx, int32_t cy_top, const uint32_t *col) {
    ui_set_solid(g_ui_state.paint_stroke, col);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_2_0);
    int16_t y = (int16_t)(surf_h - cy_top);
    static const uint8_t segs[3] = { SEG_MOVE_TO, SEG_LINE_TO, SEG_LINE_TO };
    int16_t coords[6] = {
        (int16_t)(cx - 5), (int16_t)(y + 8),
        (int16_t)(cx + 4), y,
        (int16_t)(cx - 5), (int16_t)(y - 8),
    };
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0, 3, segs, coords, VG_STROKE_PATH);
}

/* ========================= NATIVE OFFICIAL FDL VECTOR FONT ENGINE ========================= */

static uint32_t ui_next_utf8(const uint8_t **pp) {
    const uint8_t *p = *pp;
    uint32_t cp;
    if (p[0] < 0x80u) {
        cp = p[0]; *pp = p + 1;
    } else if ((p[0] & 0xE0u) == 0xC0u && p[1]) {
        cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu); *pp = p + 2;
    } else if ((p[0] & 0xF0u) == 0xE0u && p[1] && p[2]) {
        cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu); *pp = p + 3;
    } else {
        cp = 0x20u; *pp = p + 1;
    }
    return cp;
}

static uint32_t ui_color_rgba(uint32_t color_id) {
    if (color_id == S5_UI_COL_DARK)
        return 0x14161AFFu; /* #14161A */
    if (color_id == S5_UI_COL_MUTED)
        return 0xA2A8B2FFu; /* #A2A8B2 */
    return 0xF4F6F9FFu;     /* #F4F6F9 */
}

static uint8_t ui_style_px(uint32_t style) {
    return (style == 1u) ? S5_FDL_SIZE_SUB : S5_FDL_SIZE_MAIN;
}

static int ui_fdl_ready(void) {
#ifdef S5_HOST_TEST
    return 0;
#else
    if (*(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA == 0u)
        return 0;
    if (*(const volatile uint16_t *)(uintptr_t)S5_FDL_ENTRY_VA == 0xFFFFu)
        return 0;
    return 1;
#endif
}

/* Pure-integer proportional advance table for ASCII 0x20..0x7E in 1/32 em units (ZERO FPU!) */
static const uint8_t s_ascii_w32[95] = {
    10, 10, 13, 20, 19, 27, 23,  8, 12, 12, 16, 20, 10, 12, 10, 13, /* 0x20..0x2F: space..slash */
    19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 10, 10, 20, 20, 20, 18, /* 0x30..0x3F: 0-9 : ; < = > ? */
    29, 22, 22, 22, 23, 20, 19, 24, 23, 10, 17, 22, 19, 27, 23, 25, /* 0x40..0x4F: @ A-O */
    21, 25, 22, 21, 20, 23, 21, 29, 21, 20, 20, 12, 13, 12, 18, 18, /* 0x50..0x5F: P-Z [ \ ] ^ _ */
    11, 18, 19, 17, 19, 18, 12, 19, 19,  9,  9, 18,  9, 28, 19, 19, /* 0x60..0x6F: ` a-o */
    19, 19, 13, 16, 12, 19, 17, 25, 17, 17, 16, 13, 10, 13, 20      /* 0x70..0x7E: p-z { | } ~ */
};

static int32_t ui_char_width_px(uint32_t style, uint32_t cp) {
    int32_t sz = (int32_t)ui_style_px(style);
    if (cp >= 0x20u && cp <= 0x7Eu)
        return ((int32_t)s_ascii_w32[cp - 0x20u] * sz + 16) >> 5;
    if (cp >= 0x2E80u)
        return sz; /* Fullwidth CJK Hanzi / punctuation */
    return (sz * 18 + 16) >> 5;
}

static int32_t ui_measure_text_span(uint8_t style, const char *s, const char *end) {
    if (!s) return 0;
    const uint8_t *p = (const uint8_t *)s;
    const uint8_t *e = (const uint8_t *)end;
    int32_t cx = 0;
    while (*p && (!e || p < e)) {
        uint32_t cp = ui_next_utf8(&p);
        cx += ui_char_width_px((uint32_t)style, cp);
    }
    return cx;
}

int32_t s5_ui_gfx_measure_text(uint8_t style, const char *s) {
    return ui_measure_text_span(style, s, 0);
}

static void ui_draw_fdl_str(int32_t surf_h, uint32_t color_id, uint32_t style,
                            int32_t x, int32_t y_top, const char *utf8) {
    if (!utf8 || !utf8[0] || !ui_fdl_ready())
        return;

    uint8_t sz = ui_style_px(style);
    uint8_t desc[12] = { sz, sz, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    uint32_t path = s5_fw_text_create_path(desc, utf8);
    if (path == 0u)
        return;

    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);
    s5_fw_vg_load_identity();
    s5_fw_vg_translate(ui_i32_to_f32(x), ui_i32_to_f32(surf_h - y_top));
    s5_fw_vg_scale(F32_1_0, F32_NEG_1_0);
    (void)s5_fw_text_draw_path(desc, path, ui_color_rgba(color_id));
    s5_fw_text_release_path(path);

    /* Restore identity path matrix & our persistent fill/stroke paints (0x072A09F0 destroys its temp paint!) */
    s5_fw_vg_load_identity();
    s5_fw_vg_set_paint(g_ui_state.paint_fill, VG_FILL_PATH);
    s5_fw_vg_set_paint(g_ui_state.paint_stroke, VG_STROKE_PATH);
}

static void ui_draw_text_col(int32_t surf_h, uint32_t color_id, uint32_t style,
                             int32_t x, int32_t y_top, const char *s) {
    ui_draw_fdl_str(surf_h, color_id, style, x, y_top, s);
}

/* Overflow-safe UTF-8 text drawer: guarantees text stays inside [x, x + max_w].
 * Automatically truncates at a valid UTF-8 codepoint boundary with "..." in a single FDL draw! */
static void ui_draw_text_fit(int32_t surf_h, uint32_t color_id, uint32_t style,
                             int32_t x, int32_t y_top, int32_t max_w, int align_right, const char *s) {
    if (!s || !s[0] || max_w <= 0) return;
    int32_t full_w = ui_measure_text_span((uint8_t)style, s, 0);
    if (full_w <= max_w) {
        int32_t draw_x = align_right ? (x + max_w - full_w) : x;
        ui_draw_fdl_str(surf_h, color_id, style, draw_x, y_top, s);
        return;
    }

    int32_t ell_w = ui_measure_text_span((uint8_t)style, "...", 0);
    if (ell_w > max_w) return;

    int32_t budget = max_w - ell_w;
    char tmp[128];
    const uint8_t *p = (const uint8_t *)s;
    const char *cut = s;
    int32_t cx = 0;
    while (*p) {
        const uint8_t *prev = p;
        uint32_t cp = ui_next_utf8(&p);
        int32_t adv = ui_char_width_px(style, cp);
        if (cx + adv > budget || (uint32_t)((const char *)p - s) > sizeof(tmp) - 4u) {
            cut = (const char *)prev;
            break;
        }
        cx += adv;
        cut = (const char *)p;
    }

    uint32_t n = 0u;
    const char *sp = s;
    while (sp < cut && n + 4u < sizeof(tmp))
        tmp[n++] = *sp++;
    tmp[n++] = '.';
    tmp[n++] = '.';
    tmp[n++] = '.';
    tmp[n]   = '\0';

    int32_t drawn_w = cx + ell_w;
    int32_t draw_x = align_right ? (x + max_w - drawn_w) : x;
    if (draw_x < x) draw_x = x;
    ui_draw_fdl_str(surf_h, color_id, style, draw_x, y_top, tmp);
}

/* Public HUD-friendly OpenVG helpers (exposed via S5CoreApi) */
void s5_ui_gfx_fill_rrect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t rgba8) {
    if (!g_ui_state.gpu_ready || !g_ui_state.paint_fill)
        return;
    uint32_t col[4] = {
        ui_u8_to_f32((uint8_t)((rgba8 >> 24) & 0xFFu)),
        ui_u8_to_f32((uint8_t)((rgba8 >> 16) & 0xFFu)),
        ui_u8_to_f32((uint8_t)((rgba8 >>  8) & 0xFFu)),
        ui_u8_to_f32((uint8_t)((rgba8      ) & 0xFFu)),
    };
    ui_set_solid(g_ui_state.paint_fill, col);
    ui_draw_rrect(s_cur_surf_h, x, y, w, h, r, VG_FILL_PATH);
}

void s5_ui_gfx_draw_text(int32_t x, int32_t y, uint8_t style, uint8_t color_id, const char *utf8) {
    if (!g_ui_state.gpu_ready)
        return;
    ui_draw_text_col(s_cur_surf_h, (uint32_t)color_id, (uint32_t)style, x, y, utf8);
}

void s5_ui_gfx_draw_rgba8888(int32_t x, int32_t y_top, int32_t w, int32_t h, const uint32_t *rgba_128aligned) {
    if (!g_ui_state.gpu_ready || !rgba_128aligned || w <= 0 || h <= 0)
        return;
    /* Panasonic DMP hardware requirement (0x065E7BFE): 128B-aligned buffer, w%16==0, h%8==0 */
    if ((((uintptr_t)rgba_128aligned) & 0x7Fu) != 0u || (w & 15) != 0 || (h & 7) != 0)
        return;
    uint32_t bytes = (uint32_t)w * (uint32_t)h * 4u;
    s5_dcache_clean((uint32_t)(uintptr_t)rgba_128aligned, bytes);
    uint32_t img = s5_fw_vg_create_std_img_dmp(
        VG_FMT_SRGBA_8888_PRE, w, h, bytes, rgba_128aligned, VG_IMAGE_QUAL_BETTER
    );
    if (img == 0u) return;
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_IMAGE_U2S);
    s5_fw_vg_load_identity();
    s5_fw_vg_translate(ui_i32_to_f32(x), ui_i32_to_f32(s_cur_surf_h - y_top - h));
    s5_fw_vg_draw_subimg_dmp(img, 0, 0, w, h);
    s5_fw_vg_finish();
    s5_fw_vg_destroy_image(img);
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);
}

static void ui_fmt_page_counter(char *dst, uint32_t max_len, uint32_t cur_p, uint32_t tot_p) {
    if (max_len < 6u) return;
    if (cur_p > 99u) cur_p = 99u;
    if (tot_p > 99u) tot_p = 99u;
    uint32_t p = 0u;
    if (cur_p >= 10u) dst[p++] = (char)('0' + (cur_p / 10u));
    dst[p++] = (char)('0' + (cur_p % 10u));
    dst[p++] = '/';
    if (tot_p >= 10u) dst[p++] = (char)('0' + (tot_p / 10u));
    dst[p++] = (char)('0' + (tot_p % 10u));
    dst[p] = '\0';
}

/* ========================= MODAL DIALOG / POPUP RENDERER ========================= */

static void ui_render_dialog(int32_t vp_w, int32_t vp_h, int32_t surf_w, int32_t surf_h,
                             const S5UiDialogView *dlg) {
    if (!dlg || !dlg->active) return;

    /* 1. Dimmed full-screen scrim so popup stands out cleanly over menu or viewfinder */
    ui_fill_solid_rect(surf_h, 0, 0, surf_w, surf_h, C_DIALOG_SCRIM);

    /* 2. Centered floating dark card with solid Lumix amber border (centered inside visible viewport!) */
    int32_t dw = (vp_w >= 680) ? 640 : (vp_w - 48);
    int32_t dh = 286;
    int32_t dx = (vp_w - dw) / 2;
    int32_t dy = (vp_h - dh) / 2;

    ui_set_solid(g_ui_state.paint_fill, C_DIALOG_BG);
    ui_set_solid(g_ui_state.paint_stroke, C_HIGHLIGHT);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_2_0);
    ui_draw_rrect(surf_h, dx, dy, dw, dh, 10, VG_FILL_PATH | VG_STROKE_PATH);

    /* 3. Dialog Header & Hairline */
    ui_fill_solid_rect(surf_h, dx + 22, dy + 18, 5, 28, C_HIGHLIGHT);
    ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, 0u, dx + 36, dy + 16, dw - 56, 0, dlg->title);
    ui_fill_solid_rect(surf_h, dx + 18, dy + 62, dw - 36, 1, C_DIVIDER_HI);

    /* 4. Multi-line Message Body (up to 3 lines split on '\n', overflow-safe) */
    const char *p = dlg->message;
    int32_t line_y = dy + 78;
    for (int line = 0; line < 3 && p && *p; ++line) {
        char lbuf[96];
        uint32_t n = 0u;
        while (*p && *p != '\n' && n + 1u < sizeof(lbuf)) {
            if (*p != '\r') lbuf[n++] = *p;
            p++;
        }
        lbuf[n] = '\0';
        if (*p == '\n') p++;
        ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, 0u, dx + 26, line_y, dw - 52, 0, lbuf);
        line_y += 38;
    }

    /* 5. Action Buttons (1 centered or 2 side-by-side) */
    int32_t by = dy + dh - 68;
    int32_t bh = 48;
    int32_t bw = 200;
    uint32_t cnt = (dlg->btn_count == 2u) ? 2u : 1u;

    for (uint32_t b = 0u; b < cnt; ++b) {
        int32_t bx;
        if (cnt == 1u) {
            bx = dx + (dw - bw) / 2;
        } else {
            int32_t gap = 28;
            int32_t total_w = bw * 2 + gap;
            bx = dx + (dw - total_w) / 2 + (int32_t)b * (bw + gap);
        }

        int focused = (b == dlg->focus_btn);
        if (focused) {
            ui_set_solid(g_ui_state.paint_fill, C_HIGHLIGHT);
            ui_draw_rrect(surf_h, bx, by, bw, bh, 6, VG_FILL_PATH);
        } else {
            ui_set_solid(g_ui_state.paint_fill, C_KEYCAP_BG);
            ui_set_solid(g_ui_state.paint_stroke, C_KEYCAP_BD);
            s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_1_5);
            ui_draw_rrect(surf_h, bx, by, bw, bh, 6, VG_FILL_PATH | VG_STROKE_PATH);
        }

        int32_t tw = s5_ui_gfx_measure_text(0u, dlg->btn_labels[b]);
        int32_t btn_pad = 10;
        if (tw <= bw - 2 * btn_pad) {
            ui_draw_text_col(surf_h, focused ? S5_UI_COL_DARK : S5_UI_COL_WHITE, 0u,
                             bx + (bw - tw) / 2, by + 7, dlg->btn_labels[b]);
        } else {
            ui_draw_text_fit(surf_h, focused ? S5_UI_COL_DARK : S5_UI_COL_WHITE, 0u,
                             bx + btn_pad, by + 7, bw - 2 * btn_pad, 0, dlg->btn_labels[b]);
        }
    }
}

/* ========================= MAIN CONTROL PANEL RENDERER (PURE BLACK + LEFT L1/L2 RAILS, NO FOOTER) ========================= */

static void ui_render_panel(int32_t vp_w, int32_t vp_h, int32_t surf_w, int32_t surf_h) {
    uint32_t cursor = 0u, scroll_top = 0u, depth = 1u;
    S5UiHandle nav_stack[S5_UI_NAV_DEPTH];
    s5_ui_get_rail_view(&s_render_rail);
    s5_ui_get_nav_view(&cursor, &scroll_top, nav_stack, &depth);
    S5UiHandle cur_page = nav_stack[depth - 1u];

    uint32_t total_items = s5_ui_collect_visible_items(cur_page, s_render_vis_ids, S5_UI_MAX_ITEMS);

    /* 1. Fixed Full-Screen Pure Black Backdrop via hardware vgClear()
     *    (ignores mask, blend & matrices — 100.0% opaque coverage on every frame!) */
    s5_fw_vg_setfv(VG_CLEAR_COLOR, 4, C_BLACK);
    s5_fw_vg_clear(0, 0, surf_w, surf_h);

    /* 2. Top Header Bar (y=0..64) — Fixed "Luminol" Title and Page Counter */
    int32_t hdr_h = 64;
    ui_fill_solid_rect(surf_h, 0, hdr_h, vp_w, 1, C_DIVIDER_HI);
    ui_fill_solid_rect(surf_h, 20, 17, 5, 30, C_HIGHLIGHT);
    ui_draw_text_col(surf_h, S5_UI_COL_WHITE, 0u, 36, 15, "Luminol");

    /* Header right: dynamic page counter */
    uint32_t total_pages = (total_items == 0u) ? 1u : ((total_items + S5_UI_ROWS_PER_PAGE - 1u) / S5_UI_ROWS_PER_PAGE);
    uint32_t cur_p = (cursor / S5_UI_ROWS_PER_PAGE) + 1u;
    if (cur_p > total_pages) cur_p = total_pages;
    char ptxt[12];
    ui_fmt_page_counter(ptxt, sizeof(ptxt), cur_p, total_pages);

    int32_t pw = s5_ui_gfx_measure_text(1u, ptxt);
    int32_t px = vp_w - 24 - pw;
    ui_draw_text_col(surf_h, S5_UI_COL_MUTED, 1u, px, 19, ptxt);

    /* 3. Left Primary Vertical Rail (L1 一级菜单纵向条, x=0..163, y=65..vp_h) */
    int32_t l1_w = 164;
    int32_t rail_y0 = 72;
    int32_t rail_h  = 70;
    int32_t rail_step = 78;

    ui_fill_solid_rect(surf_h, l1_w, hdr_h + 1, 1, vp_h - (hdr_h + 1), C_DIVIDER);
    uint32_t l1_vis = (s_render_rail.l1_count > s_render_rail.l1_scroll)
        ? (uint32_t)(s_render_rail.l1_count - s_render_rail.l1_scroll) : 0u;
    if (l1_vis > S5_UI_RAIL_ROWS_MAX) l1_vis = S5_UI_RAIL_ROWS_MAX;

    for (uint32_t r = 0u; r < l1_vis; ++r) {
        uint32_t idx = (uint32_t)s_render_rail.l1_scroll + r;
        int32_t ty = rail_y0 + (int32_t)r * rail_step;
        int is_act = (idx == s_render_rail.l1_sel);
        int is_foc = (is_act && s_render_rail.focus_zone == S5_UI_FOCUS_L1);
        uint32_t tcol = S5_UI_COL_MUTED;

        if (is_foc) {
            ui_fill_solid_rect(surf_h, 0, ty, l1_w, rail_h, C_HIGHLIGHT);
            tcol = S5_UI_COL_DARK;
        } else if (is_act) {
            ui_fill_solid_rect(surf_h, 0, ty, l1_w, rail_h, C_TAB_ACT);
            ui_fill_solid_rect(surf_h, 0, ty, 5, rail_h, C_HIGHLIGHT);
            tcol = S5_UI_COL_WHITE;
        } else {
            ui_fill_solid_rect(surf_h, 14, ty + rail_h - 1, l1_w - 28, 1, C_DIVIDER);
        }

        const char *tname = s5_ui_get_page_title(s_render_rail.l1_ids[idx]);
        ui_draw_text_fit(surf_h, tcol, 0u, 16, ty + 18, l1_w - 26, 0, tname);
    }

    /* 4. Optional Left Secondary Vertical Rail (L2 二级菜单纵向条, x=165..327)
     *    Automatically rendered ONLY when the selected L1 tab has L2 sub-tabs! */
    int32_t l2_x = l1_w + 1;
    int32_t l2_w = 163;
    if (s_render_rail.has_l2) {
        ui_fill_solid_rect(surf_h, l2_x + l2_w, hdr_h + 1, 1, vp_h - (hdr_h + 1), C_DIVIDER);
        uint32_t l2_vis = (s_render_rail.l2_count > s_render_rail.l2_scroll)
            ? (uint32_t)(s_render_rail.l2_count - s_render_rail.l2_scroll) : 0u;
        if (l2_vis > S5_UI_RAIL_ROWS_MAX) l2_vis = S5_UI_RAIL_ROWS_MAX;

        for (uint32_t r = 0u; r < l2_vis; ++r) {
            uint32_t idx = (uint32_t)s_render_rail.l2_scroll + r;
            int32_t ty = rail_y0 + (int32_t)r * rail_step;
            int is_act = (idx == s_render_rail.l2_sel);
            int is_foc = (is_act && s_render_rail.focus_zone == S5_UI_FOCUS_L2);
            uint32_t tcol = S5_UI_COL_MUTED;

            if (is_foc) {
                ui_fill_solid_rect(surf_h, l2_x, ty, l2_w, rail_h, C_HIGHLIGHT);
                tcol = S5_UI_COL_DARK;
            } else if (is_act && s_render_rail.focus_zone == S5_UI_FOCUS_LIST) {
                ui_fill_solid_rect(surf_h, l2_x, ty, l2_w, rail_h, C_TAB_ACT);
                ui_fill_solid_rect(surf_h, l2_x, ty, 4, rail_h, C_HIGHLIGHT);
                tcol = S5_UI_COL_WHITE;
            } else if (is_act) {
                ui_fill_solid_rect(surf_h, l2_x, ty, l2_w, rail_h, C_TAB_PREVIEW);
                ui_fill_solid_rect(surf_h, l2_x, ty, 3, rail_h, C_DIVIDER_HI);
                tcol = S5_UI_COL_WHITE;
            } else {
                ui_fill_solid_rect(surf_h, l2_x + 14, ty + rail_h - 1, l2_w - 28, 1, C_DIVIDER);
            }

            const char *tname = s5_ui_get_page_title(s_render_rail.l2_ids[idx]);
            ui_draw_text_fit(surf_h, tcol, 0u, l2_x + 16, ty + 18, l2_w - 26, 0, tname);
        }
    }

    /* 5. Right Main Content List (7 rows/page, ZERO bottom footer bar!) */
    int32_t rx = s_render_rail.has_l2 ? (l2_x + l2_w + 14) : (l1_w + 16);
    int32_t rw = vp_w - rx - 36;
    int32_t ry0 = 72;
    int32_t rh = 70;
    int32_t rstep = 78;

    uint32_t rows_to_draw = (total_items > scroll_top) ? (total_items - scroll_top) : 0u;
    if (rows_to_draw > S5_UI_ROWS_PER_PAGE) rows_to_draw = S5_UI_ROWS_PER_PAGE;

    g_ui_diag.rx = rx;
    g_ui_diag.rw = rw;
    g_ui_diag.row_count = (rows_to_draw > S5_UI_DIAG_MAX_ROWS) ? (uint8_t)S5_UI_DIAG_MAX_ROWS : (uint8_t)rows_to_draw;

    if (rows_to_draw == 0u) {
        const char *empty_msg = "当前分类暂无项目";
        int32_t ew = s5_ui_gfx_measure_text(0u, empty_msg);
        ui_draw_text_col(surf_h, S5_UI_COL_MUTED, 0u, rx + (rw - ew) / 2, vp_h / 2 - 14, empty_msg);
    }

    int list_focused = (s_render_rail.focus_zone == S5_UI_FOCUS_LIST);
    for (uint32_t r = 0u; r < rows_to_draw; ++r) {
        uint32_t idx = scroll_top + r;
        S5UiHandle item_id = s_render_vis_ids[idx];
        const S5UiItemSpec *sp = s5_ui_get_item_spec(item_id);
        if (!sp) continue;

        int32_t ry = ry0 + (int32_t)r * rstep;
        int sel = (list_focused && idx == cursor);

        if (sel) {
            ui_fill_solid_rect(surf_h, rx, ry, rw, rh, C_HIGHLIGHT);
        } else {
            ui_fill_solid_rect(surf_h, rx, ry + rh - 1, rw, 1, C_DIVIDER);
        }

        uint32_t lbl_col = sel ? S5_UI_COL_DARK
                               : ((sp->flags & S5_UI_FLAG_DISABLED) ? S5_UI_COL_MUTED : S5_UI_COL_WHITE);

        char vbuf[S5_UI_VAL_TEXT_MAX];
        int is_active = 0;
        s5_ui_format_item_value(item_id, vbuf, sizeof(vbuf), &is_active);

        int show_chevron = (sp->kind != S5_UI_INFO);
        uint32_t val_col = sel ? S5_UI_COL_DARK
                               : (is_active ? S5_UI_COL_WHITE : S5_UI_COL_MUTED);

        int32_t pad_l = 18;
        int32_t val_right_pad = show_chevron ? 44 : 22;
        int32_t lbl_x = rx + pad_l;
        int32_t val_right_x = rx + rw - val_right_pad;
        int32_t content_w = val_right_x - lbl_x;
        int32_t text_y = ry + 18;

        if (vbuf[0] == '\0') {
            ui_draw_text_fit(surf_h, lbl_col, 0u, lbl_x, text_y, content_w, 0, sp->label);
            if (r < S5_UI_DIAG_MAX_ROWS) {
                g_ui_diag.rows[r].lw = s5_ui_gfx_measure_text(0u, sp->label);
                g_ui_diag.rows[r].vw = 0;
                g_ui_diag.rows[r].lbl_w = content_w;
                g_ui_diag.rows[r].val_w = 0;
                g_ui_diag.rows[r].val_rx = val_right_x;
            }
        } else {
            int32_t min_gap = 16;
            int32_t avail = content_w - min_gap;
            if (avail < 0) avail = 0;
            int32_t lw = s5_ui_gfx_measure_text(0u, sp->label);
            int32_t vw = s5_ui_gfx_measure_text(0u, vbuf);
            int32_t lbl_w, val_w;
            if (lw + vw <= avail) {
                lbl_w = lw;
                val_w = vw;
            } else {
                int32_t half = avail / 2;
                if (lw <= half) {
                    lbl_w = lw;
                    val_w = avail - lw;
                } else if (vw <= half) {
                    val_w = vw;
                    lbl_w = avail - vw;
                } else {
                    lbl_w = half;
                    val_w = avail - half;
                }
            }
            if (r < S5_UI_DIAG_MAX_ROWS) {
                g_ui_diag.rows[r].lw = lw;
                g_ui_diag.rows[r].vw = vw;
                g_ui_diag.rows[r].lbl_w = lbl_w;
                g_ui_diag.rows[r].val_w = val_w;
                g_ui_diag.rows[r].val_rx = val_right_x;
            }
            ui_draw_text_fit(surf_h, lbl_col, 0u, lbl_x, text_y, lbl_w, 0, sp->label);
            ui_draw_text_fit(surf_h, val_col, 0u, val_right_x - val_w, text_y, val_w, 1, vbuf);
        }

        if (show_chevron)
            ui_draw_chevron(surf_h, rx + rw - 20, ry + rh / 2, sel ? C_DARK_ICON : C_MUTED_ICON);
    }

    /* 6. Right Vertical Scrollbar (full height, y=74..vp_h-20) */
    if (total_items > 1u) {
        int32_t trk_h = vp_h - 94;
        if (trk_h < 120) trk_h = 120;
        ui_fill_solid_rect(surf_h, vp_w - 20, 74, 6, trk_h, C_TRACK);
        int32_t inner_h = trk_h - 4;
        int32_t thumb_h = (total_items > S5_UI_ROWS_PER_PAGE)
            ? ((inner_h * (int32_t)S5_UI_ROWS_PER_PAGE) / (int32_t)total_items)
            : 110;
        if (thumb_h < 48) thumb_h = 48;
        int32_t thumb_y = 76 + ((inner_h - thumb_h) * (int32_t)cursor) / (int32_t)(total_items - 1u);
        ui_fill_solid_rect(surf_h, vp_w - 20, thumb_y, 6, thumb_h, C_THUMB);
    }

    /* 7. Optional Floating Toast Banner (shown ONLY when active; NO permanent bottom button bar!) */
    const char *toast = s5_ui_get_active_toast();
    if (toast) {
        int32_t tw = s5_ui_gfx_measure_text(1u, toast) + 32;
        if (tw > rw) tw = rw;
        int32_t tx = rx + (rw - tw) / 2;
        if (tx < 16) tx = 16;
        int32_t ty = vp_h - 48;
        ui_set_solid(g_ui_state.paint_fill, C_TOAST_BG);
        ui_set_solid(g_ui_state.paint_stroke, C_HIGHLIGHT);
        s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_1_5);
        ui_draw_rrect(surf_h, tx, ty, tw, 38, 6, VG_FILL_PATH | VG_STROKE_PATH);
        ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, 1u, tx + 16, ty + 6, tw - 32, 0, toast);
    }
}

/* Query the physically visible scanout viewport inside the EGL surface from Panasonic postboot1
 * display table @ 0x0B352DE8 (stride 0x38, verified in 05_postboot1.bin @ 0x07287DE4 & 0x0728823E):
 *   On DC-S5 Rear LCD (mode 0), EGL surface is 1024x768 (tile-aligned), while LCD hardware scanout
 *   displays ONLY top-left 960x640 (x in [0,960), y_top in [0,640), OpenVG vg_y in [128,768)).
 *   On EVF (mode 1) it is 1024x768; on HDMI it is 1280x720 / 1920x1080. */
static void ui_resolve_visible_viewport(uint32_t surf, int32_t surf_w, int32_t surf_h,
                                        int32_t *out_vp_w, int32_t *out_vp_h) {
    int32_t vp_w = surf_w;
    int32_t vp_h = surf_h;
#ifndef S5_HOST_TEST
    uint32_t disp_idx = *(const volatile uint32_t *)(uintptr_t)0x0B14BFC0u;
    uint32_t mode0    = *(const volatile uint32_t *)(uintptr_t)0x0B14BFC8u;
    g_ui_diag.pb1_osd_w    = *(const volatile uint16_t *)(uintptr_t)0x0B3742ECu;
    g_ui_diag.pb1_osd_h    = *(const volatile uint16_t *)(uintptr_t)0x0B3742EEu;
    g_ui_diag.pb1_mode_idx = ((disp_idx & 0xFFu) << 8) | (mode0 & 0xFFu);
    g_ui_diag.pb1_vp_w     = 0u;
    g_ui_diag.pb1_vp_h     = 0u;

    int matched = 0;
    for (uint32_t i = 0u; i < 2u; ++i) {
        const volatile uint32_t *d = (const volatile uint32_t *)(uintptr_t)(0x0B352DE8u + i * 0x38u);
        uint32_t win_ptr = d[11]; /* +0x2C: S5EglWin* (win[1] == egl_surf) */
        if (win_ptr >= 0x08000000u && win_ptr < 0x10000000u && (win_ptr & 3u) == 0u) {
            uint32_t win_surf = *(const volatile uint32_t *)(uintptr_t)(win_ptr + 4u);
            if (win_surf == surf) {
                uint32_t vw = d[6]; /* +0x18: vis_w */
                uint32_t vh = d[7]; /* +0x1C: vis_h */
                g_ui_diag.pb1_vp_w = vw;
                g_ui_diag.pb1_vp_h = vh;
                if (vw >= 320u && vw <= (uint32_t)surf_w && vh >= 240u && vh <= (uint32_t)surf_h) {
                    vp_w = (int32_t)vw;
                    vp_h = (int32_t)vh;
                    matched = 1;
                    break;
                }
            }
        }
    }
    if (!matched && disp_idx < 2u) {
        const volatile uint32_t *d = (const volatile uint32_t *)(uintptr_t)(0x0B352DE8u + disp_idx * 0x38u);
        if (d[12] == (uint32_t)surf_w && d[13] == (uint32_t)surf_h) {
            uint32_t vw = d[6];
            uint32_t vh = d[7];
            g_ui_diag.pb1_vp_w = vw;
            g_ui_diag.pb1_vp_h = vh;
            if (vw >= 320u && vw <= (uint32_t)surf_w && vh >= 240u && vh <= (uint32_t)surf_h) {
                vp_w = (int32_t)vw;
                vp_h = (int32_t)vh;
            }
        }
    }
#else
    (void)surf;
#endif
    *out_vp_w = vp_w;
    *out_vp_h = vp_h;
}

/* ========================= EGL SWAP ENTRYPOINT (COMPLETE STATE SAVE/RESTORE) ========================= */

void s5_ui_render_overlay(uint32_t dpy, uint32_t surf) {
    const S5UiDialogView *dlg = s5_ui_get_active_dialog();
    if (!g_ui_state.visible && !dlg && !s5_ui_has_active_huds())
        return;

    /* 0. Re-entrancy & strict EGL API / Context / Surface pre-flight validation!
     *    Prevents drawing into OpenGL ES contexts, unbound contexts, or secondary surfaces. */
#ifndef S5_HOST_TEST
    if (__sync_lock_test_and_set(&s_render_busy, 1u) != 0u) {
        g_ui_state.render_skip_cnt++;
        s5_ui_diag_event("SKIP", S5_UI_SKIP_REENTRANT, dpy, surf);
        return;
    }
#else
    if (s_render_busy) {
        g_ui_state.render_skip_cnt++;
        return;
    }
    s_render_busy = 1u;
#endif

    uint32_t cur_api  = s5_fw_egl_query_api();
    uint32_t cur_ctx  = s5_fw_egl_get_current_ctx();
    uint32_t cur_draw = s5_fw_egl_get_current_surf(EGL_DRAW);
    g_ui_diag.last_api       = cur_api;
    g_ui_diag.last_ctx       = cur_ctx;
    g_ui_diag.last_draw_surf = cur_draw;

    if (cur_api != EGL_OPENVG_API) {
        g_ui_state.render_skip_cnt++;
        s5_ui_diag_event("SKIP", S5_UI_SKIP_NOT_VG_API, cur_api, surf);
        goto out_unlock;
    }
    if (cur_ctx == 0u) {
        g_ui_state.render_skip_cnt++;
        s5_ui_diag_event("SKIP", S5_UI_SKIP_NO_CTX, dpy, surf);
        goto out_unlock;
    }
    if (cur_draw != 0u && cur_draw != surf) {
        g_ui_state.render_skip_cnt++;
        s5_ui_diag_event("SKIP", S5_UI_SKIP_SURF_MISMATCH, cur_draw, surf);
        goto out_unlock;
    }

    int32_t surf_w = 960, surf_h = 640;
    int32_t qw = 0, qh = 0;
    uint32_t qw_ok = s5_fw_egl_query_surface(dpy, surf, EGL_WIDTH, &qw);
    uint32_t qh_ok = s5_fw_egl_query_surface(dpy, surf, EGL_HEIGHT, &qh);
    if (qw_ok && qw >= 320 && qw <= 1920)  surf_w = qw;
    if (qh_ok && qh >= 240 && qh <= 1200)  surf_h = qh;
    int32_t vp_w = surf_w, vp_h = surf_h;
    ui_resolve_visible_viewport(surf, surf_w, surf_h, &vp_w, &vp_h);
    /* OpenVG bottom-up Y flip MUST use full EGL surf_h (768), while layout uses visible vp_w x vp_h (960x640)! */
    s_cur_surf_h = surf_h;

    /* Capture any pre-existing OpenVG error before our overlay touches state */
    (void)ui_check_vg_err(S5_UI_VG_STAGE_PRE, cur_ctx, surf);

    /* 1. Save ALL 13 scalar/paint OpenVG 1.1 states + VG_CLEAR_COLOR + 4 matrices */
    int32_t  prev_masking = s5_fw_vg_geti(VG_MASKING);
    int32_t  prev_scissor = s5_fw_vg_geti(VG_SCISSORING);
    int32_t  prev_ctrans  = s5_fw_vg_geti(VG_COLOR_TRANSFORM);
    int32_t  prev_mmode   = s5_fw_vg_geti(VG_MATRIX_MODE);
    int32_t  prev_blend   = s5_fw_vg_geti(VG_BLEND_MODE);
    int32_t  prev_imode   = s5_fw_vg_geti(VG_IMAGE_MODE);
    int32_t  prev_rqual   = s5_fw_vg_geti(VG_RENDERING_QUALITY);
    int32_t  prev_iqual   = s5_fw_vg_geti(VG_IMAGE_QUALITY);
    int32_t  prev_frule   = s5_fw_vg_geti(VG_FILL_RULE);
    int32_t  prev_join    = s5_fw_vg_geti(VG_STROKE_JOIN_STYLE);
    uint32_t prev_lw_f32  = s5_fw_vg_getf(VG_STROKE_LINE_WIDTH);
    uint32_t prev_pfill   = s5_fw_vg_get_paint(VG_FILL_PATH);
    uint32_t prev_pstrk   = s5_fw_vg_get_paint(VG_STROKE_PATH);
    uint32_t prev_clear[4] = { 0u, 0u, 0u, 0u };
    s5_fw_vg_getfv(VG_CLEAR_COLOR, 4, prev_clear);

    uint32_t mat_path[9], mat_img[9], mat_fpaint[9], mat_spaint[9];
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);   s5_fw_vg_get_matrix(mat_path);   s5_fw_vg_load_identity();
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_IMAGE_U2S);  s5_fw_vg_get_matrix(mat_img);    s5_fw_vg_load_identity();
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_FILL_P2U);   s5_fw_vg_get_matrix(mat_fpaint); s5_fw_vg_load_identity();
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_STROKE_P2U); s5_fw_vg_get_matrix(mat_spaint); s5_fw_vg_load_identity();

    /* Capture real-hardware EGL / OpenVG / postboot1 viewport telemetry into RAM (zero I/O in EGL!) */
    g_ui_diag.dpy          = dpy;
    g_ui_diag.surf         = surf;
    g_ui_diag.qw_ok        = qw_ok;
    g_ui_diag.qw_val       = qw;
    g_ui_diag.qh_ok        = qh_ok;
    g_ui_diag.qh_val       = qh;
    g_ui_diag.used_w       = vp_w;
    g_ui_diag.used_h       = vp_h;
    g_ui_diag.prev_masking = prev_masking;
    g_ui_diag.prev_scissor = prev_scissor;
    g_ui_diag.prev_ctrans  = prev_ctrans;
    g_ui_diag.mat_path_sx  = mat_path[0];
    g_ui_diag.mat_path_sy  = mat_path[4];
    g_ui_diag.mat_path_tx  = mat_path[6];
    g_ui_diag.mat_path_ty  = mat_path[7];
    g_ui_diag.mat_img_sx   = mat_img[0];
    g_ui_diag.mat_img_sy   = mat_img[4];
    g_ui_diag.mat_img_tx   = mat_img[6];
    g_ui_diag.mat_img_ty   = mat_img[7];
    if (!g_ui_diag.captured) {
        g_ui_diag.captured = 1u;
        g_ui_diag.need_flush = 1u;
    }

    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);
    s5_fw_vg_seti(VG_MASKING, 0);
    s5_fw_vg_seti(VG_SCISSORING, 0);
    s5_fw_vg_seti(VG_COLOR_TRANSFORM, 0);
    s5_fw_vg_seti(VG_BLEND_MODE, (int32_t)VG_BLEND_SRC_OVER);
    s5_fw_vg_seti(VG_IMAGE_MODE, (int32_t)VG_DRAW_IMAGE_NORMAL);
    s5_fw_vg_seti(VG_RENDERING_QUALITY, (int32_t)VG_RENDERING_BETTER);
    s5_fw_vg_seti(VG_IMAGE_QUALITY, (int32_t)VG_IMAGE_QUAL_BETTER);
    s5_fw_vg_seti(VG_FILL_RULE, (int32_t)VG_NON_ZERO);

    /* 2. Ensure context-matched GPU paints & 128B-aligned zero-copy glyph cache image.
     *    CRITICAL: If asset creation fails, abort BEFORE vgClear() so we NEVER black-screen! */
    int paints_swapped = 0;
    if (!ui_ensure_gpu_assets(dpy, cur_ctx)) {
        g_ui_state.render_skip_cnt++;
        s5_ui_diag_event("SKIP", S5_UI_SKIP_INIT_FAIL, cur_ctx, surf);
        goto out_restore;
    }
    (void)ui_check_vg_err(S5_UI_VG_STAGE_INIT, cur_ctx, surf);

    s5_fw_vg_set_paint(g_ui_state.paint_fill, VG_FILL_PATH);
    s5_fw_vg_set_paint(g_ui_state.paint_stroke, VG_STROKE_PATH);
    paints_swapped = 1;
    if (ui_check_vg_err(S5_UI_VG_STAGE_SAVE, cur_ctx, surf) != 0u) {
        /* Handle rejected (e.g. context was recycled outside our hook) -> force reinit next frame! */
        ui_reset_gpu_handles();
        goto out_restore;
    }

    /* 3. Render Control Panel + active HUD overlays (so conversion progress & previews show inside menu too!),
     *    then float Modal Dialog Popup on top! */
    if (g_ui_state.visible)
        ui_render_panel(vp_w, vp_h, surf_w, surf_h);
    if (s5_ui_has_active_huds())
        s5_ui_render_active_huds(vp_w, vp_h);

    if (dlg)
        ui_render_dialog(vp_w, vp_h, surf_w, surf_h, dlg);

    if (ui_check_vg_err(S5_UI_VG_STAGE_DRAW, cur_ctx, surf) == 0x1000u /* VG_BAD_HANDLE_ERROR */) {
        ui_reset_gpu_handles();
    }

    g_ui_state.render_count++;

out_restore:
    /* 4. Restore ALL OpenVG 1.1 states in strict reverse order */
    s5_fw_vg_setfv(VG_CLEAR_COLOR, 4, prev_clear);
    if (paints_swapped) {
        s5_fw_vg_set_paint(prev_pfill, VG_FILL_PATH);
        s5_fw_vg_set_paint(prev_pstrk, VG_STROKE_PATH);
    }
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, prev_lw_f32);
    s5_fw_vg_seti(VG_STROKE_JOIN_STYLE, prev_join);
    s5_fw_vg_seti(VG_FILL_RULE, prev_frule);
    s5_fw_vg_seti(VG_IMAGE_QUALITY, prev_iqual);
    s5_fw_vg_seti(VG_RENDERING_QUALITY, prev_rqual);
    s5_fw_vg_seti(VG_IMAGE_MODE, prev_imode);
    s5_fw_vg_seti(VG_BLEND_MODE, prev_blend);
    s5_fw_vg_seti(VG_COLOR_TRANSFORM, prev_ctrans);
    s5_fw_vg_seti(VG_SCISSORING, prev_scissor);
    s5_fw_vg_seti(VG_MASKING, prev_masking);
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_STROKE_P2U); s5_fw_vg_load_matrix(mat_spaint);
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_FILL_P2U);   s5_fw_vg_load_matrix(mat_fpaint);
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_IMAGE_U2S);  s5_fw_vg_load_matrix(mat_img);
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);   s5_fw_vg_load_matrix(mat_path);
    s5_fw_vg_seti(VG_MATRIX_MODE, prev_mmode);
    (void)ui_check_vg_err(S5_UI_VG_STAGE_RESTORE, cur_ctx, surf);

out_unlock:
#ifndef S5_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
    __sync_lock_release(&s_render_busy);
#else
    s_render_busy = 0u;
#endif
}
