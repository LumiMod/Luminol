#ifndef S5_GL_LOOKUP_H
#define S5_GL_LOOKUP_H

/* ============================================================================
 * DC-S5 (MC801 V2.90) Native EGL 1.4 / OpenGL ES 1.1 / OpenVG 1.1 DMP Symbol Table
 *
 * Verified directly in 03_program.bin @ 0x070D58E4..0x070D7A3C (125 entries of
 * `{const char *name, uint32_t thumb_fn}` covering egl*, gl*OES, and vg*DMP).
 * Header-only, zero Core .bss/.text cost, freestanding.
 * ============================================================================ */

#include <stdint.h>

#define S5_FW_GL_SYMTAB_START 0x070D58E4u
#define S5_FW_GL_SYMTAB_END   0x070D7A3Cu
#define S5_FW_PROG_VA_LO      0x06280000u
#define S5_FW_PROG_VA_HI      0x07267000u

typedef struct {
    uint32_t name_va;
    uint32_t fn_va;
} S5FwGlSymEntry;

static inline int s5_gl_streq_n(const char *a, uint32_t max_a, const char *b) {
    if (!a || !b) return 0;
    uint32_t i = 0u;
    while (i < max_a && a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) return 0;
        ++i;
    }
    return (i < max_a && a[i] == '\0' && b[i] == '\0');
}

/* Pure image-relative lookup helper (also host-unit-testable under ASan/UBSan).
 * Returns Thumb function VA (bit 0 set) or 0 if not found. */
static inline uintptr_t s5_gl_lookup_in_image(
    const S5FwGlSymEntry *cur, const S5FwGlSymEntry *end,
    const uint8_t *prog_img, uint32_t prog_va_lo, uint32_t prog_size,
    const char *name) {
    if (!cur || !end || !prog_img || !name || !name[0]) return 0u;
    uint32_t prog_va_hi = prog_va_lo + prog_size;
    for (; cur < end; ++cur) {
        uint32_t nva = cur->name_va;
        uint32_t fva = cur->fn_va;
        if (nva < prog_va_lo || nva >= prog_va_hi)
            continue;
        if (fva < prog_va_lo || fva >= prog_va_hi)
            continue;
        uint32_t off = nva - prog_va_lo;
        const char *sym = (const char *)(prog_img + off);
        if (s5_gl_streq_n(sym, prog_size - off, name))
            return (uintptr_t)(fva | 1u);
    }
    return 0u;
}

/* Resolve any native egl* / gl* / vg*DMP symbol by exact ASCII name.
 * Returns Thumb function pointer (bit 0 set) or 0 if not found. */
static inline uintptr_t s5_fw_gl_lookup(const char *name) {
    return s5_gl_lookup_in_image(
        (const S5FwGlSymEntry *)(uintptr_t)S5_FW_GL_SYMTAB_START,
        (const S5FwGlSymEntry *)(uintptr_t)S5_FW_GL_SYMTAB_END,
        (const uint8_t *)(uintptr_t)S5_FW_PROG_VA_LO,
        S5_FW_PROG_VA_LO,
        S5_FW_PROG_VA_HI - S5_FW_PROG_VA_LO,
        name);
}

#endif /* S5_GL_LOOKUP_H */
