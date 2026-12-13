#ifndef S5_UI_TOUCH_H
#define S5_UI_TOUCH_H

#include <stdint.h>

/* Internal to Stage 2. No change to the public S5P3 service table. */
int s5_ui_touch_ready(void);
typedef void (*S5UiTouchFn)(const uint16_t *packet);
void s5_ui_route_touch(const uint16_t *packet, S5UiTouchFn release, S5UiTouchFn forward);

#endif
