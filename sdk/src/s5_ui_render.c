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
#include "s5_heap_abi.h"
#include "s5_hook.h"
#include "s5_sdk.h"
#include "common/s5_bits.h"
#include "s5_ui_i18n.h"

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

/* Official Panasonic V2.90 FDL Vector Font Engine (05_postboot1)
 * Ground-truth calibrated via live pvc03v GDB trace on 0x07296AF0 / 0x07296B1C / 0x072A09F0:
 *   Panasonic's official OSD draws in 720x480 logical space with VG_MATRIX_PATH_U2S scale=4/3 (1.3333x)
 *   on the 960x640 LCD. Because Luminol renders in 1:1 physical LCD pixels (scale=1.0), every official
 *   desc=[w,h] is multiplied by 4/3:
 *     - Main / Subpage rows, Subpage title, Drawer options, DISP. body, Dialog: 36 * 4/3 = 48 (cap ~33px)
 *     - Main Menu top category header & Gauge unit:                             30 * 4/3 = 40 (cap ~27px)
 *     - Gauge numeric readout (Headphone Volume):                               95           (cap ~64px)
 *     - Gauge LEVEL label / page counter / toast:                               32           (cap ~22px)
 *     - Gauge scale ticks (100 * 0.2 subpixel * 4/3) & [DISP. X] badge:         27           (cap ~18px) */
/* Dedicated Simplified-Chinese FDL context (adapted from LumiMod/Luminol PR #13):
 *   - 0x0B14BF44: FDL engine handle, 10 font slots
 *   - 0x0B14BF4C: Active mode-1 FDL font context used by 0x072A061C (text_create_path)
 *   - 0x0B14BF50: Active stock font bank ID (0=Base/EN/EU, 1=JA, 2=SC, 3=TC, 4=KR, 5..7=other)
 *   - 0x06F4968C: Stock FDL RTOS semaphore ID (0x00000138)
 *   - Base font (Bank 0): 0x073D7BA4 (0x0005AB81 B, 2,411 glyphs: ASCII + symbols)
 *   - SC font   (Bank 2): [20] osdover NAND 0x4138B4EC (512B-aligned @ 0x4138B400, len 0x000FDC00) */
#define S5_FDL_ENGINE_PTR_VA         0x0B14BF44u
#define S5_FDL_CTX8_PTR_VA           0x0B14BF48u
#define S5_FDL_CTX_PTR_VA            0x0B14BF4Cu
#define S5_FDL_BANK_ID_VA            0x0B14BF50u
#define S5_FDL_SEM_ID_VA             0x06F4968Cu
#define S5_FDL_ENTRY_VA              0x072A09B6u
#define S5_FDL_OPEN_ENTRY_VA         0x072A50BAu
#define S5_FDL_CLOSE_ENTRY_VA        0x072A5206u
#define S5_FDL_BANK_SC               2u
#define S5_FDL_BASE_FONT_VA          0x073D7BA4u
#define S5_FDL_BASE_FONT_SIZE        0x0005AB81u
#define S5_FDL_SC_NAND_ALIGN         0x4138B400u
#define S5_FDL_SC_HDR_OFF            0x000000ECu
#define S5_FDL_SC_FONT_SIZE          0x000FDAE4u
#define S5_FDL_SC_READ_SIZE          0x000FDC00u
#define S5_FDL_RTOS_SYSTIM_VA        0x08AB6394u
#define S5_FDL_CLOSE_WAIT_STEP_MS    2u
#define S5_FDL_CLOSE_WAIT_MAX_ITERS  100u
#define S5_FDL_REOPEN_MAX_FAILS      6u
/* text_create_path internal (0x072A061C, reached via 0x072A09B6 "movs r2,#0; b") brackets ALL of its
 * 0x0B14BF4C reads between these two BLs. We hook both so the SC ctx is swapped in only while the
 * FDL sem is held by OUR create_path call (05_postboot1 V2.90 disassembly):
 *   0x072A066E: bl 0x066C23AC (wai_sem)   0x072A09A6: bl 0x066C2558 (sig_sem)
 * Frame at both BLs: push.w {r0-r2,r4-r11,lr} (48) + vpush {d8} (8) + sub sp,#0xA0 (160) = 216 B,
 * so the saved LR (create_path's return address) sits at caller_sp + 212. */
#define S5_FDL_CP_WAI_CALL_VA        0x072A066Eu
#define S5_FDL_CP_SIG_CALL_VA        0x072A09A6u
#define S5_FDL_CP_WAI_TARGET_VA      0x066C23ACu
#define S5_FDL_CP_SIG_TARGET_VA      0x066C2558u
#define S5_FDL_CP_FRAME_BYTES        216u
#define S5_FDL_CP_SAVED_LR_OFF       212u
#define S5_FDL_CP_MAX_SP_DEPTH       512u
#define S5_CORE_CODE_VA              0x07100000u
#define S5_FDL_SIZE_MAIN       26u  /* Minimal theme Style 0: Header / list labels & values */
#define S5_FDL_SIZE_SUB        20u  /* Minimal theme Style 1: Sub-captions / toast / hints */
#define S5_FDL_SIZE_S5_MAIN    48u  /* S5-Native Style 0: Official 36 * 4/3 = 48 (~33px cap height) */
#define S5_FDL_SIZE_S5_HDR     40u  /* S5-Native Style 2: Official 30 * 4/3 = 40 (Main Menu header & gauge unit) */
#define S5_FDL_SIZE_S5_TITLE   48u  /* S5-Native Style 3: Official 36 * 4/3 = 48 (Power Save Mode blue title) */
#define S5_FDL_SIZE_S5_SUB     32u  /* S5-Native Style 1: Page counter / toast / Gauge LEVEL (~22px cap) */
#define S5_FDL_SIZE_S5_BIG     95u  /* S5-Native Style 5: Headphone Volume large numeric readout (~64px cap) */
#define S5_FDL_SIZE_S5_TICK    27u  /* S5-Native Style 6: Official 100*0.2*4/3 = 27 (ticks & [DISP. X] badge) */

#define S5_UI_STYLE_MAIN         0u
#define S5_UI_STYLE_SUB          1u
#define S5_UI_STYLE_S5_HDR       2u
#define S5_UI_STYLE_S5_TITLE     3u
#define S5_UI_STYLE_S5_VAL       4u
#define S5_UI_STYLE_S5_GAUGE_NUM 5u
#define S5_UI_STYLE_S5_TICK      6u
#define S5_UI_STYLE_S5_BADGE     7u /* Condensed tall [DISP. X] badge text (desc=[29,40] -> 27px cap, 70px width) */

/* Design Tokens — Luminol Minimal Theme (IEEE-754 float32 bit patterns — ZERO FPU/VFP!) */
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

/* Design Tokens — Authentic Panasonic LUMIX S5D V2.90 Palette (pixel-measured from real firmware FB) */
static const uint32_t C_S5_BG[4]          = { F32_0_0,     F32_0_0,     F32_0_0,     F32_1_0 };     /* #000000 */
static const uint32_t C_S5_ZEBRA[4]       = { 0x3D888889u, 0x3D888889u, 0x3D888889u, F32_1_0 };     /* #111111 */
static const uint32_t C_S5_AMBER[4]       = { 0x3F800000u, 0x3F33B3B4u, 0x3DB0B0B1u, F32_1_0 };     /* #FFB316 */
static const uint32_t C_S5_BLUE[4]        = { 0x00000000u, 0x3EDCDCDDu, 0x3F800000u, F32_1_0 };     /* #006EFF */
static const uint32_t C_S5_ICON_MUTED[4]  = { 0x3EC8C8C9u, 0x3EC8C8C9u, 0x3EC8C8C9u, F32_1_0 };     /* #646464 */
static const uint32_t C_S5_FRAME[4]       = { 0x3E70F0F1u, 0x3E70F0F1u, 0x3E70F0F1u, F32_1_0 };     /* #3C3C3C */
static const uint32_t C_S5_SCROLL_TRK[4]  = { 0x3E109091u, 0x3E109091u, 0x3E109091u, F32_1_0 };     /* #242424 */
static const uint32_t C_S5_SCROLL_THM[4]  = { 0x3F0C8C8Du, 0x3F0C8C8Du, 0x3F0C8C8Du, F32_1_0 };     /* #8C8C8C */
static const uint32_t C_S5_SCRIM_80[4]    = { 0x00000000u, 0x00000000u, 0x00000000u, 0x3F4CCCCDu }; /* 80% black scrim */
static const uint32_t C_S5_DRAWER_DIV[4]  = { 0x3E48C8C9u, 0x3E48C8C9u, 0x3E48C8C9u, F32_1_0 };     /* #323232 */
static const uint32_t C_S5_WHITE_FG[4]    = { 0x3F5CDCDDu, 0x3F5CDCDDu, 0x3F5CDCDDu, F32_1_0 };     /* #DCDCDC */
static const uint32_t C_S5_DLG_PANEL[4]   = { F32_0_0,     F32_0_0,     F32_0_0,     F32_1_0 };     /* #000000 pure black dialog */
static const uint32_t C_S5_DLG_BTN_BG[4]  = { 0x3DA0A0A1u, 0x3DA0A0A1u, 0x3DA0A0A1u, F32_1_0 };     /* #141414 (RGB 20,20,20) inactive btn */
static const uint32_t C_S5_GAUGE_OFF[4]   = { 0x3E20A0A1u, 0x3E20A0A1u, 0x3E20A0A1u, F32_1_0 };     /* #282828 unlit gauge bar */
static const uint32_t C_S5_DLG_BTN_BD[4]  = { 0x3EDCDCDDu, 0x3EDCDCDDu, 0x3EDCDCDDu, F32_1_0 };     /* #6E6E6E */
static const uint32_t C_S5_HELP_BD[4]     = { 0x3F3EBEBFu, 0x3F3EBEBFu, 0x3F3EBEBFu, F32_1_0 };     /* #BEBEBE */

static volatile uint32_t s_render_busy = 0u;
typedef struct {
    int16_t x, y, w, h;
    uint16_t command;
} S5UiTouchRegion;

/* Two rails, a content list and header controls are the largest frame. */
static S5UiTouchRegion s_touch_regions[32];
static uint32_t s_touch_region_count;
static uint32_t s_touch_frame;
static uint32_t s_touch_view_w, s_touch_view_h;

static void ui_touch_region(int32_t x, int32_t y, int32_t w, int32_t h,
                            uint32_t kind, uint32_t index) {
    if (w <= 0 || h <= 0 || s_touch_region_count >= sizeof(s_touch_regions) / sizeof(s_touch_regions[0]))
        return;
    S5UiTouchRegion *region = &s_touch_regions[s_touch_region_count++];
    *region = (S5UiTouchRegion){(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h,
                              S5_UI_TOUCH_ACTION(kind, index)};
}

uint16_t s5_ui_touch_hit(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (x == 0u || y == 0u || x > width || y > height || width > 4096u || height > 4096u)
        return 0u;
    if (__sync_lock_test_and_set(&s_render_busy, 1u) != 0u)
        return 0u;
    uint16_t result = 0u;
    if (s_touch_frame == s5_ui_get_touch_epoch() && s_touch_view_w && s_touch_view_h) {
        int32_t px = (int32_t)((x - 1u) * s_touch_view_w / width);
        int32_t py = (int32_t)((y - 1u) * s_touch_view_h / height);
        for (uint32_t i = s_touch_region_count; i > 0u; --i) {
            const S5UiTouchRegion *region = &s_touch_regions[i - 1u];
            if (px < region->x || py < region->y ||
                px >= region->x + region->w || py >= region->y + region->h) continue;
            result = region->command;
            if ((result >> 8) == S5_UI_TOUCH_GAUGE && region->h > 1) {
                /* Top/bottom 16px pad zones snap cleanly to 100% / 0% on real LCD drags */
                int32_t pad = (region->h > 64) ? 16 : 0;
                int32_t top = region->y + pad;
                int32_t bot = region->y + region->h - 1 - pad;
                int32_t cy  = (py < top) ? top : (py > bot) ? bot : py;
                uint32_t value = (bot > top) ? (uint32_t)((bot - cy) * 100 / (bot - top)) : 0u;
                result = S5_UI_TOUCH_ACTION(S5_UI_TOUCH_GAUGE, value);
            }
            break;
        }
    }
    __sync_lock_release(&s_render_busy);
    return result;
}
static int32_t           s_cur_surf_h = 640;
static S5UiHandle        s_render_vis_ids[S5_UI_MAX_ITEMS];
static S5UiRailView      s_render_rail;

#ifndef S5_HOST_TEST
/* Dedicated Simplified-Chinese FDL context for non-CN cameras (UK/EU/US/JP/TC/KR/AR).
 * Keeps Panasonic's 0x0D180800 buffer, 0x0B14BF4C handle, 0x0B14BF50 bank, and UTF-16 OSD untouched!
 * All cross-task FDL state is declared volatile and paired with s5_dmb_sy() barriers. */
static uint8_t *volatile s_sc_font_buf                = 0;
static uint32_t          s_sc_desc[2];
static uint32_t          s_base_desc[2];
static volatile uint32_t s_fdl_sc_ctx                 = 0u;
static volatile uint32_t s_fdl_sc_engine              = 0u;
static volatile uint32_t s_fdl_sc_ctx_hdr0            = 0u;
static volatile uint32_t s_fdl_sc_ctx_hdr2            = 0u;
static volatile uint32_t s_fdl_sc_closing             = 0u;
static volatile uint32_t s_fdl_sc_zombie_ctx          = 0u;
static volatile uint32_t s_fdl_sc_zombie_eng          = 0u;
static volatile uint32_t s_fdl_sc_zombie_hdr0         = 0u;
static volatile uint32_t s_fdl_sc_zombie_hdr2         = 0u;
static volatile uint32_t s_fdl_invalidated_ctx        = 0u;
static uint8_t *volatile s_sc_zombie_font_buf         = 0;
static volatile uint8_t  s_sc_load_failed             = 0u;
static volatile uint32_t s_sc_init_busy               = 0u;
static volatile uint32_t s_fdl_draw_busy              = 0u;
static volatile uint32_t s_sc_reopen_fail_cnt         = 0u;
static volatile uint32_t s_sc_reopen_backoff_until_ms = 0u;
static volatile uint32_t s_sc_reopen_skip_calls       = 0u;
/* One-shot swap request from ui_draw_fdl_text() to the create_path sem shims.
 * s_fdl_req_ctx: 0 = idle, 0xFFFFFFFF = being armed, else SC ctx to swap in. */
static volatile uint32_t s_fdl_req_ctx                = 0u;
static volatile uint32_t s_fdl_req_eng                = 0u;
static volatile uint32_t s_fdl_req_sp                 = 0u;
static volatile uint32_t s_fdl_swap_orig              = 0u; /* stock ctx saved while swapped */
static volatile uint32_t s_fdl_swap_sp                = 0u; /* caller_sp of the swapping call */
static S5HookId          s_hk_fdl_cp_wai              = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_fdl_cp_sig              = S5_HOOK_INVALID_ID;
static int32_t         (*s_next_fdl_cp_wai)(uint32_t) = 0;
static int32_t         (*s_next_fdl_cp_sig)(uint32_t) = 0;
extern const uint8_t     __s5_payload_end[];
static void ui_fdl_close_sc_ctx_for_sleep(void);
#endif

/* Per-frame OpenVG state deduplication cache (cuts ~45% redundant GPU driver calls/frame!) */
static uint32_t          s_last_fill_rgba[4];
static uint32_t          s_last_stroke_rgba[4];
static uint8_t           s_fill_col_valid   = 0u;
static uint8_t           s_stroke_col_valid = 0u;
static uint8_t           s_paints_dirty     = 0u;
static uint8_t           s_path_mat_dirty   = 0u;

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
    s5_dmb_sy();
    return s_render_busy ? 1 : 0;
}

void s5_ui_on_egl_context_lost(uint32_t dpy, uint32_t ctx, int is_terminate) {
    if (is_terminate) {
        uint32_t old_ctx = g_ui_state.gpu_ctx;
        g_ui_state.egl_terminate_cnt++;
        g_ui_state.egl_epoch++;
        ui_reset_gpu_handles();
#ifndef S5_HOST_TEST
        ui_fdl_close_sc_ctx_for_sleep();
#endif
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

    s5_fw_vg_set_param_i(pf, VG_PAINT_TYPE, (int32_t)VG_PAINT_TYPE_COLOR);
    s5_fw_vg_set_param_i(ps, VG_PAINT_TYPE, (int32_t)VG_PAINT_TYPE_COLOR);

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
    s_fill_col_valid        = 0u;
    s_stroke_col_valid      = 0u;
    s5_ui_diag_event("GINI", cur_ctx, (pf << 16) | (ps & 0xFFFFu), 0u);
    return 1;
}

/* ========================= LOW-LEVEL VECTOR PRIMITIVES ========================= */

static inline void ui_sync_vector_state(void) {
    if (s_path_mat_dirty) {
        s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);
        s5_fw_vg_load_identity();
        s_path_mat_dirty = 0u;
    }
    if (s_paints_dirty) {
        s5_fw_vg_set_paint(g_ui_state.paint_fill, VG_FILL_PATH);
        s5_fw_vg_set_paint(g_ui_state.paint_stroke, VG_STROKE_PATH);
        s_paints_dirty = 0u;
    }
}

