#ifndef S5_UI_LAYOUT_H
#define S5_UI_LAYOUT_H

#include <stdint.h>

/* Shared by drawing and hit-testing, in visible viewport coordinates. */
#define UI_REAR_WIDTH     960
#define UI_REAR_HEIGHT    640
#define UI_L1_WIDTH       164
#define UI_L2_X           (UI_L1_WIDTH + 1)
#define UI_L2_WIDTH       163
#define UI_ROW_TOP        72
#define UI_ROW_HEIGHT     70
#define UI_ROW_STEP       78
#define UI_CONTENT_MARGIN 36
#define UI_SCROLL_TOP     74

enum {
    UI_TOUCH_FRAME_SKIPPED,
    UI_TOUCH_FRAME_INVALID,
    UI_TOUCH_FRAME_LCD,
};

static inline int32_t ui_content_left(int has_l2) {
    return has_l2 ? UI_L2_X + UI_L2_WIDTH + 14 : UI_L1_WIDTH + 16;
}

static inline int32_t ui_scroll_height(int32_t height) {
    return height >= 214 ? height - 94 : 120;
}

typedef struct {
    int32_t x, y, w, h;
} UiLayoutRect;

static inline UiLayoutRect ui_dialog_bounds(int32_t width, int32_t height) {
    int32_t w = (width >= 680) ? 640 : (width - 48);
    return (UiLayoutRect){ (width - w) / 2, (height - 286) / 2, w, 286 };
}

static inline UiLayoutRect ui_dialog_button(UiLayoutRect card, uint32_t count, uint32_t index) {
    const int32_t w = 200;
    const int32_t gap = 28;
    int32_t row_w = (count == 2u) ? 2 * w + gap : w;
    return (UiLayoutRect){ card.x + (card.w - row_w) / 2 + (int32_t)index * (w + gap),
                           card.y + card.h - 68, w, 48 };
}

#endif
