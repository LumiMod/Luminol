#ifndef S5_UI_HIT_H
#define S5_UI_HIT_H

#include "s5_ui_abi.h"
#include "s5_key_abi.h"

#define S5_UI_FOURCC_SYS        0x53595335u /* "5SYS" */
#define S5_UI_BINDING_FIRST_ID  0xF201u

/* Private UI geometry shared by the OpenVG renderer and the input task.
 * All positions are in visible, top-left-origin pixels, not EGL tile space. */
#define S5_UI_HDR_H            80
#define S5_UI_BACK_W           64
#define S5_UI_L1_W             252
#define S5_UI_L2_W             230
#define S5_UI_LIST_PAD         12
#define S5_UI_ROW_H            70
#define S5_UI_ROW_STEP         S5_UI_ROW_H
#define S5_UI_ROW_BAR_INSET    10
#define S5_UI_ROW_BAR_W        4
#define S5_UI_ROW_TEXT_PAD     (S5_UI_ROW_BAR_INSET * 2 + S5_UI_ROW_BAR_W)
#define S5_UI_SB_W             S5_UI_ROW_BAR_W
#define S5_UI_L1_COLLAPSED_PAD 18
#define S5_UI_L1_COLLAPSED_W   (S5_UI_L1_COLLAPSED_PAD * 2 + S5_UI_ROW_BAR_W)
#define S5_UI_STEP_W           64
#define S5_UI_DIALOG_H         344
#define S5_UI_BTN_W            236
#define S5_UI_BTN_H            58
#define S5_UI_BTN_GAP          32
#define S5_UI_BTN_BOTTOM       24

enum {
    S5_UI_HIT_NONE = 0,
    S5_UI_HIT_BACK,
    S5_UI_HIT_L1,
    S5_UI_HIT_L2,
    S5_UI_HIT_ROW,
    S5_UI_HIT_DEC,
    S5_UI_HIT_INC,
    S5_UI_HIT_DIALOG
};

static inline int32_t s5_ui_l1_width(int has_l2, uint8_t focus_zone) {
    return has_l2 && focus_zone == S5_UI_FOCUS_LIST ? S5_UI_L1_COLLAPSED_W : S5_UI_L1_W;
}

static inline int32_t s5_ui_btn_left(int32_t vp_w, uint32_t count, uint32_t index) {
    int32_t width = count == 2u ? 2 * S5_UI_BTN_W + S5_UI_BTN_GAP : S5_UI_BTN_W;
    return (vp_w - width) / 2 + (int32_t)index * (S5_UI_BTN_W + S5_UI_BTN_GAP);
}

static inline int32_t s5_ui_btn_top(int32_t vp_h) {
    return (vp_h - S5_UI_DIALOG_H) / 2 + S5_UI_DIALOG_H - S5_UI_BTN_BOTTOM - S5_UI_BTN_H;
}

static inline int s5_ui_hit_has_steps(const S5UiItemSpec *sp) {
    if (!sp || !sp->set_val || (sp->flags & S5_UI_FLAG_DISABLED)) return 0;
    return (sp->kind == S5_UI_ENUM && sp->enum_count > 1u) ||
           (sp->kind == S5_UI_INT && sp->int_min < sp->int_max);
}

/* Paired controls use chevrons for choices and -/+ for quantities.
 * Some existing plugins expose dynamic lists as INT indices. Match their
 * stable IDs so installed plugins work regardless of language or formatting. */
static inline int s5_ui_step_is_choice(const S5UiItemSpec *sp) {
    if (sp->kind != S5_UI_INT) return sp->kind == S5_UI_ENUM;
    switch (sp->plugin_fourcc) {
    case 0x3731544Cu: /* LT17: LUT name, timestamp format */
        return sp->item_id == 2u || sp->item_id == 10u;
    case 0x524B5053u: /* SPKR: recipe, cursor, character */
        return sp->item_id == 31u || sp->item_id == 42u || sp->item_id == 43u;
    case S5_UI_FOURCC_SYS:
        return sp->item_id >= S5_UI_BINDING_FIRST_ID &&
               sp->item_id < S5_UI_BINDING_FIRST_ID + S5_KEY_MAX_ACTIONS;
    default:
        return 0;
    }
}

/* Coordinates span 0..65535. The result is a visible slot, never an absolute
 * index or a plugin pointer. The manager validates the slot against its live
 * page and scroll offset. arrows_row = 0xff when no paired controls are drawn. */
static inline uint8_t s5_ui_hit_test(uint16_t x, uint16_t y, uint8_t has_l2, uint8_t focus_zone,
                                     uint8_t dlg_buttons, uint8_t arrows_row, uint8_t *row) {
    if (!row) return S5_UI_HIT_NONE;
    *row = 0u;
    int32_t w = g_ui_diag.used_w, h = g_ui_diag.used_h;
#ifdef S5_HOST_TEST
    /* Host mocks do not create an EGL surface. */
    if (w == 0 && h == 0) { w = 960; h = 640; }
#endif
    if (w < 320 || w > 1920 || h < 240 || h > 1200) return S5_UI_HIT_NONE;
    int32_t px = (int32_t)(((uint32_t)x * (uint32_t)w) >> 16);
    int32_t py = (int32_t)(((uint32_t)y * (uint32_t)h) >> 16);

    /* Scrim, button gap and dialog body are inert, including over Back. */
    if (dlg_buttons) {
        int32_t top = s5_ui_btn_top(h);
        if (dlg_buttons > 2u || py < top || py >= top + S5_UI_BTN_H) return S5_UI_HIT_NONE;
        for (uint8_t i = 0u; i < dlg_buttons; ++i) {
            int32_t bx = s5_ui_btn_left(w, dlg_buttons, i);
            if (px >= bx && px < bx + S5_UI_BTN_W) {
                *row = i;
                return S5_UI_HIT_DIALOG;
            }
        }
        return S5_UI_HIT_NONE;
    }

    if (py < S5_UI_HDR_H) return px < S5_UI_BACK_W ? S5_UI_HIT_BACK : S5_UI_HIT_NONE;
    int32_t ry = py - S5_UI_HDR_H - S5_UI_LIST_PAD;
    if (ry < 0) return S5_UI_HIT_NONE;
    uint32_t slot = (uint32_t)ry / S5_UI_ROW_STEP;
    int32_t l1_w = s5_ui_l1_width(has_l2, focus_zone);
    int32_t l2_x = l1_w + 1;
    int32_t div_x = has_l2 ? l2_x + S5_UI_L2_W : l1_w;
    if (px < div_x) {
        if (slot >= S5_UI_RAIL_ROWS_MAX || px == l1_w) return S5_UI_HIT_NONE;
        *row = (uint8_t)slot;
        return px < l1_w ? S5_UI_HIT_L1 : S5_UI_HIT_L2;
    }
    int32_t end = w - 2 * S5_UI_LIST_PAD - S5_UI_SB_W;
    if (slot >= S5_UI_ROWS_PER_PAGE || px < div_x + 1 + S5_UI_LIST_PAD || px >= end)
        return S5_UI_HIT_NONE;
    *row = (uint8_t)slot;
    if (focus_zone == S5_UI_FOCUS_LIST && slot == arrows_row && px >= end - 2 * S5_UI_STEP_W)
        return px < end - S5_UI_STEP_W ? S5_UI_HIT_DEC : S5_UI_HIT_INC;
    return S5_UI_HIT_ROW;
}

#endif