static void ui_set_solid(uint32_t paint, const uint32_t *rgba) {
    ui_sync_vector_state();
    if (paint == g_ui_state.paint_fill) {
        if (s_fill_col_valid &&
            s_last_fill_rgba[0] == rgba[0] && s_last_fill_rgba[1] == rgba[1] &&
            s_last_fill_rgba[2] == rgba[2] && s_last_fill_rgba[3] == rgba[3]) {
            return;
        }
        s_last_fill_rgba[0] = rgba[0]; s_last_fill_rgba[1] = rgba[1];
        s_last_fill_rgba[2] = rgba[2]; s_last_fill_rgba[3] = rgba[3];
        s_fill_col_valid = 1u;
    } else if (paint == g_ui_state.paint_stroke) {
        if (s_stroke_col_valid &&
            s_last_stroke_rgba[0] == rgba[0] && s_last_stroke_rgba[1] == rgba[1] &&
            s_last_stroke_rgba[2] == rgba[2] && s_last_stroke_rgba[3] == rgba[3]) {
            return;
        }
        s_last_stroke_rgba[0] = rgba[0]; s_last_stroke_rgba[1] = rgba[1];
        s_last_stroke_rgba[2] = rgba[2]; s_last_stroke_rgba[3] = rgba[3];
        s_stroke_col_valid = 1u;
    } else {
        s5_fw_vg_set_param_i(paint, VG_PAINT_TYPE, (int32_t)VG_PAINT_TYPE_COLOR);
    }
    s5_fw_vg_set_param_fv(paint, VG_PAINT_COLOR, 4, rgba);
}

static void ui_draw_rect(int32_t surf_h, int32_t x, int32_t y_top, int32_t w, int32_t h, uint32_t modes) {
    if (w <= 0 || h <= 0) return;
    ui_sync_vector_state();
    int16_t x0 = (int16_t)x, x1 = (int16_t)(x + w);
    int16_t y0 = (int16_t)(surf_h - y_top - h), y1 = (int16_t)(surf_h - y_top);
    static const uint8_t segs[5] = { SEG_MOVE_TO, SEG_LINE_TO, SEG_LINE_TO, SEG_LINE_TO, SEG_CLOSE };
    int16_t coords[8] = { x0, y0,  x1, y0,  x1, y1,  x0, y1 };
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, F32_1_0, F32_0_0, 5, segs, coords, modes);
}

