#ifndef S5_COMMON_MEM_H
#define S5_COMMON_MEM_H

/* Header-only freestanding memory primitives for Luminol Core & .s5p plugins.
 * Zero libc symbols, -mno-unaligned-access safe, --gc-sections friendly. */

#include <stdint.h>

static inline void *s5_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; ++i)
        d[i] = s[i];
    return dst;
}

static inline void *s5_memset(void *dst, uint8_t val, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i)
        d[i] = val;
    return dst;
}

static inline void s5_memzero(void *dst, uint32_t n) {
    (void)s5_memset(dst, 0u, n);
}

static inline int s5_memcmp(const void *a, const void *b, uint32_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (uint32_t i = 0u; i < n; ++i) {
        if (pa[i] != pb[i])
            return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

#endif /* S5_COMMON_MEM_H */
