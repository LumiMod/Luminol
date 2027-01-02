/* Inclusive positions in one immutable, sorted file list. Never page-relative. */
#ifndef RANGE_SELECTION_H
#define RANGE_SELECTION_H

#define RANGE_LIMIT 100u

typedef struct {
    uint32_t first;
    uint32_t requested;
    uint32_t count;
    int32_t step;
} Range;

static inline Range range_between(uint32_t first, uint32_t last) {
    uint32_t distance = first <= last ? last - first : first - last;
    Range r = {first, distance + 1u, distance < RANGE_LIMIT ? distance + 1u : RANGE_LIMIT,
               first <= last ? 1 : -1};
    return r;
}

static inline uint32_t range_at(Range r, uint32_t offset) {
    return r.step > 0 ? r.first + offset : r.first - offset;
}

static inline int range_contains(Range r, uint32_t index) {
    /* Unsigned subtraction also rejects positions on the other side of first. */
    return (r.step > 0 ? index - r.first : r.first - index) < r.count;
}

#endif
