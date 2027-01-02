/* Gate 2: exercise the same integer pose filter and stroke mapping used on the camera. */
#include <stdint.h>
#include "../plugins/lumisens_inc/pose.h"

#define CHECK(condition)                                                                                   \
    do {                                                                                                   \
        if (!(condition)) return __LINE__;                                                                 \
    } while (0)

static int draws, bad_rect;
static LsRect first;

static void ls_fill(int x, int y, int w, int h, int radius, uint32_t rgba) {
    (void)radius;
    (void)rgba;
    if (!draws++) first = (LsRect){x, y, w, h};
    if (x < first.x || y < first.y || w <= 0 || h <= 0 || x + w > first.x + first.w ||
        y + h > first.y + first.h || x + w > 960 || y + h > 640)
        bad_rect = 1;
}
#include "../plugins/lumisens_inc/exposure.h"

int main(void) {
    CHECK(ls_classify(0, 0, 256) == LS_NORMAL);
    CHECK(ls_classify(0, 0, -256) == LS_INVERTED);
    CHECK(ls_classify(256, 0, 0) == LS_DOWN);
    CHECK(ls_classify(-256, 0, 0) == LS_UP);
    CHECK(ls_classify(0, 256, 0) == LS_UNKNOWN);
    CHECK(ls_classify(180, 0, 180) == LS_UNKNOWN);
    CHECK(ls_classify(0, 0, 0) == LS_UNKNOWN);
    CHECK(ls_classify(32767, 0, 0) == LS_UNKNOWN);

    LsPose s = {0};
    CHECK(ls_update(&s, UINT32_MAX - 100u, -256, 0, 0) == LS_UNKNOWN);
    CHECK(ls_update(&s, 18, -256, 0, 0) == LS_UNKNOWN);
    CHECK(ls_update(&s, 19, -256, 0, 0) == LS_UP);
    CHECK(ls_update(&s, 120, 256, 0, 0) == LS_UP);
    CHECK(ls_update(&s, 700, 256, 0, 0) == LS_UP); // sample gap resets confirmation
    CHECK(ls_update(&s, 820, 256, 0, 0) == LS_DOWN);
    CHECK(ls_update(&s, 1669, 0, 256, 0) == LS_DOWN);
    CHECK(ls_update(&s, 1670, 0, 256, 0) == LS_UNKNOWN);
    LsRect outside = {639, 0, 2, 8};
    CHECK(!ls_map(LS_UP, 960, 640, &outside));
    CHECK(ls_step(128) == 2 && ls_step(-128) == -2);
    ls_exposure(LS_NORMAL, 960, 640, 0, 0, 0);
    CHECK(!draws);
    for (int p = LS_UP; p <= LS_INVERTED; ++p) {
        for (int k = -19; k <= 43; ++k) {
            draws = 0;
            int16_t q8 = (int16_t)(k * 256 / 3);
            ls_exposure(p, 960, 640, q8, q8, q8);
            CHECK(draws > 20 && !bad_rect);
            CHECK(first.x == (p == LS_UP ? 8 : p == LS_DOWN ? 908 : 270));
            CHECK(first.y == (p == LS_INVERTED ? 68 : 110));
            CHECK(first.w == (p == LS_INVERTED ? 420 : 44));
            CHECK(first.h == (p == LS_INVERTED ? 44 : 420));
        }
    }
    return 0;
}
