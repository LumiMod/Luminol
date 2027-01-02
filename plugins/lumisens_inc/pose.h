#ifndef LUMISENS_POSE_H
#define LUMISENS_POSE_H
#include <stdint.h>

// Orientation as seen by the photographer looking at the rear LCD.
enum { LS_UNKNOWN, LS_NORMAL, LS_UP, LS_DOWN, LS_INVERTED };
typedef struct {
    uint32_t last, since, confirmed;
    int pose, candidate;
} LsPose;

// S5 MakerNote axes, nominal 256 units/g. Validate scale before using a live feed.
static inline int ls_classify(int x, int y, int z) {
    if (x < -330 || x > 330 || y < -330 || y > 330 || z < -330 || z > 330) return LS_UNKNOWN;
    int g2 = x * x + y * y + z * z;
    if (g2 < 190 * 190 || g2 > 330 * 330 || x * x + z * z < 150 * 150) return LS_UNKNOWN;
    int ax = x < 0 ? -x : x, az = z < 0 ? -z : z;
    if (4 * ax > 5 * az) return x < 0 ? LS_UP : LS_DOWN;
    if (4 * az > 5 * ax) return z < 0 ? LS_INVERTED : LS_NORMAL;
    return LS_UNKNOWN;
}

// Confirm for 120 ms. A gap >500 ms breaks a pending rotation. Expire ambiguous poses after 850 ms.
// Unsigned subtraction permits the millisecond clock to wrap.
static inline int ls_update(LsPose *s, uint32_t ms, int x, int y, int z) {
    int p = ls_classify(x, y, z);
    if (ms - s->last > 500u || p != s->candidate) {
        s->candidate = p;
        s->since = ms;
    }
    s->last = ms;
    if (ms - s->confirmed >= 850u) s->pose = LS_UNKNOWN;
    if (p && (p == s->pose || ms - s->since >= 120u)) {
        s->confirmed = ms;
        s->pose = p;
    }
    return s->pose;
}
typedef struct {
    int x, y, w, h;
} LsRect;
// Transform each HUD rectangle from upright logical space into LCD space.
static inline int ls_map(int p, int w, int h, LsRect *r) {
    int swap = p == LS_UP || p == LS_DOWN;
    int x = r->x, y = r->y, a = r->w, b = r->h;
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || a <= 0 || b <= 0 || x > (swap ? h : w) - a ||
        y > (swap ? w : h) - b)
        return 0;
    switch (p) {
    case LS_NORMAL:
        break;
    case LS_UP:
        *r = (LsRect){w - y - b, x, b, a};
        break;
    case LS_DOWN:
        *r = (LsRect){y, h - x - a, b, a};
        break;
    case LS_INVERTED:
        *r = (LsRect){w - x - a, h - y - b, a, b};
        break;
    default:
        return 0;
    }
    return 1;
}
#endif
