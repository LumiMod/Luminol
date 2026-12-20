#ifndef S5_COMMON_STR_H
#define S5_COMMON_STR_H

/* Header-only freestanding string & integer-formatting helpers for Luminol Core & .s5p plugins.
 * Zero libc symbols, zero .rodata LUT relocations, --gc-sections friendly. */

#include <stdint.h>

static inline uint32_t s5_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static inline int s5_strcmp(const char *a, const char *b) {
    while (*a && (*a == *b)) {
        a++;
        b++;
    }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

static inline int s5_streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'a' && *a <= 'z') ? (char)(*a - 32) : *a;
        char cb = (*b >= 'a' && *b <= 'z') ? (char)(*b - 32) : *b;
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static inline uint32_t s5_strcpy_lim(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0u;
    if (!dst || cap == 0u) return 0u;
    if (src) {
        while (src[i] && i < cap - 1u) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
    return i;
}

static inline void s5_str_append_ch(char *dst, uint32_t *pos, uint32_t cap, char c) {
    if (!dst || !pos || cap == 0u) return;
    if (*pos < cap - 1u)
        dst[(*pos)++] = c;
    if (*pos < cap)
        dst[*pos] = '\0';
}

static inline void s5_str_append(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    if (!dst || !pos || cap == 0u) return;
    if (s) {
        while (*s && *pos < cap - 1u)
            dst[(*pos)++] = *s++;
    }
    if (*pos < cap)
        dst[*pos] = '\0';
}

static inline void s5_str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (!dst || !pos || cap == 0u) return;
    if (v == 0u) {
        s5_str_append_ch(dst, pos, cap, '0');
        return;
    }
    while (v > 0u && n < (uint32_t)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos < cap - 1u)
        dst[(*pos)++] = tmp[--n];
    if (*pos < cap)
        dst[*pos] = '\0';
}

static inline void s5_str_append_i32(char *dst, uint32_t *pos, uint32_t cap, int32_t v) {
    uint32_t mag;
    if (v < 0) {
        s5_str_append_ch(dst, pos, cap, '-');
        mag = (uint32_t)(-(v + 1)) + 1u;
    } else {
        mag = (uint32_t)v;
    }
    s5_str_append_u32(dst, pos, cap, mag);
}

static inline void s5_str_append_hex(char *dst, uint32_t *pos, uint32_t cap,
                                     uint32_t v, uint32_t digits) {
    if (!dst || !pos || cap == 0u || digits == 0u) return;
    if (digits > 8u) digits = 8u;
    for (int sh = (int)((digits - 1u) * 4u); sh >= 0 && *pos < cap - 1u; sh -= 4) {
        uint32_t nib = (v >> (uint32_t)sh) & 0xFu;
        dst[(*pos)++] = (char)((nib < 10u) ? ('0' + nib) : ('A' + (nib - 10u)));
    }
    if (*pos < cap)
        dst[*pos] = '\0';
}

static inline void s5_str_append_hex16(char *dst, uint32_t *pos, uint32_t cap, uint16_t v) {
    s5_str_append_hex(dst, pos, cap, (uint32_t)v, 4u);
}

static inline void s5_str_append_hex32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    s5_str_append_hex(dst, pos, cap, v, 8u);
}

#endif /* S5_COMMON_STR_H */