static void ui_draw_rrect(int32_t surf_h, int32_t x, int32_t y_top, int32_t w, int32_t h,
                          int32_t r, uint32_t modes) {
    if (w <= 0 || h <= 0) return;
    ui_sync_vector_state();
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

#include "s5_ui_icons.h"
#include "s5_ui_lang_glyphs.h"

/* ========================= NATIVE OFFICIAL FDL VECTOR FONT ENGINE ========================= */

static uint32_t ui_next_utf8(const uint8_t **pp) {
    const uint8_t *p = *pp;
    uint32_t cp;
    if (p[0] < 0x80u) {
        cp = p[0]; *pp = p + 1;
    } else if ((p[0] & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu); *pp = p + 2;
    } else if ((p[0] & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu); *pp = p + 3;
    } else if ((p[0] & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u &&
               (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(p[0] & 7u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
             ((uint32_t)(p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu);
        *pp = p + 4;
    } else {
        cp = 0x20u; *pp = p + 1;
    }
    return cp;
}

static int ui_is_s5_theme(void) {
    return (s5_ui_get_theme() != S5_UI_THEME_MINIMAL);
}

static uint32_t ui_color_rgba(uint32_t color_id) {
    if (color_id == S5_UI_COL_GREEN)
        return 0x3CE07AFFu; /* #3CE07A */
    if (color_id == S5_UI_COL_RED)
        return 0xF53B3BFFu; /* #F53B3B */
    if (color_id == S5_UI_COL_CYAN)
        return 0x33E6F2FFu; /* #33E6F2 */
    if (ui_is_s5_theme()) {
        if (color_id == S5_UI_COL_DARK)
            return 0x010101FFu; /* #010101 crisp black on amber bar */
        if (color_id == S5_UI_COL_MUTED)
            return 0x8A8A8AFFu; /* #8A8A8A neutral S5 muted gray */
        if (color_id == S5_UI_COL_AMBER)
            return 0xFFB316FFu; /* #FFB316 authentic S5 amber text */
        if (color_id == S5_UI_COL_DISABLED)
            return 0x3C3C3CFFu; /* #3C3C3C GDB-verified authentic S5 disabled gray */
        if (color_id == S5_UI_COL_ACCENT_BLUE)
            return 0x468CFFFFu; /* #468CFF authentic S5 Setup sub-page title blue */
        if (color_id == S5_UI_COL_ACCENT_RED)
            return 0xFF3C28FFu; /* #FF3C28 authentic S5 Photo/Video sub-page title red */
        return 0xDCDCDCFFu;     /* #DCDCDC authentic S5 neutral white */
    }
    if (color_id == S5_UI_COL_DARK)
        return 0x14161AFFu; /* #14161A */
    if (color_id == S5_UI_COL_MUTED || color_id == S5_UI_COL_DISABLED)
        return 0xA2A8B2FFu; /* #A2A8B2 */
    if (color_id == S5_UI_COL_AMBER)
        return 0xF0AD14FFu; /* #F0AD14 */
    if (color_id == S5_UI_COL_ACCENT_BLUE)
        return 0x468CFFFFu;
    if (color_id == S5_UI_COL_ACCENT_RED)
        return 0xFF3C28FFu;
    return 0xF4F6F9FFu;     /* #F4F6F9 */
}

static void ui_style_wh(uint32_t style, uint8_t *out_w, uint8_t *out_h) {
    if (ui_is_s5_theme()) {
        if (style == S5_UI_STYLE_S5_BADGE) {
            /* Pixel-measured from Stock S5D m02_main_disp_r0.png [DISP. X] badge: 71x27px condensed tall text */
            *out_w = 29u; *out_h = 40u;
            return;
        }
        /* Authentic Panasonic 05_postboot1 1:1 square FDL desc=[sz,sz] — preserves native glyph proportions on real HW */
        uint8_t s = S5_FDL_SIZE_S5_MAIN;
        if (style == S5_UI_STYLE_SUB)               s = S5_FDL_SIZE_S5_SUB;
        else if (style == S5_UI_STYLE_S5_HDR)       s = S5_FDL_SIZE_S5_HDR;
        else if (style == S5_UI_STYLE_S5_TITLE)     s = S5_FDL_SIZE_S5_TITLE;
        else if (style == S5_UI_STYLE_S5_GAUGE_NUM) s = S5_FDL_SIZE_S5_BIG;
        else if (style == S5_UI_STYLE_S5_TICK)      s = S5_FDL_SIZE_S5_TICK;
        *out_w = s; *out_h = s;
        return;
    }
    uint8_t s = (style == S5_UI_STYLE_SUB) ? S5_FDL_SIZE_SUB : S5_FDL_SIZE_MAIN;
    *out_w = s; *out_h = s;
}

static uint8_t ui_style_px(uint32_t style) {
    uint8_t w = 0u, h = 0u;
    ui_style_wh(style, &w, &h);
    return w;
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

#ifndef S5_HOST_TEST
static int ui_fdl_hdr_valid(const uint8_t *p) {
    static const uint8_t k_magic[9] = { 'F', 'D', 'L', ' ', 'F', 'o', 'n', 't', 0u };
    if (!p) return 0;
    for (uint32_t i = 0u; i < 9u; ++i) {
        if (p[i] != k_magic[i]) return 0;
    }
    return 1;
}

static int ui_has_non_ascii(const char *s) {
    if (!s) return 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        if (*p >= 0x80u) return 1;
        p++;
    }
    return 0;
}

/* Bounded ARMv7 32-bit LDREX/STREX compare-and-swap.
 * Earlyclobber "=&r" on st guarantees STREX Rd != Rt && Rd != Rn (ARMv7 legal encoding). */
static int ui_atomic_cas_u32(volatile uint32_t *ptr, uint32_t expected, uint32_t desired) {
    uint32_t cur, st;
    s5_dmb_sy();
    for (uint32_t tries = 0u; tries < 64u; ++tries) {
        __asm__ volatile(
            "ldrex %0, [%2]\n\t"
            "cmp   %0, %3\n\t"
            "bne   1f\n\t"
            "strex %1, %4, [%2]\n\t"
            "b     2f\n\t"
            "1:\n\t"
            "clrex\n\t"
            "mov   %1, #1\n\t"
            "2:\n\t"
            : "=&r"(cur), "=&r"(st)
            : "r"(ptr), "r"(expected), "r"(desired)
            : "cc", "memory");
        if (cur != expected)
            return 0;
        if (st == 0u) {
            s5_dmb_sy();
            return 1;
        }
    }
    return 0;
}

static uint32_t ui_fdl_now_ms(void) {
    uint32_t hw = *(const volatile uint32_t *)(uintptr_t)S5_FDL_RTOS_SYSTIM_VA;
    return (hw != 0u) ? hw : g_ui_state.now_ms;
}

static void ui_fdl_reset_reopen_backoff(void) {
    s_sc_reopen_fail_cnt         = 0u;
    s_sc_reopen_backoff_until_ms = 0u;
    s_sc_reopen_skip_calls       = 0u;
    s5_dmb_sy();
}

static void ui_fdl_record_reopen_fail(void) {
    uint32_t cnt = s_sc_reopen_fail_cnt + 1u;
    if (cnt > S5_FDL_REOPEN_MAX_FAILS)
        cnt = S5_FDL_REOPEN_MAX_FAILS;
    s_sc_reopen_fail_cnt = cnt;
    /* Exponential time backoff: 250ms, 500ms, 1000ms, 2000ms, 4000ms, 8000ms */
    uint32_t delay_ms = 125u << cnt;
    uint32_t now = ui_fdl_now_ms();
    if (now != 0u) {
        uint32_t until = now + delay_ms;
        if (until == 0u) until = 1u;
        s_sc_reopen_backoff_until_ms = until;
    } else {
        s_sc_reopen_backoff_until_ms = 0u;
    }
    /* Call-count fallback when SYSTIM/now_ms == 0: skip 16, 32, 64, 128, 256, 512 attempts */
    s_sc_reopen_skip_calls = 8u << cnt;
    s5_dmb_sy();
}

static int ui_fdl_reopen_backoff_active(void) {
    if (s_sc_reopen_fail_cnt == 0u)
        return 0;
    uint32_t now   = ui_fdl_now_ms();
    uint32_t until = s_sc_reopen_backoff_until_ms;
    if (now != 0u && until != 0u)
        return ((int32_t)(now - until) < 0) ? 1 : 0;
    uint32_t rem = s_sc_reopen_skip_calls;
    if (rem > 0u) {
        (void)ui_atomic_cas_u32(&s_sc_reopen_skip_calls, rem, rem - 1u);
        return 1;
    }
    return 0;
}

static int ui_fdl_wait_render_idle(void) {
    for (uint32_t i = 0u; i < S5_FDL_CLOSE_WAIT_MAX_ITERS; ++i) {
        s5_dmb_sy();
        if (s_render_busy == 0u && s_fdl_draw_busy == 0u)
            return 1;
        s5_yield_ms(S5_FDL_CLOSE_WAIT_STEP_MS);
    }
    s5_dmb_sy();
    return (s_render_busy == 0u && s_fdl_draw_busy == 0u) ? 1 : 0;
}

static int ui_fdl_sem_lock(uint32_t *out_sem) {
    if (out_sem) *out_sem = 0u;
    uint32_t sem = *(const volatile uint32_t *)(uintptr_t)S5_FDL_SEM_ID_VA;
    if (sem < 1u || sem > 0x7FFEu)
        return 0;
    if (s5_fw_rtos_wai_sem(sem) != 0)
        return 0;
    if (out_sem) *out_sem = sem;
    return 1;
}

static void ui_fdl_sem_unlock(uint32_t sem) {
    if (sem >= 1u && sem <= 0x7FFEu)
        (void)s5_fw_rtos_sig_sem(sem);
}

/* Open our dedicated mode-1 SC FDL context against Panasonic's live FDL engine (pure RAM, <0.1ms).
 * Caller MUST hold s_sc_init_busy AND the stock FDL semaphore (0x06F4968C) and ensure s_sc_font_buf != NULL. */
static int ui_fdl_open_sc_ctx_locked(uint32_t engine) {
    uint8_t *font_buf = s_sc_font_buf;
    s5_dmb_sy();
    if (!font_buf || engine == 0u)
        return 0;
    if (*(const volatile uint16_t *)(uintptr_t)S5_FDL_OPEN_ENTRY_VA == 0xFFFFu)
        return 0;
    uint32_t ctx = s5_fw_fdl_open_font_mem(engine, s_sc_desc, 1u, s_base_desc, 0);
    if (ctx == 0u)
        return 0;

    /* Mirror exact stock mode-1 properties (05_postboot1 @ 0x07282054..0x0728206E & 0x07282286..0x072822E2) */
    static const uint8_t k_props[8] = { 0u, 1u, 2u, 4u, 5u, 0x32u, 0x3Cu, 0x2Bu };
    static const uint8_t k_vals[8]  = { 0u, 0x18u, 0x18u, 0u, 0u, 0u, 0u, 1u };
    for (uint32_t i = 0u; i < 8u; ++i)
        (void)s5_fw_fdl_set_prop(ctx, (uint32_t)k_props[i], (uint32_t)k_vals[i], 0u);

    /* Snapshot live FDL context header words (verified at 0x072A5224 / 0x072A523C) and publish
     * s_fdl_sc_engine BEFORE s_fdl_sc_ctx with full barrier so readers observing ctx != 0
     * are guaranteed to observe the matching engine and initialized properties. */
    s_fdl_invalidated_ctx = 0u;
    s_fdl_sc_ctx_hdr0     = ((ctx & 3u) == 0u) ? *(const volatile uint32_t *)(uintptr_t)ctx : 0u;
    s_fdl_sc_ctx_hdr2     = ((ctx & 3u) == 0u) ? *(const volatile uint32_t *)(uintptr_t)(ctx + 8u) : 0u;
    s_fdl_sc_engine       = engine;
    s5_dmb_sy();
    s_fdl_sc_ctx          = ctx;
    s5_dmb_sy();
    return 1;
}

/* Reap deferred zombie FDL context handle and/or 1 MiB font buffer retained after a prior
 * render-busy timeout or wai_sem() failure. Caller MUST hold s_sc_init_busy == 1u. */
static void ui_fdl_reap_zombies_locked(int wait_render) {
    uint32_t zctx = s_fdl_sc_zombie_ctx;
    s5_dmb_sy();
    uint32_t zeng = s_fdl_sc_zombie_eng;
    if (zctx != 0u) {
        uint32_t live_eng  = *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA;
        uint32_t live_ctx8 = *(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX8_PTR_VA;
        uint32_t live_ctx1 = *(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA;
        uint32_t zhdr0     = s_fdl_sc_zombie_hdr0;
        uint32_t zhdr2     = s_fdl_sc_zombie_hdr2;
        int still_valid = (zeng != 0u && live_eng == zeng &&
                           zctx != live_ctx8 && zctx != live_ctx1 &&
                           (zctx & 3u) == 0u && zhdr0 != 0u &&
                           *(const volatile uint32_t *)(uintptr_t)zctx == zhdr0 &&
                           *(const volatile uint32_t *)(uintptr_t)(zctx + 8u) == zhdr2);
        if (!still_valid) {
            /* Engine was torn down/rebuilt or zctx was already reclaimed by stock FDL_Deinit */
            s_fdl_sc_zombie_ctx  = 0u;
            s_fdl_sc_zombie_eng  = 0u;
            s_fdl_sc_zombie_hdr0 = 0u;
            s_fdl_sc_zombie_hdr2 = 0u;
            s5_dmb_sy();
        } else {
            int idle = wait_render ? ui_fdl_wait_render_idle()
                                   : (s_render_busy == 0u && s_fdl_draw_busy == 0u);
            if (idle && *(const volatile uint16_t *)(uintptr_t)S5_FDL_CLOSE_ENTRY_VA != 0xFFFFu) {
                uint32_t sem = 0u;
                if (ui_fdl_sem_lock(&sem)) {
                    if (*(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA == zeng &&
                        zctx != *(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX8_PTR_VA &&
                        zctx != *(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA &&
                        *(const volatile uint32_t *)(uintptr_t)zctx == zhdr0 &&
                        *(const volatile uint32_t *)(uintptr_t)(zctx + 8u) == zhdr2) {
                        (void)s5_fw_fdl_close_font(zctx);
                        s5_ui_diag_event("FDLZ", zeng, zctx, 1u);
                    }
                    ui_fdl_sem_unlock(sem);
                    s_fdl_sc_zombie_ctx  = 0u;
                    s_fdl_sc_zombie_eng  = 0u;
                    s_fdl_sc_zombie_hdr0 = 0u;
                    s_fdl_sc_zombie_hdr2 = 0u;
                    s5_dmb_sy();
                }
            }
        }
    }

    uint8_t *zbuf = s_sc_zombie_font_buf;
    s5_dmb_sy();
    uint32_t inv_ctx = s_fdl_invalidated_ctx;
    int inv_in_slot = (inv_ctx != 0u &&
                       *(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA == inv_ctx);
    if (zbuf != 0 && s_fdl_sc_ctx == 0u && s_fdl_sc_zombie_ctx == 0u && !inv_in_slot) {
        int idle = wait_render ? ui_fdl_wait_render_idle()
                               : (s_render_busy == 0u && s_fdl_draw_busy == 0u);
        if (idle) {
            s_sc_zombie_font_buf = 0;
            s5_dmb_sy();
            s5_heap_free(zbuf);
            s5_ui_diag_event("FDLZ", (uint32_t)(uintptr_t)zbuf, 0u, 2u);
        }
    }
}

/* Free s_sc_font_buf safely; caller MUST hold s_sc_init_busy == 1 and have s_fdl_sc_ctx == 0.
 * If render is still busy after bounded wait (or a zombie/invalidated ctx still references it),
 * retain pointer in s_sc_zombie_font_buf for deferred cleanup so the 1 MiB buffer never leaks. */
static void ui_fdl_free_font_buf_locked(void) {
    uint8_t *buf = s_sc_font_buf;
    if (!buf)
        return;
    s_sc_font_buf = 0;
    s_sc_desc[0]  = 0u;
    s_sc_desc[1]  = 0u;
    s5_dmb_sy();
    uint32_t inv_ctx = s_fdl_invalidated_ctx;
    int inv_in_slot = (inv_ctx != 0u &&
                       *(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA == inv_ctx);
    if (s_fdl_sc_zombie_ctx == 0u && !inv_in_slot && ui_fdl_wait_render_idle()) {
        s5_heap_free(buf);
    } else {
        s_sc_zombie_font_buf = buf;
        s5_dmb_sy();
        s5_ui_diag_event("FDLT", 3u, (uint32_t)(uintptr_t)buf, 0u);
    }
}

/* Concurrency-safe close of s_fdl_sc_ctx (used by eglTerminate AND bank==2 SC language switch).
 * Serializes against BOTH s_sc_init_busy and s_render_busy/s_fdl_draw_busy with bounded waits.
 * On render-busy timeout or wai_sem() failure, retains the handle in s_fdl_sc_zombie_ctx for
 * deferred cleanup (zero handle leak and zero use-after-free). */
static void ui_fdl_close_sc_ctx_for_sleep(void) {
    /* 1. Serialize against in-flight init/reopen via bounded wait on s_sc_init_busy */
    int got_init_lock = 0;
    for (uint32_t i = 0u; i < S5_FDL_CLOSE_WAIT_MAX_ITERS; ++i) {
        if (__sync_lock_test_and_set(&s_sc_init_busy, 1u) == 0u) {
            got_init_lock = 1;
            break;
        }
        s5_yield_ms(S5_FDL_CLOSE_WAIT_STEP_MS);
    }
    if (!got_init_lock) {
        /* s_fdl_sc_ctx remains intact for next close / heartbeat cleanup */
        s5_ui_diag_event("FDLT", 1u, s_sc_init_busy, s_render_busy);
        return;
    }
    s5_dmb_sy();

    /* Reap any prior deferred zombie before closing the active context */
    ui_fdl_reap_zombies_locked(1);

    /* 2. Block new renders from grabbing s_fdl_sc_ctx via s_fdl_sc_closing WITHOUT discarding
     *    the handle yet (allows an in-flight draw to invalidate s_fdl_sc_ctx if stock closed it!). */
    uint32_t ctx = s_fdl_sc_ctx;
    s5_dmb_sy();
    uint32_t eng  = s_fdl_sc_engine;
    uint32_t hdr0 = s_fdl_sc_ctx_hdr0;
    uint32_t hdr2 = s_fdl_sc_ctx_hdr2;
    ui_fdl_reset_reopen_backoff();

    if (ctx == 0u) {
        s_fdl_sc_engine   = 0u;
        s_fdl_sc_ctx_hdr0 = 0u;
        s_fdl_sc_ctx_hdr2 = 0u;
        s5_dmb_sy();
        __sync_lock_release(&s_sc_init_busy);
        return;
    }

    s_fdl_sc_closing = 1u;
    s5_dmb_sy();

    /* 3. Drain any active render / FDL text draw BEFORE closing ctx (deadlock-free:
     *    render only uses non-blocking TAS on s_sc_init_busy and we do not hold sem yet) */
    int idle = ui_fdl_wait_render_idle();

    /* Re-read s_fdl_sc_ctx after draining: an in-flight draw may have detected stock closing it! */
    ctx = s_fdl_sc_ctx;
    s5_dmb_sy();

    if (ctx == 0u) {
        s_fdl_sc_engine   = 0u;
        s_fdl_sc_ctx_hdr0 = 0u;
        s_fdl_sc_ctx_hdr2 = 0u;
        s_fdl_sc_closing  = 0u;
        s5_dmb_sy();
        __sync_lock_release(&s_sc_init_busy);
        return;
    }

    if (!idle) {
        /* Atomically claim ctx from s_fdl_sc_ctx (CAS ctx -> 0) BEFORE publishing it as a zombie!
         * Paired with Dekker check against s_fdl_invalidated_ctx so an in-flight draw that saw
         * stock close ctx can NEVER have its invalidated handle republished into s_fdl_sc_zombie_ctx! */
        if (ui_atomic_cas_u32(&s_fdl_sc_ctx, ctx, 0u)) {
            s_fdl_sc_engine      = 0u;
            s_fdl_sc_ctx_hdr0    = 0u;
            s_fdl_sc_ctx_hdr2    = 0u;
            s_fdl_sc_zombie_eng  = eng;
            s_fdl_sc_zombie_hdr0 = hdr0;
            s_fdl_sc_zombie_hdr2 = hdr2;
            s5_dmb_sy();
            s_fdl_sc_zombie_ctx  = ctx;
            s5_dmb_sy();
            if (s_fdl_invalidated_ctx == ctx) {
                if (ui_atomic_cas_u32(&s_fdl_sc_zombie_ctx, ctx, 0u)) {
                    s_fdl_sc_zombie_eng  = 0u;
                    s_fdl_sc_zombie_hdr0 = 0u;
                    s_fdl_sc_zombie_hdr2 = 0u;
                }
            }
        }
        s_fdl_sc_closing = 0u;
        s5_ui_diag_event("FDLT", 2u, ctx, eng);
        s5_dmb_sy();
        __sync_lock_release(&s_sc_init_busy);
        return;
    }

    /* 4. Render is idle: atomically claim s_fdl_sc_ctx and close if still valid & not invalidated */
    int claimed = ui_atomic_cas_u32(&s_fdl_sc_ctx, ctx, 0u);
    s_fdl_sc_engine   = 0u;
    s_fdl_sc_ctx_hdr0 = 0u;
    s_fdl_sc_ctx_hdr2 = 0u;
    s5_dmb_sy();

    if (claimed && s_fdl_invalidated_ctx != ctx && eng != 0u &&
        *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA == eng &&
        *(const volatile uint16_t *)(uintptr_t)S5_FDL_CLOSE_ENTRY_VA != 0xFFFFu) {
        uint32_t sem = 0u;
        if (ui_fdl_sem_lock(&sem)) {
            if (*(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA == eng) {
                (void)s5_fw_fdl_close_font(ctx);
                s5_ui_diag_event("FDLC", eng, ctx, *(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA);
            }
            ui_fdl_sem_unlock(sem);
        } else {
            /* wai_sem() failed: never call sig_sem() or close unlocked; retain handle for deferred reap! */
            s_fdl_sc_zombie_eng  = eng;
            s_fdl_sc_zombie_hdr0 = hdr0;
            s_fdl_sc_zombie_hdr2 = hdr2;
            s5_dmb_sy();
            s_fdl_sc_zombie_ctx  = ctx;
            s5_dmb_sy();
            s5_ui_diag_event("FDLS", 1u, eng, ctx);
        }
    }

    s_fdl_sc_closing = 0u;
    s5_dmb_sy();
    __sync_lock_release(&s_sc_init_busy);
    /* Keep s_sc_font_buf resident in s5_heap so wake-from-sleep reopens in <0.1ms with 0 NAND I/O! */
}
#endif

#ifndef S5_HOST_TEST
/* ===================== create_path sem-bracket swap (0x072A066E / 0x072A09A6) =====================
 * Stock FDL users read 0x0B14BF4C only while holding FDL sem 0x138. Swapping the slot between our
 * own sig_sem and create_path's wai_sem (the previous design) let a queued stock task receive the
 * sem with OUR SC ctx in the slot: wrong glyphs on JA/KR/TC OSD, and a stock FDL_SelectFontBank()
 * in that window would close our ctx and orphan the stock one (1 of 10 engine slots lost forever).
 * Now the slot holds sc_ctx only between create_path's own wai_sem and sig_sem, i.e. never while
 * any other task can hold the sem. */

/* 1 if caller_sp is the frame of the create_path call issued by our armed ui_draw_fdl_text(). */
static int ui_fdl_cp_is_ours(uint32_t caller_sp) {
    uint32_t req_sp = s_fdl_req_sp;
    if (req_sp == 0u || caller_sp >= req_sp)
        return 0;
    uint32_t depth = req_sp - caller_sp;
    if (depth < S5_FDL_CP_FRAME_BYTES || depth > S5_FDL_CP_MAX_SP_DEPTH)
        return 0;
    uint32_t ret = *(const volatile uint32_t *)(uintptr_t)(caller_sp + S5_FDL_CP_SAVED_LR_OFF);
    return (ret >= S5_CORE_CODE_VA && ret < (uint32_t)(uintptr_t)__s5_payload_end) ? 1 : 0;
}

/* Undo the swap. Caller MUST hold FDL sem 0x138 (or be the unlocked last-resort path). */
static void ui_fdl_cp_restore_locked(uint32_t want) {
    volatile uint32_t *const slot = (volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA;
    uint32_t orig = s_fdl_swap_orig;
    s5_dmb_sy();
    if (orig == 0u)
        return;
    if (!ui_atomic_cas_u32(slot, want, orig)) {
        /* Slot no longer holds our ctx: never overwrite it. Retire want so it is never reused,
         * republished as a zombie, or double-closed (paired with ui_fdl_close_sc_ctx_for_sleep). */
        s_fdl_invalidated_ctx = want;
        s5_dmb_sy();
        if (ui_atomic_cas_u32(&s_fdl_sc_ctx, want, 0u))
            (void)ui_atomic_cas_u32(&s_fdl_sc_engine, s_fdl_req_eng, 0u);
        s5_ui_diag_event("FDLI", want, *slot, orig);
    }
    s_fdl_swap_sp   = 0u;
    s5_dmb_sy();
    s_fdl_swap_orig = 0u;
    s5_dmb_sy();
}

/* Runs on EVERY create_path call (stock tasks included): keep it tiny, no stack buffers. */
__attribute__((used, noinline, noclone))
static int32_t ui_fdl_cp_wai_c(uint32_t sem, uint32_t caller_sp) {
    int32_t (*next)(uint32_t) = s_next_fdl_cp_wai;
    int32_t rc = next ? next(sem) : s5_fw_rtos_wai_sem(sem);
    uint32_t want = s_fdl_req_ctx;
    if (want == 0u || want == 0xFFFFFFFFu)
        return rc;
    s5_dmb_sy();
    if (rc != 0 || !ui_fdl_cp_is_ours(caller_sp))
        return rc;
    volatile uint32_t *const slot = (volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA;
    uint32_t cur = *slot;
    if (cur != 0u && cur != want && s_fdl_swap_orig == 0u &&
        s_fdl_sc_closing == 0u && s_fdl_sc_ctx == want &&
        *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA == s_fdl_req_eng &&
        *(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA != S5_FDL_BANK_SC) {
        s_fdl_swap_orig = cur;
        s_fdl_swap_sp   = caller_sp;
        s5_dmb_sy();
        *slot = want;
        s5_dmb_sy();
    }
    return rc;
}

__attribute__((used, noinline, noclone))
static int32_t ui_fdl_cp_sig_c(uint32_t sem, uint32_t caller_sp) {
    if (s_fdl_swap_orig != 0u && s_fdl_swap_sp == caller_sp) {
        s5_dmb_sy();
        ui_fdl_cp_restore_locked(s_fdl_req_ctx);
    }
    int32_t (*next)(uint32_t) = s_next_fdl_cp_sig;
    return next ? next(sem) : s5_fw_rtos_sig_sem(sem);
}

/* BL replacements: pass create_path's SP (r1) and tail-branch so LR still returns into create_path. */
__attribute__((naked, used))
static void ui_fdl_cp_wai_hook(void) {
    __asm__ volatile(
        "mov r1, sp\n\t"
        "b.w ui_fdl_cp_wai_c\n\t"
    );
}

__attribute__((naked, used))
static void ui_fdl_cp_sig_hook(void) {
    __asm__ volatile(
        "mov r1, sp\n\t"
        "b.w ui_fdl_cp_sig_c\n\t"
    );
}

static int ui_fdl_cp_hooks_live(void) {
    return (s_hk_fdl_cp_wai != S5_HOOK_INVALID_ID && s_hk_fdl_cp_sig != S5_HOOK_INVALID_ID) ? 1 : 0;
}

/* Fallback when create_path returned with the swap still active (sig callsite reverted to stock
 * mid-call by a 05_postboot1 re-DMA): restore under the FDL sem, or unlocked CAS as last resort. */
static void ui_fdl_cp_restore_after_miss(uint32_t want) {
    uint32_t sem = 0u;
    if (ui_fdl_sem_lock(&sem)) {
        ui_fdl_cp_restore_locked(want);
        ui_fdl_sem_unlock(sem);
    } else {
        ui_fdl_cp_restore_locked(want);
    }
    s5_ui_diag_event("FDLM", want, sem, 0u);
}

static uint32_t ui_fdl_cp_bl_target(uint32_t site) {
    uint16_t hw1 = *(const volatile uint16_t *)(uintptr_t)site;
    uint16_t hw2 = *(const volatile uint16_t *)(uintptr_t)(site + 2u);
    if ((hw1 & 0xF800u) != 0xF000u || (hw2 & 0xD000u) != 0xD000u)
        return 0u;
    uint32_t S     = (hw1 >> 10) & 1u;
    uint32_t I1    = (~(((uint32_t)hw2 >> 13) ^ S)) & 1u;
    uint32_t I2    = (~(((uint32_t)hw2 >> 11) ^ S)) & 1u;
    uint32_t imm25 = (S << 24) | (I1 << 23) | (I2 << 22) |
                     ((uint32_t)(hw1 & 0x3FFu) << 12) | ((uint32_t)(hw2 & 0x7FFu) << 1);
    if (S) imm25 |= 0xFE000000u;
    return (site + 4u + imm25) & ~1u;
}

static int ui_fdl_cp_try_hook(uint32_t site, uint32_t stock_target, void *repl,
                              S5HookId *id, void **next_slot) {
    /* Only (re)hook while the callsite still holds the exact stock BL (first boot, or after a
     * 05_postboot1 re-DMA wiped our patch). Our own patched BL never matches. */
    if (ui_fdl_cp_bl_target(site) != stock_target)
        return 0;
    if (*id != S5_HOOK_INVALID_ID) {
        (void)s5_hook_remove(*id);
        *id = S5_HOOK_INVALID_ID;
    }
    if (s5_hook_bl(site, repl, id, next_slot) != S5_HOOK_OK) {
        *id = S5_HOOK_INVALID_ID;
        return 0;
    }
    return 1;
}
#endif

/* Install / self-heal the create_path sem-bracket hooks (called from the uiTSK heartbeat). */
int s5_ui_render_try_install_fdl_hooks(void) {
#ifdef S5_HOST_TEST
    return 0;
#else
    /* sig first: a live wai hook must never exist without its restoring partner */
    int n = ui_fdl_cp_try_hook(S5_FDL_CP_SIG_CALL_VA, S5_FDL_CP_SIG_TARGET_VA,
                               (void *)ui_fdl_cp_sig_hook, &s_hk_fdl_cp_sig, (void **)&s_next_fdl_cp_sig);
    if (s_hk_fdl_cp_sig != S5_HOOK_INVALID_ID)
        n += ui_fdl_cp_try_hook(S5_FDL_CP_WAI_CALL_VA, S5_FDL_CP_WAI_TARGET_VA,
                                (void *)ui_fdl_cp_wai_hook, &s_hk_fdl_cp_wai, (void **)&s_next_fdl_cp_wai);
    return n;
#endif
}

/* Ensure Panasonic's built-in 21,107-glyph Simplified Chinese FDL font ([20] osdover NAND) is ready
 * on non-CN cameras (UK/EU/US/JP/TC/KR/AR). MUST be called OUTSIDE eglSwapBuffers! */
void s5_ui_ensure_cjk_font(void) {
#ifndef S5_HOST_TEST
    if (*(const volatile uint16_t *)(uintptr_t)S5_FDL_ENTRY_VA == 0xFFFFu)
        return;

    /* Opportunistic deferred cleanup for any zombie handle/font buffer retained after prior timeout/sem fail */
    s5_dmb_sy();
    if (s_fdl_sc_zombie_ctx != 0u || s_sc_zombie_font_buf != 0) {
        if (__sync_lock_test_and_set(&s_sc_init_busy, 1u) == 0u) {
            s5_dmb_sy();
            ui_fdl_reap_zombies_locked(1);
            s5_dmb_sy();
            __sync_lock_release(&s_sc_init_busy);
        }
    }

    uint32_t engine    = *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA;
    uint32_t stock_ctx = *(const volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA;
    if (engine == 0u || stock_ctx == 0u)
        return;
    uint32_t bank = *(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA;
    if (bank == S5_FDL_BANK_SC) {
        /* Stock camera uses Simplified Chinese Bank 2:
         * if an extra SC ctx was opened earlier (e.g. EN -> SC switch), close it to return the FDL pool slot! */
        s5_dmb_sy();
        if (s_fdl_sc_ctx != 0u || s_sc_init_busy != 0u)
            ui_fdl_close_sc_ctx_for_sleep();
        return;
    }
    if (s_sc_load_failed != 0u)
        return;

    /* Snapshot volatile FDL state once with acquire barrier (ctx -> dmb -> engine) */
    uint32_t snap_ctx = s_fdl_sc_ctx;
    s5_dmb_sy();
    uint32_t snap_eng = s_fdl_sc_engine;
    if (snap_ctx != 0u && snap_eng == engine)
        return;

    /* Respect reopen backoff when font buffer is already resident (e.g. post-sleep wake) */
    uint8_t *snap_buf = s_sc_font_buf;
    s5_dmb_sy();
    if (snap_buf != 0 && ui_fdl_reopen_backoff_active())
        return;

    if (__sync_lock_test_and_set(&s_sc_init_busy, 1u) != 0u)
        return;
    s5_dmb_sy();

    /* Reap any pending zombie before allocating a new buffer or opening a new FDL slot */
    ui_fdl_reap_zombies_locked(1);
    if (s_fdl_sc_zombie_ctx != 0u || s_sc_zombie_font_buf != 0 ||
        s_sc_load_failed != 0u ||
        *(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA == S5_FDL_BANK_SC) {
        s5_dmb_sy();
        __sync_lock_release(&s_sc_init_busy);
        return;
    }

    /* Step 1: One-time sector-aligned NAND DMA read of [20] osdover SC FDL font into Core-owned s5_heap */
    int newly_alloc = 0;
    uint8_t *font_buf = s_sc_font_buf;
    s5_dmb_sy();
    if (!font_buf) {
        if (!ui_fdl_hdr_valid((const uint8_t *)(uintptr_t)S5_FDL_BASE_FONT_VA)) {
            s5_dmb_sy();
            __sync_lock_release(&s_sc_init_busy);
            return;
        }
        /* Core owner (-1) prevents a failing plugin init calling s5_heap_free_owner() from freeing this! */
        uint8_t *buf = (uint8_t *)s5_heap_alloc_for_owner(S5_FDL_SC_READ_SIZE, 64u, -1);
        if (!buf) {
            s5_dmb_sy();
            __sync_lock_release(&s_sc_init_busy);
            return;
        }
        s5_dcache_clean_inv((uint32_t)(uintptr_t)buf, S5_FDL_SC_READ_SIZE);
        int32_t rc = s5_fw_nand_read_cached(S5_FDL_SC_NAND_ALIGN, buf, S5_FDL_SC_READ_SIZE);
        s5_dcache_inval((uint32_t)(uintptr_t)buf, S5_FDL_SC_READ_SIZE);
        if (rc != 0 || !ui_fdl_hdr_valid(buf + S5_FDL_SC_HDR_OFF)) {
            s5_heap_free(buf);
            s_sc_load_failed = 1u;
            s5_ui_diag_event("FDLE", (uint32_t)rc, bank, engine);
            s5_dmb_sy();
            __sync_lock_release(&s_sc_init_busy);
            return;
        }
        s_sc_desc[0]   = (uint32_t)(uintptr_t)(buf + S5_FDL_SC_HDR_OFF);
        s_sc_desc[1]   = S5_FDL_SC_FONT_SIZE;
        s_base_desc[0] = S5_FDL_BASE_FONT_VA;
        s_base_desc[1] = S5_FDL_BASE_FONT_SIZE;
        s5_dmb_sy();
        s_sc_font_buf  = buf;
        s5_dmb_sy();
        newly_alloc    = 1;
    }

    /* Step 2: Open dedicated mode-1 SC context against current FDL engine (re-opens cleanly after sleep!) */
    uint32_t cur_ctx = s_fdl_sc_ctx;
    s5_dmb_sy();
    uint32_t cur_eng = s_fdl_sc_engine;
    uint32_t cur_fw_eng = *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA;
    if (cur_fw_eng != 0u && (cur_ctx == 0u || cur_eng != cur_fw_eng)) {
        s_fdl_sc_ctx      = 0u;
        s5_dmb_sy();
        s_fdl_sc_engine   = 0u;
        s_fdl_sc_ctx_hdr0 = 0u;
        s_fdl_sc_ctx_hdr2 = 0u;
        s5_dmb_sy();

        uint32_t sem = 0u;
        if (!ui_fdl_sem_lock(&sem)) {
            /* wai_sem() failed: abort cleanly and NEVER call sig_sem()! */
            s5_ui_diag_event("FDLS", 2u, cur_fw_eng, bank);
            if (newly_alloc)
                ui_fdl_free_font_buf_locked();
            else
                ui_fdl_record_reopen_fail();
        } else {
            uint32_t live_eng  = *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA;
            uint32_t live_bank = *(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA;
            int ok = (live_eng != 0u && live_bank != S5_FDL_BANK_SC)
                ? ui_fdl_open_sc_ctx_locked(live_eng) : 0;
            uint32_t opened_ctx = s_fdl_sc_ctx;
            ui_fdl_sem_unlock(sem);

            if (ok) {
                ui_fdl_reset_reopen_backoff();
                s5_ui_diag_event("FDLO", live_eng, opened_ctx, live_bank);
            } else if (live_eng != 0u && live_bank != S5_FDL_BANK_SC) {
                if (newly_alloc) {
                    /* Initial Step 2 open failed after allocating 1 MiB font buffer: free it immediately! */
                    ui_fdl_free_font_buf_locked();
                    s_sc_load_failed = 1u;
                } else {
                    ui_fdl_record_reopen_fail();
                    if (s_sc_reopen_fail_cnt >= S5_FDL_REOPEN_MAX_FAILS) {
                        ui_fdl_free_font_buf_locked();
                        s_sc_load_failed = 1u;
                    }
                }
                s5_ui_diag_event("FDLF", live_eng, live_bank, (uint32_t)newly_alloc);
            } else if (newly_alloc && live_bank == S5_FDL_BANK_SC) {
                ui_fdl_free_font_buf_locked();
            }
        }
    }

    s5_dmb_sy();
    __sync_lock_release(&s_sc_init_busy);
#endif
}

/* Pure-RAM teardown for dram_sleep (0x0644F9BE): ZERO RTOS semaphore, ZERO NAND I/O, ZERO FDL calls! */
void s5_ui_render_shutdown(void) {
#ifndef S5_HOST_TEST
    /* Never leave our SC ctx in the stock slot (normally impossible: sig shim restores it) */
    if (s_fdl_swap_orig != 0u && s_fdl_req_ctx != 0u)
        (void)ui_atomic_cas_u32((volatile uint32_t *)(uintptr_t)S5_FDL_CTX_PTR_VA,
                                s_fdl_req_ctx, s_fdl_swap_orig);
    s_fdl_req_ctx                = 0u;
    s_fdl_req_eng                = 0u;
    s_fdl_req_sp                 = 0u;
    s_fdl_swap_orig              = 0u;
    s_fdl_swap_sp                = 0u;
    /* Nodes themselves are torn down by s5_hook_remove_all() right after s5_ui_shutdown() */
    s_hk_fdl_cp_wai              = S5_HOOK_INVALID_ID;
    s_hk_fdl_cp_sig              = S5_HOOK_INVALID_ID;
    s_fdl_sc_ctx                 = 0u;
    s_fdl_sc_engine              = 0u;
    s_fdl_sc_ctx_hdr0            = 0u;
    s_fdl_sc_ctx_hdr2            = 0u;
    s_fdl_sc_closing             = 0u;
    s_fdl_sc_zombie_ctx          = 0u;
    s_fdl_sc_zombie_eng          = 0u;
    s_fdl_sc_zombie_hdr0         = 0u;
    s_fdl_sc_zombie_hdr2         = 0u;
    s_fdl_invalidated_ctx        = 0u;
    s_sc_zombie_font_buf         = 0;
    s_sc_font_buf                = 0;
    s_sc_load_failed             = 0u;
    s_sc_init_busy               = 0u;
    s_fdl_draw_busy              = 0u;
    s_sc_reopen_fail_cnt         = 0u;
    s_sc_reopen_backoff_until_ms = 0u;
    s_sc_reopen_skip_calls       = 0u;
    s5_dmb_sy();
#endif
}


/* Pure-integer proportional advance table for ASCII 0x20..0x7E in 1/32 em units (ZERO FPU!)
 * Calibrated directly against real 20_osdover.bin FDL pixel widths in pvc03v (digits = 16/32 em). */
static const uint8_t s_ascii_w32[95] = {
     9,  9, 12, 18, 17, 24, 21,  7, 11, 11, 14, 18,  9, 11,  9, 12, /* 0x20..0x2F: space..slash */
    16, 16, 16, 16, 16, 16, 16, 16, 16, 16,  9,  9, 18, 18, 18, 16, /* 0x30..0x3F: 0-9 : ; < = > ? */
    26, 20, 20, 20, 21, 18, 17, 22, 21,  9, 15, 20, 17, 24, 21, 22, /* 0x40..0x4F: @ A-O */
    19, 22, 20, 19, 18, 21, 19, 26, 19, 18, 18, 11, 12, 11, 16, 16, /* 0x50..0x5F: P-Z [ \ ] ^ _ */
    10, 16, 17, 15, 17, 16, 11, 17, 17,  8,  8, 16,  8, 25, 17, 17, /* 0x60..0x6F: ` a-o */
    17, 17, 12, 14, 11, 17, 15, 22, 15, 15, 14, 12,  9, 12, 18      /* 0x70..0x7E: p-z { | } ~ */
};

static int ui_is_cjk(uint32_t cp) {
    return (cp >= 0x2E80u && cp <= 0x9FFFu) || (cp >= 0xAC00u && cp <= 0xD7AFu) ||
           (cp >= 0xF900u && cp <= 0xFAFFu) || (cp >= 0xFF01u && cp <= 0xFF60u);
}

typedef struct {
    uint8_t width;
    uint8_t height;
} S5UiTextSize;

static S5UiTextSize ui_text_size(uint32_t style) {
    S5UiTextSize size;
    ui_style_wh(style, &size.width, &size.height);
    return size;
}

static const S5UiLangGlyph *ui_find_lang_glyph(const char *s) {
    if (s && ((uint8_t)s[0] >= 0x80u)) {
        char c0 = s[0];
        for (uint32_t i = 0u; i < sizeof(k_s5_lang_glyphs) / sizeof(k_s5_lang_glyphs[0]); ++i)
            if (k_s5_lang_glyphs[i].utf8_key[0] == c0 && s5_i18n_streq(s, k_s5_lang_glyphs[i].utf8_key))
                return &k_s5_lang_glyphs[i];
    }
    return 0;
}

static int32_t ui_scale_lang_dim(int32_t dim, uint32_t style) {
    return (dim * ui_style_px(style) + S5_FDL_SIZE_S5_MAIN / 2u) / S5_FDL_SIZE_S5_MAIN;
}

static void ui_draw_lang_glyph(int32_t surf_h, uint32_t color_id, uint32_t style,
                               int32_t x, int32_t y_top, const S5UiLangGlyph *glyph);

static int32_t ui_char_width_px(int32_t sz, uint32_t cp) {
    if (cp >= 0x20u && cp <= 0x7Eu)
        return ((int32_t)s_ascii_w32[cp - 0x20u] * sz + 16) >> 5;
    if (ui_is_cjk(cp))
        return sz; /* Fullwidth CJK Hanzi / punctuation */
    if (cp >= 0x0300u && cp <= 0x036Fu)
        return 0; /* Combining accents share the preceding base advance. */
    return (sz * 18 + 16) >> 5;
}

static int32_t ui_measure_text(const char *s, int32_t width) {
    if (!s) return 0;
    const uint8_t *p = (const uint8_t *)s;
    int32_t cx = 0;
    while (*p) cx += ui_char_width_px(width, ui_next_utf8(&p));
    return cx;
}

static int32_t ui_measure_styled_text(uint32_t style, const char *s) {
    const S5UiLangGlyph *glyph = ui_find_lang_glyph(s);
    if (glyph) return ui_scale_lang_dim(glyph->w_px, style);
    return ui_measure_text(s, ui_text_size(style).width);
}

int32_t s5_ui_gfx_measure_text(uint8_t style, const char *s) {
    return ui_measure_styled_text(style, s5_ui_tr(s));
}

/* noinline: the create_path shims locate our call by stack depth below sp_marker (<= 512 B),
 * which must not grow by inlining into a large render frame. */
static __attribute__((noinline)) void ui_draw_fdl_text(int32_t surf_h, uint32_t color_id, S5UiTextSize size,
                             int32_t x, int32_t y_top, const char *utf8) {
    if (!utf8 || !utf8[0] || !ui_fdl_ready())
        return;

    uint8_t desc[12] = { size.width, size.height };
#ifndef S5_HOST_TEST
    /* Address of this local marks our stack position; the create_path shims accept only a
     * caller SP a few hundred bytes below it (see ui_fdl_cp_is_ours). */
    volatile uint32_t sp_marker = 0u;
    int req_armed = 0;
    int draw_counted = 0;

    if (*(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA != S5_FDL_BANK_SC &&
        ui_has_non_ascii(utf8)) {
        /* Mark FDL draw active + full barrier BEFORE checking s_fdl_sc_closing / snapshotting
         * s_fdl_sc_ctx so ui_fdl_close_sc_ctx_for_sleep() cannot close sc_ctx underneath us! */
        s5_atomic_fetch_add_u32(&s_fdl_draw_busy, 1u);
        s5_dmb_sy();
        draw_counted = 1;

        uint32_t eng  = *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA;
        uint32_t bank = *(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA;
        if (eng != 0u && bank != S5_FDL_BANK_SC && s_fdl_sc_closing == 0u) {
            /* Snapshot volatile FDL state once with acquire barrier (ctx -> dmb -> engine) */
            uint32_t sc_ctx = s_fdl_sc_ctx;
            s5_dmb_sy();
            uint32_t sc_eng = s_fdl_sc_engine;
            uint8_t *font_buf = s_sc_font_buf;
            uint8_t  load_failed = s_sc_load_failed;

            /* Pure-RAM instant reopen if camera woke from sleep with s_sc_font_buf still resident;
             * gated by exponential backoff so failures never hammer eglSwapBuffers every frame. */
            if ((sc_ctx == 0u || sc_eng != eng) &&
                font_buf != 0 && load_failed == 0u &&
                !ui_fdl_reopen_backoff_active()) {
                if (__sync_lock_test_and_set(&s_sc_init_busy, 1u) == 0u) {
                    s5_dmb_sy();
                    /* Non-blocking zombie check: discards stale post-FDL_Deinit zombies on wake,
                     * while refusing to open a duplicate slot if a live zombie awaits heartbeat reap. */
                    ui_fdl_reap_zombies_locked(0);
                    uint32_t re_ctx = s_fdl_sc_ctx;
                    s5_dmb_sy();
                    uint32_t re_eng = s_fdl_sc_engine;
                    uint8_t *re_buf = s_sc_font_buf;
                    if (s_fdl_sc_zombie_ctx == 0u && s_fdl_sc_closing == 0u &&
                        (re_ctx == 0u || re_eng != eng) &&
                        re_buf != 0 && s_sc_load_failed == 0u) {
                        s_fdl_sc_ctx      = 0u;
                        s5_dmb_sy();
                        s_fdl_sc_engine   = 0u;
                        s_fdl_sc_ctx_hdr0 = 0u;
                        s_fdl_sc_ctx_hdr2 = 0u;
                        s5_dmb_sy();
                        uint32_t sem = 0u;
                        if (ui_fdl_sem_lock(&sem)) {
                            uint32_t live_eng  = *(const volatile uint32_t *)(uintptr_t)S5_FDL_ENGINE_PTR_VA;
                            uint32_t live_bank = *(const volatile uint32_t *)(uintptr_t)S5_FDL_BANK_ID_VA;
                            if (live_eng != 0u && live_bank != S5_FDL_BANK_SC) {
                                if (ui_fdl_open_sc_ctx_locked(live_eng)) {
                                    ui_fdl_reset_reopen_backoff();
                                } else {
                                    ui_fdl_record_reopen_fail();
                                    s5_ui_diag_event("FDLR", live_eng, s_sc_reopen_fail_cnt, live_bank);
                                }
                            }
                            ui_fdl_sem_unlock(sem);
                        } else {
                            ui_fdl_record_reopen_fail();
                            s5_ui_diag_event("FDLS", 3u, eng, bank);
                        }
                    }
                    s5_dmb_sy();
                    __sync_lock_release(&s_sc_init_busy);

                    /* Refresh snapshot after reopen attempt */
                    sc_ctx = s_fdl_sc_ctx;
                    s5_dmb_sy();
                    sc_eng = s_fdl_sc_engine;
                }
            }

            if (s_fdl_sc_closing == 0u && sc_ctx != 0u && sc_eng == eng &&
                ui_fdl_cp_hooks_live()) {
                /* Arm a one-shot request. The actual 0x0B14BF4C swap happens INSIDE
                 * s5_fw_text_create_path() right after its own wai_sem(0x138) and is undone right
                 * before its own sig_sem(0x138) (see ui_fdl_cp_wai_c / ui_fdl_cp_sig_c), so no other
                 * task can ever observe sc_ctx in the stock slot. CAS-claim so only one draw at a
                 * time can own the request. */
                if (ui_atomic_cas_u32(&s_fdl_req_ctx, 0u, 0xFFFFFFFFu)) {
                    s_fdl_req_eng = eng;
                    s_fdl_req_sp  = (uint32_t)(uintptr_t)&sp_marker;
                    s5_dmb_sy();
                    s_fdl_req_ctx = sc_ctx;
                    s5_dmb_sy();
                    req_armed = 1;
                }
            }
        }
    }
#endif
    uint32_t path = s5_fw_text_create_path(desc, utf8);
#ifndef S5_HOST_TEST
    if (req_armed) {
        uint32_t req_ctx = s_fdl_req_ctx;
        s5_dmb_sy();
        if (s_fdl_swap_orig != 0u) {
            /* The sig_sem shim did not run (e.g. 05_postboot1 re-DMA'd the callsite mid-call):
             * restore 0x0B14BF4C under the FDL sem ourselves. */
            ui_fdl_cp_restore_after_miss(req_ctx);
        }
        s_fdl_req_sp  = 0u;
        s_fdl_req_eng = 0u;
        s5_dmb_sy();
        s_fdl_req_ctx = 0u;
        s5_dmb_sy();
    }
    if (draw_counted) {
        s5_dmb_sy();
        s5_atomic_fetch_add_u32(&s_fdl_draw_busy, 0xFFFFFFFFu);
    }
#endif
    if (path == 0u)
        return;

    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);
    s5_fw_vg_load_identity();
    s5_fw_vg_translate(ui_i32_to_f32(x), ui_i32_to_f32(surf_h - y_top));
    s5_fw_vg_scale(F32_1_0, F32_NEG_1_0);
    (void)s5_fw_text_draw_path(desc, path, ui_color_rgba(color_id));
    s5_fw_text_release_path(path);

    /* Defer identity matrix & fill/stroke paint rebind until next non-text vector primitive!
     * Saves 3 OpenVG driver calls per consecutive text draw while guaranteeing exact state! */
    s_path_mat_dirty = 1u;
    s_paints_dirty   = 1u;
}

static void ui_draw_fdl_str(int32_t surf_h, uint32_t color_id, uint32_t style,
                            int32_t x, int32_t y_top, const char *s) {
    const S5UiLangGlyph *glyph = ui_find_lang_glyph(s);
    if (glyph) ui_draw_lang_glyph(surf_h, color_id, style, x, y_top, glyph);
    else ui_draw_fdl_text(surf_h, color_id, ui_text_size(style), x, y_top, s);
}

static void ui_draw_text_col(int32_t surf_h, uint32_t color_id, uint32_t style,
                             int32_t x, int32_t y_top, const char *s) {
    ui_draw_fdl_str(surf_h, color_id, style, x, y_top, s5_ui_tr(s));
}

/* Overflow-safe UTF-8 text drawer: guarantees text stays inside [x, x + max_w].
 * Automatically truncates at a valid UTF-8 codepoint boundary with "..." in a single FDL draw! */
static void ui_draw_text_fit(int32_t surf_h, uint32_t color_id, uint32_t style,
                             int32_t x, int32_t y_top, int32_t max_w, int align_right, const char *s) {
    s = s5_ui_tr(s);
    if (!s || !s[0] || max_w <= 0) return;
    int32_t full_w = ui_measure_styled_text(style, s);
    if (full_w <= max_w) {
        int32_t draw_x = align_right ? (x + max_w - full_w) : x;
        ui_draw_fdl_str(surf_h, color_id, style, draw_x, y_top, s);
        return;
    }

    S5UiTextSize size = ui_text_size(style);
    int32_t ell_w = ui_measure_text("...", size.width);
    if (ell_w > max_w) return;

    int32_t budget = max_w - ell_w;
    char tmp[128];
    const uint8_t *p = (const uint8_t *)s;
    const char *cut = s;
    int32_t cx = 0;
    while (*p) {
        const uint8_t *prev = p;
        uint32_t cp = ui_next_utf8(&p);
        int32_t adv = ui_char_width_px(size.width, cp);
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
    ui_draw_fdl_text(surf_h, color_id, size, draw_x, y_top, tmp);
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

static void ui_draw_text_centered(int32_t surf_h, uint32_t color_id, uint32_t style,
                                  int32_t x, int32_t y_top, int32_t w, const char *s) {
    s = s5_ui_tr(s);
    if (!s || !s[0] || w <= 0) return;
    int32_t tw = ui_measure_styled_text(style, s);
    if (tw <= w) {
        ui_draw_fdl_str(surf_h, color_id, style, x + (w - tw) / 2, y_top, s);
    } else {
        ui_draw_text_fit(surf_h, color_id, style, x, y_top, w, 0, s);
    }
}

/* Render one of the 8 regional-bank native language names (简体中文/繁體中文/日本語/한국어/
 * ไทย/हिन्दी/العربية/فارسی) directly via OpenVG vector paths so ALL 27 languages display in
 * their genuine native script simultaneously in EVERY camera language mode! */
static void ui_draw_lang_glyph(int32_t surf_h, uint32_t color_id, uint32_t style,
                               int32_t x, int32_t y_top, const S5UiLangGlyph *glyph) {
    if (!g_ui_state.gpu_ready) return;
    int32_t px = ui_style_px(style);
    int32_t h = ui_scale_lang_dim(glyph->h_px, style);
    int32_t y_bot = surf_h - y_top - (px + h) / 2;
    /* Convert the style ratio from Q8 to float bits by shifting its exponent. */
    uint32_t scale = ui_i32_to_f32((px * 256 + S5_FDL_SIZE_S5_MAIN / 2u) /
                                   S5_FDL_SIZE_S5_MAIN) - (8u << 23);
    uint32_t rgba = ui_color_rgba(color_id);
    uint32_t col[4] = {
        ui_u8_to_f32((uint8_t)(rgba >> 24)), ui_u8_to_f32((uint8_t)(rgba >> 16)),
        ui_u8_to_f32((uint8_t)(rgba >> 8)), ui_u8_to_f32((uint8_t)rgba),
    };
    ui_set_solid(g_ui_state.paint_fill, col);
    s5_fw_vg_seti(VG_FILL_RULE, (int32_t)VG_NON_ZERO);
    s5_fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);
    s5_fw_vg_load_identity();
    s5_fw_vg_translate(ui_i32_to_f32(x), ui_i32_to_f32(y_bot));
    s5_fw_vg_scale(scale, scale);
    s_path_mat_dirty = 1u;
    s5_fw_vg_draw_path_dmp(0u, VG_PATH_DATATYPE_S_16, 0x3E000000u /* 0.125f */, F32_0_0,
                           glyph->seg_cnt, glyph->segs, glyph->coords, VG_FILL_PATH);
}

/* Adaptive 1-line (48u) <-> 2-line (32u) text renderer inside a fixed-height S5D menu cell,
 * matching native Panasonic WB / ISO / Exposure long-label auto-wrapping:
 *   1. Fits at full style (48u)         -> crisp single-line 48u
 *   2. Overflows 48u with delimiter     -> balanced 2-line wrap at 32u (splits at space/_/-/:/slash)
 *   3. No delimiter                    -> 2-line wrap at a UTF-8 character boundary
 * align: 0 = left, 1 = center, 2 = right */
static __attribute__((noinline)) void ui_draw_text_adaptive_box(
        int32_t surf_h, uint32_t color_id, uint32_t style,
        int32_t x, int32_t ry, int32_t w, int32_t rh, int align, const char *s) {
    s = s5_ui_tr(s);
    if (!s || !s[0] || w <= 0) return;

    int32_t main_px = (int32_t)ui_style_px(style);
    int32_t tw = ui_measure_styled_text(style, s);
    if (tw <= w || !ui_is_s5_theme() || rh < 64) {
        int32_t ty = ry + (rh - main_px) / 2 + 1;
        if (tw <= w) {
            int32_t dx = (align == 1) ? (x + (w - tw) / 2)
                       : (align == 2) ? (x + w - tw) : x;
            ui_draw_fdl_str(surf_h, color_id, style, dx, ty, s);
        } else {
            ui_draw_text_fit(surf_h, color_id, style, x, ty, w, (align == 2) ? 1 : 0, s);
        }
        return;
    }

    S5UiTextSize sub_size = ui_text_size(S5_UI_STYLE_SUB);
    int32_t tw_sub = ui_measure_styled_text(S5_UI_STYLE_SUB, s);
    int32_t target_w = (tw_sub <= w * 2) ? (tw_sub / 2) : w;

    const uint8_t *p = (const uint8_t *)s;
    const uint8_t *fit_end = p;
    const uint8_t *mid_end = 0;
    const uint8_t *best_end = 0;
    const uint8_t *best_next = 0;
    int32_t best_score = 0x7FFFFFFF;
    int32_t cx = 0;

    while (*p) {
        const uint8_t *prev = p;
        uint32_t cp = ui_next_utf8(&p);
        int32_t cw = ui_char_width_px(sub_size.width, cp);
        if (cx + cw <= w && (uint32_t)(p - (const uint8_t *)s) < S5_UI_VAL_TEXT_MAX) {
            fit_end = p;
            if (*p && cx + cw <= target_w) mid_end = p;
        }

        int is_space = (cp == ' ');
        int is_delim = (cp == '_' || cp == '-' || cp == '/' || cp == ':' || cp == '.');
        if (is_space || is_delim) {
            const uint8_t *cand_end  = is_space ? prev : p;
            const uint8_t *cand_next = p;
            while (*cand_next == ' ') cand_next++;
            int32_t l1_w = is_space ? cx : (cx + cw);
            if (cand_end > (const uint8_t *)s && (uint32_t)(cand_end - (const uint8_t *)s) < S5_UI_VAL_TEXT_MAX &&
                *cand_next && l1_w <= w) {
                int32_t l2_w = tw_sub - (cx + cw);
                if (l2_w <= w || tw_sub > w * 2) {
                    int32_t diff = l1_w - target_w;
                    if (diff < 0) diff = -diff;
                    if (!is_space) diff += 8;
                    if (diff < best_score) {
                        best_score = diff;
                        best_end   = cand_end;
                        best_next  = cand_next;
                    }
                }
            }
        }
        cx += cw;
    }

    if (!best_end) {
        best_end = (mid_end && tw_sub - target_w < w) ? mid_end : fit_end;
        best_next = best_end;
    }
    const uint8_t *split_end = best_end;
    const uint8_t *split_next = best_next;
    while (*split_next == ' ') split_next++;

    char l1[S5_UI_VAL_TEXT_MAX];
    uint32_t n = 0u;
    for (const uint8_t *q = (const uint8_t *)s; q < split_end && n + 1u < sizeof(l1); ++q)
        l1[n++] = (char)*q;
    l1[n] = '\0';

    const char *l2 = (const char *)split_next;
    int32_t pitch = 34;
    int32_t sub_px = (int32_t)ui_style_px(S5_UI_STYLE_SUB);
    int32_t y1 = ry + (rh - (pitch + sub_px)) / 2;
    int32_t y2 = y1 + pitch;

    if (l1[0]) {
        int32_t w1 = ui_measure_styled_text(S5_UI_STYLE_SUB, l1);
        if (w1 <= w) {
            int32_t dx1 = (align == 1) ? (x + (w - w1) / 2)
                        : (align == 2) ? (x + w - w1) : x;
            ui_draw_fdl_str(surf_h, color_id, S5_UI_STYLE_SUB, dx1, y1, l1);
        } else {
            ui_draw_text_fit(surf_h, color_id, S5_UI_STYLE_SUB, x, y1, w, (align == 2) ? 1 : 0, l1);
        }
    }
    if (l2[0]) {
        int32_t w2 = ui_measure_styled_text(S5_UI_STYLE_SUB, l2);
        if (w2 <= w) {
            int32_t dx2 = (align == 1) ? (x + (w - w2) / 2)
                        : (align == 2) ? (x + w - w2) : x;
            ui_draw_fdl_str(surf_h, color_id, S5_UI_STYLE_SUB, dx2, y2, l2);
        } else {
            ui_draw_text_fit(surf_h, color_id, S5_UI_STYLE_SUB, x, y2, w, (align == 2) ? 1 : 0, l2);
        }
    }
}

static void ui_fmt_i32_local(char *dst, uint32_t cap, int32_t val) {
    if (!dst || cap < 2u) return;
    char tmp[14];
    uint32_t k = 0u, pos = 0u, u;
    if (val < 0) {
        dst[pos++] = '-';
        u = (uint32_t)(-(val + 1)) + 1u;
    } else {
        u = (uint32_t)val;
    }
    if (u == 0u) {
        tmp[k++] = '0';
    } else {
        while (u > 0u && k < 12u) {
            tmp[k++] = (char)('0' + (u % 10u));
            u /= 10u;
        }
    }
    while (k > 0u && pos + 1u < cap)
        dst[pos++] = tmp[--k];
    dst[pos] = '\0';
}

/* ========================= MODAL DIALOG / POPUP RENDERER ========================= */

static __attribute__((noinline)) void ui_render_dialog(int32_t vp_w, int32_t vp_h, int32_t surf_w, int32_t surf_h,
                                                       const S5UiDialogView *dlg) {
    (void)surf_w;
    if (!dlg || !dlg->active) return;
    s_touch_region_count = 0u;

    int s5_theme = ui_is_s5_theme();
    const uint32_t *col_bg  = s5_theme ? C_S5_DLG_PANEL  : C_DIALOG_BG;
    const uint32_t *col_bd  = s5_theme ? C_S5_WHITE_FG   : C_HIGHLIGHT;
    const uint32_t *col_acc = s5_theme ? C_S5_AMBER      : C_HIGHLIGHT;
    const uint32_t *col_bbg = s5_theme ? C_S5_DLG_BTN_BG : C_KEYCAP_BG;
    const uint32_t *col_bbd = s5_theme ? C_S5_DLG_BTN_BD : C_KEYCAP_BD;
    int32_t card_r          = s5_theme ? 0 : 10;
    int32_t btn_r           = s5_theme ? 0 : 6;
    uint32_t title_style    = s5_theme ? S5_UI_STYLE_S5_HDR : S5_UI_STYLE_MAIN;
    uint32_t body_style     = S5_UI_STYLE_MAIN; /* GDB-verified 48u (36*4/3) in S5 themes */

    /* 1. Backdrop: Authentic S5D Reset dialog uses full pure #000000 screen + top-left blue title + bottom-left U-tab */
    if (s5_theme) {
        ui_fill_solid_rect(surf_h, 0, 0, vp_w, vp_h, C_S5_BG);
        if (dlg->title[0]) {
            ui_draw_text_fit(surf_h, S5_UI_COL_ACCENT_BLUE, S5_UI_STYLE_S5_TITLE,
                             27, 24, vp_w - 54, 0, dlg->title);
        }
    } else {
        ui_fill_solid_rect(surf_h, 0, 0, vp_w, vp_h, C_DIALOG_SCRIM);
    }

    /* 2. Centered box (exact Stock S5D Reset r2c_04_reset_yesno.png: 620x308 @ (170,166), #000000 fill, 3px #DCDCDC border) */
    int32_t dw = s5_theme ? ((vp_w >= 660) ? 620 : (vp_w - 40)) : ((vp_w >= 680) ? 640 : (vp_w - 48));
    int32_t dh = s5_theme ? 308 : 286;
    int32_t dx = (vp_w - dw) / 2;
    int32_t dy = (vp_h - dh) / 2;

    ui_set_solid(g_ui_state.paint_fill, col_bg);
    ui_set_solid(g_ui_state.paint_stroke, col_bd);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, s5_theme ? F32_3_0 : F32_2_0);
    if (card_r == 0) {
        ui_draw_rect(surf_h, dx, dy, dw, dh, VG_FILL_PATH | VG_STROKE_PATH);
    } else {
        ui_draw_rrect(surf_h, dx, dy, dw, dh, card_r, VG_FILL_PATH | VG_STROKE_PATH);
    }

    /* 3. Dialog Header (Minimal theme draws title inside card; S5 themes show title top-left in Setup Blue like stock!) */
    if (!s5_theme) {
        ui_fill_solid_rect(surf_h, dx + 22, dy + 18, 5, 28, col_acc);
        ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, title_style, dx + 38, dy + 16, dw - 58, 0, dlg->title);
        ui_fill_solid_rect(surf_h, dx + 18, dy + 62, dw - 36, 1, C_DIVIDER_HI);
    }

    /* 4. Multi-line Message Body (up to 3 lines split on '\n', vertically centered in upper box like Stock Reset) */
    const char *msg_tr = s5_ui_tr(dlg->message);
    int32_t nlines = 0;
    {
        const char *q = msg_tr;
        while (nlines < 3 && q && *q) {
            nlines++;
            while (*q && *q != '\n') q++;
            if (*q == '\n') q++;
        }
    }
    const char *p = msg_tr;
    int32_t line_pitch = s5_theme ? ((nlines >= 3) ? 46 : 50) : 38;
    int32_t line_y;
    if (s5_theme) {
        /* Exact Stock Reset 1-line prompt cap top = dy+37 (166+37=203 -> y_top = dy+30) */
        if (nlines <= 1)      line_y = dy + 30;
        else if (nlines == 2) line_y = dy + 28;
        else                  line_y = dy + 14;
    } else {
        line_y = dy + 82;
    }
    for (int line = 0; line < 3 && p && *p; ++line) {
        char lbuf[96];
        uint32_t n = 0u;
        while (*p && *p != '\n' && n + 1u < sizeof(lbuf)) {
            if (*p != '\r') lbuf[n++] = *p;
            p++;
        }
        lbuf[n] = '\0';
        if (*p == '\n') p++;
        if (s5_theme) {
            ui_draw_text_centered(surf_h, S5_UI_COL_WHITE, body_style, dx + 22, line_y, dw - 44, lbuf);
        } else {
            ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, body_style, dx + 26, line_y, dw - 52, 0, lbuf);
        }
        line_y += line_pitch;
    }

    /* 5. Action Buttons (exact Stock S5D Reset: 240x80 @ y=dy+171=337, gap=80 -> x=200 & x=520) */
    int32_t bh = s5_theme ? 80 : 50;
    int32_t by = s5_theme ? (dy + 171) : (dy + dh - bh - 20);
    int32_t bw = s5_theme ? 240 : 200;
    uint32_t cnt = (dlg->btn_count == 2u) ? 2u : 1u;

    for (uint32_t b = 0u; b < cnt; ++b) {
        int32_t bx;
        if (cnt == 1u) {
            bx = dx + (dw - bw) / 2;
        } else {
            int32_t gap = s5_theme ? 80 : 28;
            int32_t total_w = bw * 2 + gap;
            bx = dx + (dw - total_w) / 2 + (int32_t)b * (bw + gap);
        }

        ui_touch_region(bx, by, bw, bh, S5_UI_TOUCH_DIALOG, b);
        int focused = (b == dlg->focus_btn);
        if (focused) {
            ui_set_solid(g_ui_state.paint_fill, col_acc);
            if (btn_r == 0) ui_draw_rect(surf_h, bx, by, bw, bh, VG_FILL_PATH);
            else            ui_draw_rrect(surf_h, bx, by, bw, bh, btn_r, VG_FILL_PATH);
        } else {
            ui_set_solid(g_ui_state.paint_fill, col_bbg);
            if (s5_theme) {
                ui_draw_rect(surf_h, bx, by, bw, bh, VG_FILL_PATH);
            } else {
                ui_set_solid(g_ui_state.paint_stroke, col_bbd);
                s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_2_0);
                ui_draw_rrect(surf_h, bx, by, bw, bh, btn_r, VG_FILL_PATH | VG_STROKE_PATH);
            }
        }

        int32_t text_y = s5_theme ? (by + (bh - (int32_t)S5_FDL_SIZE_S5_MAIN) / 2 + 1) : (by + 7);
        ui_draw_text_centered(surf_h, focused ? S5_UI_COL_DARK : S5_UI_COL_WHITE, body_style,
                              bx + 10, text_y, bw - 20, dlg->btn_labels[b]);
    }

    /* 6. Crisp bottom-left U-turn return icon (exact match to Stock S5D Reset dialog!) */
    if (s5_theme) {
        ui_draw_s5_return_icon(surf_h, vp_h, C_S5_WHITE_FG);
        ui_touch_region(10, vp_h - 75, 86, 75, S5_UI_TOUCH_BACK, 0u);
    }
}

/* Authentic Panasonic S5D [DISP. X] dismiss badge inside DISP. tooltip (pixel-measured 118x44 from m02_main_disp_r0.png:
 * condensed tall 'DISP.' 71x27px using desc=[29,40] + crisp 30x30px 4.5px-stroke 'X' right-side-up!) */
static void ui_draw_disp_close_badge(int32_t surf_h, int32_t x, int32_t y, int32_t w, int32_t h) {
    ui_set_solid(g_ui_state.paint_fill, C_S5_BG);
    ui_set_solid(g_ui_state.paint_stroke, C_S5_ICON_MUTED);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_2_0);
    ui_draw_rect(surf_h, x, y, w, h, VG_FILL_PATH | VG_STROKE_PATH);

    /* Condensed tall 'DISP.' (desc=[29,40] -> cap height 27px @ y+9..y+36, x+9..x+79) */
    ui_draw_text_col(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_BADGE, x + 9, y + 3, "DISP.");

    /* Bold crisp 30x30px vector 'X' icon on the right side of the badge (stroke 4.5px) */
    int32_t cx = x + w - 23;
    int32_t cy = y + h / 2;
    static const int8_t slash1[4] = { -12, -12,  12,  12 };
    static const int8_t slash2[4] = { -12,  12,  12, -12 };
    ui_ico_stroke_poly(surf_h, cx, cy, slash1, 2u, 0x40900000u /* 4.5f */, C_S5_WHITE_FG);
    ui_ico_stroke_poly(surf_h, cx, cy, slash2, 2u, 0x40900000u /* 4.5f */, C_S5_WHITE_FG);
}

static int32_t ui_s5_subpage_row_height(int32_t vp_h) {
    if (vp_h > 640) {
        int32_t rh = (vp_h - 88 - 90) / (int32_t)S5_UI_SUBPAGE_ROWS;
        return rh > 120 ? 120 : rh;
    }
    int32_t rh = (vp_h - 88 - 80) / (int32_t)S5_UI_SUBPAGE_ROWS;
    if (rh < 52) return 52;
    return rh > 77 ? 77 : rh;
}

/* ========================= AUTHENTIC S5D DISP. TOOLTIP POPOVER =========================
 * Pixel + GDB-calibrated 1:1 to real S5D__V29.bin `m02_main_disp_r0.png`:
 *   - NO full-screen dimming scrim (highlighted amber bar stays 100% vivid right above/below!)
 *   - Anchored right below the active amber row (flips above for lower rows 3..5)
 *   - Exact box: x=344..946 (w=603), h=284, solid #000000 fill, crisp 3px #BEBEBE border (rx=0)
 *   - Official 48u (36*4/3) native FDL #DCDCDC description text @ (dx+16, dy+14 -> cap y=dy+21), 56px pitch
 *   - Bottom-right [DISP. X] dismiss badge @ (dx+dw-122, dy+dh-52, 117x44) */
static __attribute__((noinline)) void ui_render_help(int32_t vp_w, int32_t vp_h, int32_t surf_h,
                                                     const S5UiHelpView *help) {
    if (!help || !help->active) return;

    int32_t dw = (vp_w >= 660) ? 603 : (vp_w - 32);
    int32_t dh = 284;
    int32_t dx = vp_w - dw - 13; /* 344 on 960px LCD -> right edge at 947 (matches 344..946!) */
    if (dx < 16) dx = 16;

    /* Compute anchored Y directly below the highlighted amber row, flipping above for bottom rows */
    int32_t ry0 = 88;
    int32_t rh = ui_s5_subpage_row_height(vp_h);

    int32_t dy;
    if (help->anchor_row == 0xFFu) {
        /* Inside right-side drawer: place cleanly on the left/center */
        dy = (vp_h - dh) / 2;
    } else {
        int32_t row_y = ry0 + (int32_t)help->anchor_row * rh;
        if (row_y + rh + 2 + dh <= vp_h - 10) {
            dy = row_y + rh + 2;
        } else {
            dy = row_y - dh - 2;
            if (dy < 12) dy = 12;
        }
    }

    ui_touch_region(dx, dy, dw, dh, S5_UI_TOUCH_KEY, S5_UI_KEY_DISP);
    /* 1. Pure black opaque fill + crisp 3px #BEBEBE sharp rectangular border (rx=0) */
    ui_set_solid(g_ui_state.paint_fill, C_S5_BG);
    ui_set_solid(g_ui_state.paint_stroke, C_S5_HELP_BD);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_3_0);
    ui_draw_rect(surf_h, dx, dy, dw, dh, VG_FILL_PATH | VG_STROKE_PATH);

    /* Native 48u FDL text, with up to four lines above the dismiss badge. */
    const uint8_t *p = (const uint8_t *)s5_ui_tr(help->body);
    S5UiTextSize size = ui_text_size(S5_UI_STYLE_MAIN);
    int32_t line_w = dw - 32;
    int reflow = 0;
    int32_t width = 0;
    for (const uint8_t *scan = p; scan && *scan;) {
        uint32_t cp = ui_next_utf8(&scan);
        if (cp == '\n') width = 0;
        else if (cp != '\r') width += ui_char_width_px(size.width, cp);
        if (width > line_w) {
            reflow = 1;
            break;
        }
    }

    int32_t line_y = dy + 14; /* cap top at dy+21 (142+21=163, exact 1:1 with m02_main_disp_r0.png!) */
    for (int line = 0; line < 4 && p && *p; ++line) {
        char lbuf[96];
        const uint8_t *start = p;
        const uint8_t *space = 0;
        const uint8_t *prev = p;
        width = 0;
        while (*p && (reflow || *p != '\n')) {
            const uint8_t *next = p;
            uint32_t cp = ui_next_utf8(&next);
            if (cp == '\n') cp = ' ';
            int32_t advance = cp == '\r' ? 0 : ui_char_width_px(size.width, cp);
            if (width + advance > line_w || next - start > (int32_t)sizeof(lbuf) - 4) {
                /* Keep a Latin word together when it straddles the wrap point. */
                if (space && cp > ' ' && cp <= '~' && *prev > ' ' && *prev <= '~')
                    p = space;
                else if (prev > start && (cp == 0x3001u || cp == 0x3002u ||
                          cp == 0xff0cu || cp == 0xff01u || cp == 0xff1fu || cp == 0x300du))
                    p = prev; /* Keep CJK punctuation with the preceding character. */
                break;
            }
            if (cp == ' ' && p > start) space = p;
            if (cp >= 0x80u) space = 0;
            width += advance;
            prev = p;
            p = next;
        }
        const uint8_t *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\r' || end[-1] == '\n')) --end;
        uint32_t length = 0;
        while (start < end) {
            char c = (char)*start++;
            if (c != '\r') lbuf[length++] = c == '\n' ? ' ' : c;
        }
        while (*p == ' ' || *p == '\r') ++p;
        if (*p == '\n') ++p;
        if (line == 3 && *p) {
            lbuf[length++] = '.';
            lbuf[length++] = '.';
            lbuf[length++] = '.';
        }
        lbuf[length] = '\0';
        ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_MAIN, dx + 16, line_y, line_w, 0, lbuf);
        line_y += 56;
    }

    /* 3. Authentic bottom-right [DISP. X] dismiss badge inside tooltip (118x44 @ dx+dw-122, dy+dh-52) */
    ui_draw_disp_close_badge(surf_h, dx + dw - 122, dy + dh - 52, 118, 44);
}

/* Authentic Panasonic S5D top-right numbered page tabs (1:1 to `Focus/Shutter` & `Monitor/Display`
 * `ref_02_gear_mon_l3.png`):
 *   - 48x48 px square tabs right-aligned at right_x, y_top
 *   - Inactive: #000000 fill + 3px #646464 border + #646464 digit
 *   - Active  : solid active_bg fill (#006EFF / lframe_col) + #000000 black digit
 *   - Touch target encodes target_sel (bits 6..7: 0=ITEM, 1=OPTION, 2=L1, 3=L2) | page_idx (bits 0..5) */
static int32_t ui_draw_s5_page_tabs(int32_t surf_h, int32_t right_x, int32_t y_top,
                                    uint32_t cur_p, uint32_t total_pages,
                                    uint32_t target_sel, const uint32_t *active_bg) {
    if (total_pages <= 1u) return 0;
    const uint32_t max_vis = 5u;
    uint32_t vis = (total_pages > max_vis) ? max_vis : total_pages;
    uint32_t start_p = 1u;
    if (total_pages > max_vis) {
        if (cur_p > 3u) start_p = cur_p - 2u;
        if (start_p + max_vis - 1u > total_pages) start_p = total_pages - max_vis + 1u;
    }

    const int32_t tab_w = 48;
    const int32_t tab_h = 48;
    const int32_t gap   = (vis <= 3u) ? 28 : 12;
    int32_t tot_w = (int32_t)vis * tab_w + (int32_t)(vis - 1u) * gap;
    int32_t x0    = right_x - tot_w;
    int32_t hit_pad = gap / 2;

    for (uint32_t i = 0u; i < vis; ++i) {
        uint32_t p = start_p + i;
        int32_t tx = x0 + (int32_t)i * (tab_w + gap);
        int is_act = (p == cur_p);

        if (is_act) {
            ui_fill_solid_rect(surf_h, tx, y_top, tab_w, tab_h, active_bg);
        } else {
            ui_set_solid(g_ui_state.paint_fill, C_S5_BG);
            ui_set_solid(g_ui_state.paint_stroke, C_S5_ICON_MUTED);
            s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_3_0);
            ui_draw_rect(surf_h, tx, y_top, tab_w, tab_h, VG_FILL_PATH | VG_STROKE_PATH);
        }

        char pnum[8];
        ui_fmt_i32_local(pnum, sizeof(pnum), (int32_t)p);
        uint8_t sty = (p >= 10u) ? S5_UI_STYLE_SUB : S5_UI_STYLE_S5_HDR;
        int32_t fh  = (p >= 10u) ? (int32_t)S5_FDL_SIZE_S5_SUB : (int32_t)S5_FDL_SIZE_S5_HDR;
        ui_draw_text_centered(surf_h, is_act ? S5_UI_COL_DARK : S5_UI_COL_MUTED, sty,
                              tx, y_top + (tab_h - fh) / 2, tab_w, pnum);

        if (p <= 64u) {
            uint32_t idx = ((target_sel & 3u) << 6) | ((p - 1u) & 0x3Fu);
            ui_touch_region(tx - hit_pad, y_top - 4, tab_w + hit_pad * 2, tab_h + 8,
                            S5_UI_TOUCH_SCROLL, idx);
        }
    }
    return tot_w;
}

/* ========================= AUTHENTIC S5 RIGHT-SIDE OPTION DRAWER =========================
 * Pixel-calibrated to real S5D__V29.bin `15_sleep_mode_sub.png`:
 *   - Left 80% black scrim @ x=0..612 dims parent screen to exact 20% brightness
 *   - Crisp 5px #323232 vertical divider @ x=613..617
 *   - Pure #010101 right drawer @ x=618..959 with centered zebra rows @ x=629..949 (y0=88, rh=77)
 *   - Bottom-left return icon redrawn crisp #DCDCDC on top of scrim in sub-page mode!
 */
static __attribute__((noinline)) void ui_render_drawer(int32_t vp_w, int32_t vp_h, int32_t surf_h,
                                                       const S5UiDrawerView *drw, int show_return_btn) {
    if (!drw || !drw->active) return;
    const S5UiItemSpec *sp = s5_ui_get_item_spec(drw->item);
    if (!sp) return;

    int32_t div_x = vp_w - 347; /* 613 on 960px LCD */
    if (div_x < vp_w / 2) div_x = vp_w / 2;
    s_touch_region_count = 0u;
    ui_touch_region(0, 0, div_x, vp_h, S5_UI_TOUCH_BACK, 0u);

    /* 1. Left 80% black scrim + 5px #323232 divider (y=10..vp_h, exact match to 02_hpvol_slider.png) + #000000 right panel */
    ui_fill_solid_rect(surf_h, 0, 0, div_x, vp_h, C_S5_SCRIM_80);
    ui_fill_solid_rect(surf_h, div_x, 10, 5, vp_h - 10, C_S5_DRAWER_DIV);
    ui_fill_solid_rect(surf_h, div_x + 5, 0, vp_w - (div_x + 5), vp_h, C_S5_BG);

    int32_t rx = div_x + 16; /* 629 on 960px LCD */
    int has_scroll = ((drw->kind == S5_UI_DRAWER_ENUM) && drw->count > S5_UI_SUBPAGE_ROWS);
    int32_t rw = vp_w - rx - (has_scroll ? 16 : 11); /* 320 on 960px LCD */
    int32_t ry0 = 88;
    int32_t rh = ui_s5_subpage_row_height(vp_h);

    if (drw->kind == S5_UI_DRAWER_TOGGLE || drw->kind == S5_UI_DRAWER_ENUM) {
        static const char *const k_tog_opt[2] = { "ON", "OFF" };
        uint32_t vis = (drw->count > drw->scroll) ? (uint32_t)(drw->count - drw->scroll) : 0u;
        if (vis > S5_UI_SUBPAGE_ROWS) vis = S5_UI_SUBPAGE_ROWS;

        /* Even populated rows (0,2,4) = #111111 zebra, odd = #000000; empty trailing rows stay pure black (matches 15_sleep_mode_sub.png!) */
        for (uint32_t r = 0u; r < vis; ++r) {
            uint32_t idx = (uint32_t)drw->scroll + r;
            int sel = (idx == drw->sel);
            int32_t ry = ry0 + (int32_t)r * rh;
            ui_touch_region(rx, ry, rw, rh, S5_UI_TOUCH_OPTION, idx);
            if (sel) {
                ui_fill_solid_rect(surf_h, rx, ry, rw, rh, C_S5_AMBER);
            } else if ((r & 1u) == 0u) {
                ui_fill_solid_rect(surf_h, rx, ry, rw, rh, C_S5_ZEBRA);
            }

            const char *opt = "";
            if (drw->kind == S5_UI_DRAWER_TOGGLE) {
                opt = (idx < 2u) ? k_tog_opt[idx] : "";
            } else if (sp->enum_labels && idx < sp->enum_count && sp->enum_labels[idx]) {
                opt = sp->enum_labels[idx];
            }

            ui_draw_text_adaptive_box(surf_h, sel ? S5_UI_COL_DARK : S5_UI_COL_WHITE,
                                      S5_UI_STYLE_S5_VAL, rx + 10, ry, rw - 20, rh, 1, opt);
        }

        if (has_scroll && drw->count > 1u) {
            uint32_t drw_pages = ((uint32_t)drw->count + S5_UI_SUBPAGE_ROWS - 1u) / S5_UI_SUBPAGE_ROWS;
            uint32_t drw_cur_p = ((uint32_t)drw->scroll / S5_UI_SUBPAGE_ROWS) + 1u;
            if (drw_cur_p > drw_pages) drw_cur_p = drw_pages;

            /* Clean Panasonic `1/5` page counter (matches stock Language screen; NO cramped tabs in narrow drawer) */
            char ptxt[12];
            ui_fmt_page_counter(ptxt, sizeof(ptxt), drw_cur_p, drw_pages);
            int32_t pw = s5_ui_gfx_measure_text(S5_UI_STYLE_SUB, ptxt);
            ui_draw_text_col(surf_h, S5_UI_COL_MUTED, S5_UI_STYLE_SUB, vp_w - 14 - pw, 28, ptxt);

            /* Tapping the right scrollbar track or `1/5` counter steps to prev/next page without cluttering UI */
            uint32_t next_p = (drw_cur_p < drw_pages) ? drw_cur_p : 0u; /* 0-based page index */
            uint32_t prev_p = (drw_cur_p > 1u) ? (drw_cur_p - 2u) : (drw_pages - 1u);
            ui_touch_region(vp_w - 80, 8, 80, 68, S5_UI_TOUCH_SCROLL, (1u << 6) | (next_p & 0x3Fu));

            int32_t trk_h = (int32_t)S5_UI_SUBPAGE_ROWS * rh;
            ui_fill_solid_rect(surf_h, vp_w - 10, ry0, 5, trk_h, C_S5_SCROLL_TRK);
            int32_t thumb_h = (trk_h * (int32_t)S5_UI_SUBPAGE_ROWS) / (int32_t)drw->count;
            if (thumb_h < 40) thumb_h = 40;
            int32_t thumb_y = ry0 + ((trk_h - thumb_h) * (int32_t)drw->sel) / (int32_t)(drw->count - 1u);
            ui_fill_solid_rect(surf_h, vp_w - 10, thumb_y, 5, thumb_h, C_S5_SCROLL_THM);
            ui_touch_region(vp_w - 28, ry0, 28, trk_h / 2, S5_UI_TOUCH_SCROLL, (1u << 6) | (prev_p & 0x3Fu));
            ui_touch_region(vp_w - 28, ry0 + trk_h / 2, 28, trk_h - trk_h / 2, S5_UI_TOUCH_SCROLL, (1u << 6) | (next_p & 0x3Fu));
        }
    } else if (drw->kind == S5_UI_DRAWER_INT) {
        /* Authentic Panasonic S5D Headphone Volume Vertical Segmented Bar Gauge
         * Pixel-calibrated 1:1 to real S5D__V29.bin `02_hpvol_slider.png`:
         *   - Top crisp #DCDCDC large numeric readout (no loud amber box!)
         *   - 15 vertical segments (25x22px, 2px black gaps, x=765..789, y=194..551)
         *     filled bottom-up in #FFB316 amber over #282828 dark charcoal
         *   - 3 right-aligned scale ticks (max / mid / min) to the left of the bar
         *   - 2 sleek 50x28px sharp-miter open V-chevrons (up/down) to the right of the bar */
        int32_t panel_x = div_x + 5;
        int32_t panel_w = vp_w - panel_x;
        int32_t bar_x   = div_x + 152; /* 765 on 960px LCD */
        int32_t bar_w   = 25;
        int32_t seg_h   = 22;
        int32_t seg_gap = 2;
        int32_t bar_y0  = 194;
        if (vp_h > 640) {
            bar_y0 += (vp_h - 640) / 2;
        } else if (bar_y0 + 15 * (seg_h + seg_gap) > vp_h - 36) {
            seg_h = (vp_h - bar_y0 - 36) / 15 - seg_gap;
            if (seg_h < 10) seg_h = 10;
        }
        int32_t pitch = seg_h + seg_gap;
        int32_t span  = (int32_t)sp->int_max - (int32_t)sp->int_min;

        /* 1. Top Large Readout (numeric + unit / LEVEL, or custom formatted string)
         *    Calibrated to r2b_02b_hpvol_gauge_up.png: 95u digit cap y=61..125, LEVEL 32u cap y=104..125 */
        if (!sp->format_val) {
            char nbuf[14];
            ui_fmt_i32_local(nbuf, sizeof(nbuf), drw->cur_val);
            int32_t num_w = s5_ui_gfx_measure_text(S5_UI_STYLE_S5_GAUGE_NUM, nbuf);
            int32_t y_num = bar_y0 - 146; /* 48 on 640px LCD -> cap y=61..125 (stock 61..124!) */
            if (y_num < 14) y_num = 14;

            if (sp->int_unit && sp->int_unit[0]) {
                int32_t unit_w  = s5_ui_gfx_measure_text(S5_UI_STYLE_S5_HDR, sp->int_unit);
                int32_t tot_w   = num_w + 6 + unit_w;
                int32_t start_x = panel_x + (panel_w - tot_w) / 2;
                if (start_x < panel_x + 12) start_x = panel_x + 12;
                ui_draw_text_col(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_GAUGE_NUM, start_x, y_num, nbuf);
                ui_draw_text_col(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_HDR,
                                 start_x + num_w + 6, y_num + 44, sp->int_unit);
            } else {
                const char *lbl = "LEVEL";
                int32_t lbl_w   = s5_ui_gfx_measure_text(S5_UI_STYLE_SUB, lbl);
                int32_t tot_w   = lbl_w + 16 + num_w;
                int32_t start_x = panel_x + (panel_w - tot_w) / 2;
                if (start_x < panel_x + 12) start_x = panel_x + 12;
                ui_draw_text_col(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_SUB, start_x, y_num + 51, lbl);
                ui_draw_text_col(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_GAUGE_NUM,
                                 start_x + lbl_w + 16, y_num, nbuf);
            }
        } else {
            char vbuf[S5_UI_VAL_TEXT_MAX];
            s5_ui_format_int_value(drw->item, drw->cur_val, vbuf, sizeof(vbuf));
            int32_t y_txt = bar_y0 - 112;
            if (y_txt < 20) y_txt = 20;
            ui_draw_text_centered(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_VAL,
                                  panel_x + 12, y_txt, panel_w - 24, vbuf);
        }

        /* 2. 15 Vertical Segmented Bars (pure integer math — ZERO FPU!) */
        int32_t filled = 0;
        if (span > 0) {
            int32_t rel = drw->cur_val - (int32_t)sp->int_min;
            if (rel <= 0) {
                filled = 0;
            } else if (rel >= span) {
                filled = 15;
            } else {
                filled = (rel * 15 + span / 2) / span;
                if (filled < 1) filled = 1;
                if (filled > 14) filled = 14;
            }
        }
        for (int32_t s = 0; s < 15; ++s) {
            int lit = ((15 - s) <= filled);
            ui_fill_solid_rect(surf_h, bar_x, bar_y0 + s * pitch, bar_w, seg_h,
                               lit ? C_S5_AMBER : C_S5_GAUGE_OFF);
        }

        /* 3. Scale Tick Labels (max / mid / min) right-aligned to the left of the bar (27u = 18px cap) */
        int32_t tick_x = panel_x + 8;
        int32_t tick_w = (bar_x - 16) - tick_x;
        if (tick_w > 24) {
            char tbuf[14];
            if (span > 0) {
                ui_fmt_i32_local(tbuf, sizeof(tbuf), (int32_t)sp->int_max);
                ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_TICK,
                                 tick_x, bar_y0 - 12, tick_w, 1, tbuf);
            }
            if (span >= 2) {
                int32_t mid_v = ((int32_t)sp->int_min + (int32_t)sp->int_max + 1) / 2;
                ui_fmt_i32_local(tbuf, sizeof(tbuf), mid_v);
                ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_TICK,
                                 tick_x, bar_y0 + 7 * pitch - 13, tick_w, 1, tbuf);
            }
            ui_fmt_i32_local(tbuf, sizeof(tbuf), (int32_t)sp->int_min);
            ui_draw_text_fit(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_S5_TICK,
                             tick_x, bar_y0 + 14 * pitch + seg_h - 11, tick_w, 1, tbuf);
        }

        /* 4. Sleek Sharp-Miter Open Chevrons (Up / Down) to the right of the bar */
        int32_t chev_x = bar_x + bar_w + 70; /* 860 on 960px LCD */
        if (chev_x + 28 > vp_w) chev_x = vp_w - 28;
        int32_t chev_up_y = bar_y0 + 76;              /* 270 on 640px LCD */
        int32_t chev_dn_y = bar_y0 + 15 * pitch - 84; /* 470 on 640px LCD */
        int32_t bar_h_tot = 14 * pitch + seg_h;
        int32_t split_x   = bar_x + bar_w + 18;       /* ~808 on 960px LCD */
        int32_t mid_y     = bar_y0 + bar_h_tot / 2;
        /* Top big numeric readout ("70 %") also acts as a generous confirm tap zone (no cluttered OK button!) */
        ui_touch_region(panel_x, 0, panel_w, bar_y0 - 16, S5_UI_TOUCH_KEY, S5_UI_KEY_SET);
        /* Generous 186px-wide gauge drag zone (+16px top/bottom pad for crisp 0%/100% reach) */
        ui_touch_region(panel_x + 4, bar_y0 - 16, split_x - (panel_x + 4), bar_h_tot + 32,
                        S5_UI_TOUCH_GAUGE, 0u);
        /* Generous right-half Up / Down chevron tap zones (152x196px each) */
        ui_touch_region(split_x, bar_y0 - 16, vp_w - split_x, (mid_y - (bar_y0 - 16)),
                        S5_UI_TOUCH_KEY, S5_UI_KEY_UP);
        ui_touch_region(split_x, mid_y, vp_w - split_x, (bar_y0 + bar_h_tot + 16) - mid_y,
                        S5_UI_TOUCH_KEY, S5_UI_KEY_DOWN);
        ui_draw_s5_gauge_chevron(surf_h, chev_x, chev_up_y, 0,
                                 (drw->cur_val < sp->int_max) ? C_S5_WHITE_FG : C_S5_FRAME);
        ui_draw_s5_gauge_chevron(surf_h, chev_x, chev_dn_y, 1,
                                 (drw->cur_val > sp->int_min) ? C_S5_WHITE_FG : C_S5_FRAME);
    }

    /* 3. Redraw crisp bottom-left return button ON TOP of the 80% scrim (exact match to 15_sleep_mode_sub.png!) */
    if (show_return_btn) {
        ui_draw_s5_return_icon(surf_h, vp_h, C_S5_WHITE_FG);
    }
}

/* Authentic Panasonic S5D Centered Info Popup (1:1 to Stock `r2b_04_reset_dialog.png`:
 * full-screen 80% dark scrim + centered 686x118 #000000 box with 3px #DCDCDC border + 48u text) */
static __attribute__((noinline)) void ui_render_s5_info_toast(int32_t vp_w, int32_t vp_h,
                                                              int32_t surf_h, const char *toast) {
    if (!toast || !toast[0]) return;
    s_touch_region_count = 0u;
    ui_touch_region(0, 0, vp_w, vp_h, S5_UI_TOUCH_TOAST, 0u);
    ui_fill_solid_rect(surf_h, 0, 0, vp_w, vp_h, C_S5_SCRIM_80);

    int32_t text_w = s5_ui_gfx_measure_text(S5_UI_STYLE_MAIN, toast);
    int32_t tw = 686;
    if (text_w + 80 > tw) tw = text_w + 80;
    if (tw > vp_w - 60)   tw = vp_w - 60;
    int32_t th = 118;
    int32_t tx = (vp_w - tw) / 2;
    int32_t ty = (vp_h - th) / 2;

    ui_set_solid(g_ui_state.paint_fill, C_S5_BG);
    ui_set_solid(g_ui_state.paint_stroke, C_S5_WHITE_FG);
    s5_fw_vg_setf(VG_STROKE_LINE_WIDTH, F32_3_0);
    ui_draw_rect(surf_h, tx, ty, tw, th, VG_FILL_PATH | VG_STROKE_PATH);
    ui_draw_text_centered(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_MAIN,
                          tx + 24, ty + (th - (int32_t)S5_FDL_SIZE_S5_MAIN) / 2 + 1, tw - 48, toast);
}

/* ========================= AUTHENTIC S5 POWER SAVE MODE SUB-PAGE RENDERER (THEME 0) =========================
 * Pixel-calibrated to real DC-S5D FW V2.90 `14_power_save_mode.png` & `15_sleep_mode_sub.png`:
 *   - Pure #000000 black backdrop, ZERO L1/L2 sidebar, ZERO top divider bar, ZERO '>' chevrons
 *   - Top-left title @ (27, 25) in Setup Panasonic Blue #468CFF
 *   - Full-width 6-row zebra list @ x=10..949, y0=88, rh=77 (even populated=#111111, odd & empty=#000000)
 *   - Focused row: full-width solid #FFB316 amber bar + crisp #010101 black text
 *   - Value centered in right column @ x=629..949 (cx=789, aligned with right-side option drawer!)
 *   - Authentic open-top #171717 touch tab + U-turn return icon @ x=11..95, y=vp_h-75..vp_h-1
 */
static __attribute__((noinline)) void ui_render_panel_s5_subpage(int32_t vp_w, int32_t vp_h, int32_t surf_w, int32_t surf_h,
                                                                 uint32_t cursor, uint32_t scroll_top,
                                                                 S5UiHandle cur_page, uint32_t depth, uint32_t total_items) {
    /* 1. Pure Black Backdrop (#000000) via hardware vgClear() */
    s5_fw_vg_setfv(VG_CLEAR_COLOR, 4, C_S5_BG);
    s5_fw_vg_clear(0, 0, surf_w, surf_h);

    uint8_t zone = s_render_rail.focus_zone;
    uint32_t total_rows = 0u;
    uint32_t active_row = 0u;
    uint32_t row_scroll = 0u;
    const char *title = "Luminol";

    if (zone == S5_UI_FOCUS_L1) {
        title      = "Luminol";
        total_rows = (uint32_t)s_render_rail.l1_count;
        active_row = (uint32_t)s_render_rail.l1_sel;
        row_scroll = (uint32_t)s_render_rail.l1_scroll;
    } else if (zone == S5_UI_FOCUS_L2 && s_render_rail.has_l2) {
        title      = s5_ui_get_page_title(s_render_rail.active_l1);
        total_rows = (uint32_t)s_render_rail.l2_count;
        active_row = (uint32_t)s_render_rail.l2_sel;
        row_scroll = (uint32_t)s_render_rail.l2_scroll;
    } else {
        zone = S5_UI_FOCUS_LIST;
        if (depth > 1u) {
            title = s5_ui_get_page_title(cur_page);
        } else if (s_render_rail.has_l2) {
            title = s5_ui_get_page_title(s_render_rail.active_l2);
        } else {
            title = s5_ui_get_page_title(s_render_rail.active_l1);
        }
        total_rows = total_items;
        active_row = cursor;
        row_scroll = scroll_top;
    }
    if (!title || !title[0]) title = "Luminol";

    /* 2. Top-left Setup Blue Title (#468CFF) — zero top divider bar! */
    uint32_t total_pages = (total_rows == 0u) ? 1u : ((total_rows + S5_UI_SUBPAGE_ROWS - 1u) / S5_UI_SUBPAGE_ROWS);

    int32_t title_max_w = vp_w - 54;
    if (total_pages > 1u) {
        uint32_t target_sel = (zone == S5_UI_FOCUS_L1) ? 2u
                            : (zone == S5_UI_FOCUS_L2) ? 3u : 0u;
        uint32_t page_from_scroll = (row_scroll / S5_UI_SUBPAGE_ROWS) + 1u;
        if (page_from_scroll > total_pages) page_from_scroll = total_pages;
        int32_t nav_w = ui_draw_s5_page_tabs(surf_h, vp_w - 14, 20, page_from_scroll, total_pages, target_sel, C_S5_BLUE);
        title_max_w = (vp_w - 14 - nav_w - 16) - 27;
    }
    ui_draw_text_fit(surf_h, S5_UI_COL_ACCENT_BLUE, S5_UI_STYLE_S5_TITLE, 27, 24, title_max_w, 0, title);

    /* 3. Full-Width 6-Row Zebra List (x=10..949, y0=88, rh=77; no right scrollbar — top-right [1] [2] tabs handle paging) */
    int32_t rx  = 10;
    int32_t rw  = vp_w - 20;
    int32_t ry0 = 88;
    int32_t rh = ui_s5_subpage_row_height(vp_h);

    uint32_t rows_to_draw = (total_rows > row_scroll) ? (total_rows - row_scroll) : 0u;
    if (rows_to_draw > S5_UI_SUBPAGE_ROWS) rows_to_draw = S5_UI_SUBPAGE_ROWS;

    /* Even populated rows (0,2,4) = #111111 zebra; empty rows stay pure black (matches real 14_power_save_mode.png!) */
    for (uint32_t r = 0u; r < rows_to_draw; ++r) {
        if ((r & 1u) == 0u && (row_scroll + r) != active_row)
            ui_fill_solid_rect(surf_h, rx, ry0 + (int32_t)r * rh, rw, rh, C_S5_ZEBRA);
    }

    g_ui_diag.rx = rx;
    g_ui_diag.rw = rw;
    g_ui_diag.row_count = (rows_to_draw > S5_UI_DIAG_MAX_ROWS) ? (uint8_t)S5_UI_DIAG_MAX_ROWS : (uint8_t)rows_to_draw;

    if (rows_to_draw == 0u) {
        const char *empty_msg = "No items";
        ui_draw_text_centered(surf_h, S5_UI_COL_MUTED, S5_UI_STYLE_MAIN, rx, vp_h / 2 - 20, rw, empty_msg);
    }

    /* Right value column aligned identically with the right-side option drawer (x=vp_w-331..vp_w-11) */
    int32_t val_col_x = vp_w - 331; /* 629 on 960px LCD */
    int32_t val_col_w = (rx + rw) - val_col_x;
    if (val_col_w < 180) {
        val_col_w = 180;
        val_col_x = (rx + rw) - val_col_w;
    }
    int32_t lbl_x = rx + 40; /* 50 on 960px LCD */

    for (uint32_t r = 0u; r < rows_to_draw; ++r) {
        uint32_t idx = row_scroll + r;
        int32_t ry = ry0 + (int32_t)r * rh;
        uint32_t kind = zone == S5_UI_FOCUS_L1 ? S5_UI_TOUCH_L1
                        : zone == S5_UI_FOCUS_L2 ? S5_UI_TOUCH_L2 : S5_UI_TOUCH_ITEM;
        uint32_t target = kind == S5_UI_TOUCH_ITEM ? (uint32_t)s_render_vis_ids[idx] : idx;
        ui_touch_region(rx, ry, rw, rh, kind, target);
        int sel = (idx == active_row);
        int disabled = 0;
        const char *lbl = "";
        char vbuf[S5_UI_VAL_TEXT_MAX];
        vbuf[0] = '\0';

        if (zone == S5_UI_FOCUS_L1) {
            S5UiHandle l1_id = s_render_rail.l1_ids[idx];
            lbl = s5_ui_get_page_title(l1_id);
            /* Show leading toggle/enum status on root row when module's first item is a status control */
            S5UiHandle first_item = S5_UI_INVALID_HANDLE;
            if (s5_ui_collect_visible_items(l1_id, &first_item, 1u) == 1u) {
                const S5UiItemSpec *fsp = s5_ui_get_item_spec(first_item);
                if (fsp && (fsp->kind == S5_UI_TOGGLE || fsp->kind == S5_UI_ENUM)) {
                    int is_act = 0;
                    s5_ui_format_item_value(first_item, vbuf, sizeof(vbuf), &is_act);
                }
            }
        } else if (zone == S5_UI_FOCUS_L2) {
            lbl = s5_ui_get_page_title(s_render_rail.l2_ids[idx]);
        } else {
            S5UiHandle item_id = s_render_vis_ids[idx];
            const S5UiItemSpec *sp = s5_ui_get_item_spec(item_id);
            if (!sp) continue;
            lbl = sp->label;
            disabled = ((sp->flags & S5_UI_FLAG_DISABLED) != 0u);
            if (sp->kind != S5_UI_SUBPAGE && sp->kind != S5_UI_ACTION) {
                int is_act = 0;
                s5_ui_format_item_value(item_id, vbuf, sizeof(vbuf), &is_act);
            } else if (sp->kind == S5_UI_ACTION && sp->format_val) {
                int is_act = 0;
                s5_ui_format_item_value(item_id, vbuf, sizeof(vbuf), &is_act);
            }
        }

        if (sel) {
            ui_fill_solid_rect(surf_h, rx, ry, rw, rh, C_S5_AMBER);
        }

        uint32_t tcol = sel ? S5_UI_COL_DARK : (disabled ? S5_UI_COL_DISABLED : S5_UI_COL_WHITE);
        int32_t text_y = ry + (rh - (int32_t)S5_FDL_SIZE_S5_MAIN) / 2 + 1;

        if (vbuf[0] == '\0') {
            int32_t full_w = (rx + rw - 24) - lbl_x;
            ui_draw_text_fit(surf_h, tcol, S5_UI_STYLE_MAIN, lbl_x, text_y, full_w, 0, lbl);
            if (!g_ui_diag.captured && r < S5_UI_DIAG_MAX_ROWS) {
                g_ui_diag.rows[r].lw = s5_ui_gfx_measure_text(S5_UI_STYLE_MAIN, lbl);
                g_ui_diag.rows[r].vw = 0;
                g_ui_diag.rows[r].lbl_w = full_w;
                g_ui_diag.rows[r].val_w = 0;
                g_ui_diag.rows[r].val_rx = rx + rw - 24;
            }
        } else {
            int32_t lbl_max_w = (val_col_x - 16) - lbl_x;
            if (lbl_max_w < 120) lbl_max_w = 120;
            ui_draw_text_fit(surf_h, tcol, S5_UI_STYLE_MAIN, lbl_x, text_y, lbl_max_w, 0, lbl);
            ui_draw_text_adaptive_box(surf_h, tcol, S5_UI_STYLE_S5_VAL, val_col_x + 8, ry, val_col_w - 16, rh, 1, vbuf);
            if (!g_ui_diag.captured && r < S5_UI_DIAG_MAX_ROWS) {
                g_ui_diag.rows[r].lw = s5_ui_gfx_measure_text(S5_UI_STYLE_MAIN, lbl);
                g_ui_diag.rows[r].vw = s5_ui_gfx_measure_text(S5_UI_STYLE_S5_VAL, vbuf);
                g_ui_diag.rows[r].lbl_w = lbl_max_w;
                g_ui_diag.rows[r].val_w = val_col_w - 16;
                g_ui_diag.rows[r].val_rx = val_col_x + val_col_w - 8;
            }
        }
    }

    /* 4. Authentic Bottom-Left U-Turn Return Icon (zero extra bottom-bar or scrollbar clutter!) */
    ui_draw_s5_return_icon(surf_h, vp_h, C_S5_WHITE_FG);
    ui_touch_region(10, vp_h - 75, 86, 75, S5_UI_TOUCH_BACK, 0u);

    /* 6. Right-Side Option Drawer overlay (if open) */
    const S5UiDrawerView *drw = s5_ui_get_active_drawer();
    if (drw) {
        ui_render_drawer(vp_w, vp_h, surf_h, drw, 1);
    }

    /* 7. Official S5D Centered Info Popup with Dark Scrim (on top of drawer/page) */
    const char *toast = s5_ui_get_active_toast();
    if (toast) {
        ui_render_s5_info_toast(vp_w, vp_h, surf_h, toast);
    }
}

/* ========================= AUTHENTIC S5 3-ZONE COLOR-CODED MAIN MENU (THEME 1) =========================
 * Pixel-calibrated to real DC-S5D V2.90 captures (`07_l1_photo.png` .. `20_setup_list_focus.png`):
 *   - 4-color L1 categories (Photo/Video Red, Custom/Setup Blue, MyMenu Purple, Playback Green)
 *   - Focus=L1  : L1 cutout=#FFB316, active L2=#FFB316 bare, L-frame=#3C3C3C, title=#DCDCDC
 *   - Focus=L2  : L1 cutout=dark cat, active L2=solid #FFB316 square + black inverted icon, L-frame=#FFB316, title=#FFB316
 *   - Focus=LIST: L1 cutout=dark cat, active L2=bright cat, L-frame=dark cat, title=#DCDCDC, ZERO '>' chevrons!
 */
static void ui_draw_touch_back(int32_t surf_h) {
    ui_fill_solid_rect(surf_h, 8, 8, 44, 48, C_S5_DLG_BTN_BG);
    ui_draw_text_centered(surf_h, S5_UI_COL_WHITE, S5_UI_STYLE_MAIN, 8, 14, 44, "<");
    ui_touch_region(8, 8, 44, 48, S5_UI_TOUCH_BACK, 0u);
}

/* ========================= MAIN CONTROL PANEL RENDERER (3-THEME DISPATCH) ========================= */

static void ui_render_panel(int32_t vp_w, int32_t vp_h, int32_t surf_w, int32_t surf_h) {
    uint32_t cursor = 0u, scroll_top = 0u, depth = 1u;
    S5UiHandle nav_stack[S5_UI_NAV_DEPTH];
    s5_ui_get_rail_view(&s_render_rail);
    s5_ui_get_nav_view(&cursor, &scroll_top, nav_stack, &depth);
    S5UiHandle cur_page = nav_stack[depth - 1u];

    uint32_t total_items = s5_ui_collect_visible_items(cur_page, s_render_vis_ids, S5_UI_MAX_ITEMS);

    uint8_t theme = s5_ui_get_theme();
    if (theme == S5_UI_THEME_S5_SUBPAGE) {
        ui_render_panel_s5_subpage(vp_w, vp_h, surf_w, surf_h, cursor, scroll_top, cur_page, depth, total_items);
        return;
    }

    /* 1. Fixed Full-Screen Pure Black Backdrop via hardware vgClear()
     *    (ignores mask, blend & matrices — 100.0% opaque coverage on every frame!) */
    s5_fw_vg_setfv(VG_CLEAR_COLOR, 4, C_BLACK);
    s5_fw_vg_clear(0, 0, surf_w, surf_h);

    /* 2. Top Header Bar (y=0..64) — Fixed "Luminol" Title and Page Counter */
    int32_t hdr_h = 64;
    ui_fill_solid_rect(surf_h, 0, hdr_h, vp_w, 1, C_DIVIDER_HI);
    ui_draw_touch_back(surf_h);
    ui_fill_solid_rect(surf_h, 64, 17, 5, 30, C_HIGHLIGHT);
    ui_draw_text_col(surf_h, S5_UI_COL_WHITE, 0u, 80, 15, "Luminol");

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
        ui_touch_region(0, ty, l1_w, rail_h, S5_UI_TOUCH_L1, idx);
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
            ui_touch_region(l2_x, ty, l2_w, rail_h, S5_UI_TOUCH_L2, idx);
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
        const char *empty_msg = "No items";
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
        ui_touch_region(rx, ry, rw, rh, S5_UI_TOUCH_ITEM, (uint32_t)item_id);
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
    s_paints_dirty     = 0u;
    s_path_mat_dirty   = 0u;
    s_fill_col_valid   = 0u;
    s_stroke_col_valid = 0u;
    paints_swapped = 1;
    if (ui_check_vg_err(S5_UI_VG_STAGE_SAVE, cur_ctx, surf) != 0u) {
        /* Handle rejected (e.g. context was recycled outside our hook) -> force reinit next frame! */
        ui_reset_gpu_handles();
        goto out_restore;
    }

    /* 3. Render Control Panel or active HUDs, then float DISP. Help / Modal Dialog on top! */
    s_touch_region_count = 0u;
    s_touch_frame = s5_ui_get_touch_epoch();
    /* Rear LCD is strictly 960x640 (disp_idx == 0); EVF is 1024x768 & HDMI is 1280x720/1920x1080.
     * Disable rear-LCD touch hit-testing whenever the active viewport is not 960x640 Rear LCD! */
    s_touch_view_w = ((g_ui_diag.pb1_mode_idx >> 8) == 0u && vp_w == 960 && vp_h == 640)
        ? (uint32_t)vp_w : 0u;
    s_touch_view_h = (uint32_t)vp_h;
    if (g_ui_state.visible)
        ui_render_panel(vp_w, vp_h, surf_w, surf_h);
    else if (s5_ui_has_active_huds())
        s5_ui_render_active_huds(vp_w, vp_h);

    const S5UiHelpView *help = s5_ui_get_active_help();
    if (help)
        ui_render_help(vp_w, vp_h, surf_h, help);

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
