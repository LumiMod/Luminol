#ifndef NROFF_CORE_H
#define NROFF_CORE_H

/* ============================================================================
 * S5 V2.90 video NR/sharpening patch core (shared, header-only)
 *
 * This file is the single source of truth for the 6 sites / 12 halfwords.
 * It is included by v_patch.s5p for the optional 0% video NR/sharpening
 * switch, without copying the table or the cache-maintenance code.
 * It contains no UI, no lifecycle and no SD access.
 *
 * Source: S5 Unlocker (MIT) PB2.tables.CINEMA_U16, verified against the
 * official MC801 V2.90 03_program.bin. Do not apply to S5M2 or other firmware.
 * S5 Unlocker: Copyright (c) 2026 Riley Deacon (rileydeacon.com).
 * Full MIT notice: THIRD_PARTY_NOTICES.md at the repository root.
 * ========================================================================== */
#include <stdint.h>

#define NROF_CORE_SITE_MAX       3u
#define NROF_CORE_MODEL_VA       0x0647F5DCu /* "MC801\0" in 03_program.bin */

#define NROF_CORE_RC_OK          0u
#define NROF_CORE_RC_MODEL_BAD   10u
#define NROF_CORE_RC_ANCHOR_BAD  11u
#define NROF_CORE_RC_WRITE_FAIL  12u

typedef struct {
    uint32_t va;
    uint16_t stock[NROF_CORE_SITE_MAX];
    uint16_t patch[NROF_CORE_SITE_MAX];
    uint8_t  count;
} NrofCoreSite;

/* 12 halfwords total. S5 V2.90 only. */
static const NrofCoreSite g_nrof_core_sites[] = {
    { 0x06514FBCu, { 0xD006u },                   { 0xE006u },                   1u },
    { 0x0652DA84u, { 0x201Du },                   { 0x200Bu },                   1u },
    { 0x067CD284u, { 0x201Eu },                   { 0x200Bu },                   1u },
    { 0x065256B4u, { 0x4879u, 0xF24Du, 0x433Cu }, { 0x2301u, 0xE7F9u, 0xBF00u }, 3u },
    { 0x067C936Au, { 0x488Bu, 0xF64Du, 0x734Eu }, { 0x2001u, 0xE0B5u, 0xBF00u }, 3u },
    { 0x06524AA8u, { 0x4891u, 0xF64Eu, 0x61F4u }, { 0x2001u, 0xE006u, 0xBF00u }, 3u },
};
#define NROF_CORE_SITE_COUNT (sizeof(g_nrof_core_sites) / sizeof(g_nrof_core_sites[0]))

typedef struct {
    /* Required for safe code-page writes; filled from S5CoreApi by v_patch.s5p. */
    void     (*dcache_clean_inv)(uint32_t addr, uint32_t bytes);
    void     (*icache_sync_smp)(uint32_t addr, uint32_t bytes);
    uint32_t bad_site;
    uint32_t rc;
} NrofCoreCtx;

#ifdef S5_HOST_TEST
extern uint16_t nrof_host_rd16(uint32_t va);
extern void     nrof_host_wr16(uint32_t va, uint16_t val);

static inline uint16_t nrof_core_rd16(uint32_t va) {
    return nrof_host_rd16(va & 0x7FFFFFFFu);
}

static inline void nrof_core_barrier(void) {
    __asm__ volatile("" ::: "memory");
}

static inline void nrof_core_write_u16(const NrofCoreCtx *c, uint32_t va, uint16_t val) {
    uint32_t lo = va & 0x7FFFFFFFu;
    uint32_t hi = va | 0x80000000u;

    nrof_host_wr16(lo, val);
    if (c && c->dcache_clean_inv)
        c->dcache_clean_inv(lo, 2u);
    nrof_host_wr16(hi, val);
    if (c && c->icache_sync_smp)
        c->icache_sync_smp(lo, 2u);
}
#else
static inline uint16_t nrof_core_rd16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)(va & 0x7FFFFFFFu);
}

static inline void nrof_core_barrier(void) {
    __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
}

/* Same dual-alias pattern as flash.c: cached low alias, uncached high alias,
 * D-cache clean/invalidate, then SMP I-cache sync. */
static inline void nrof_core_write_u16(const NrofCoreCtx *c, uint32_t va, uint16_t val) {
    uint32_t lo = va & 0x7FFFFFFFu;
    uint32_t hi = va | 0x80000000u;

    *(volatile uint16_t *)(uintptr_t)lo = val;
    if (c && c->dcache_clean_inv)
        c->dcache_clean_inv(lo, 2u);
    *(volatile uint16_t *)(uintptr_t)hi = val;
    if (c && c->icache_sync_smp)
        c->icache_sync_smp(lo, 2u);
}
#endif

/* "MC801" is only the family gate; the 12 target halfwords are the V2.90
 * version fingerprint. A different MC801 build fails closed in
 * nrof_core_check() before any write. */
static inline int nrof_core_model_ok(void) {
    return (nrof_core_rd16(NROF_CORE_MODEL_VA + 0u) == 0x434Du && /* 'M' 'C' */
            nrof_core_rd16(NROF_CORE_MODEL_VA + 2u) == 0x3038u && /* '8' '0' */
            nrof_core_rd16(NROF_CORE_MODEL_VA + 4u) == 0x0031u) ? 1 : 0;
}

static inline int nrof_core_value_known(const NrofCoreSite *s, uint32_t i, uint16_t v) {
    return (v == s->stock[i] || v == s->patch[i]) ? 1 : 0;
}

/* Every halfword must be exactly stock or exactly our patch. This accepts an
 * interrupted apply/restore and rejects a different firmware / another patch. */
static inline int nrof_core_check(NrofCoreCtx *c) {
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        const NrofCoreSite *s = &g_nrof_core_sites[i];
        for (uint32_t j = 0u; j < (uint32_t)s->count; ++j) {
            if (!nrof_core_value_known(s, j, nrof_core_rd16(s->va + j * 2u))) {
                if (c) {
                    c->bad_site = i;
                    c->rc = NROF_CORE_RC_ANCHOR_BAD;
                }
                return 0;
            }
        }
    }
    return 1;
}

static inline int nrof_core_site_is(const NrofCoreSite *s, int patched) {
    for (uint32_t j = 0u; j < (uint32_t)s->count; ++j) {
        uint16_t want = patched ? s->patch[j] : s->stock[j];
        if (nrof_core_rd16(s->va + j * 2u) != want)
            return 0;
    }
    return 1;
}

static inline int nrof_core_all_are(int patched) {
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        if (!nrof_core_site_is(&g_nrof_core_sites[i], patched))
            return 0;
    }
    return 1;
}

static inline int nrof_core_any_patched(void) {
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        const NrofCoreSite *s = &g_nrof_core_sites[i];
        for (uint32_t j = 0u; j < (uint32_t)s->count; ++j) {
            if (nrof_core_rd16(s->va + j * 2u) == s->patch[j])
                return 1;
        }
    }
    return 0;
}

static inline void nrof_core_write_if_needed(const NrofCoreCtx *c, uint32_t va, uint16_t val) {
    if (nrof_core_rd16(va) != val)
        nrof_core_write_u16(c, va, val);
}

/* 3-halfword sites are "ldr + 32-bit movw" -> "movs + 16-bit b + nop".
 * Apply order middle -> last -> first; restore order last -> first -> middle.
 * The order makes the 16-bit branch appear before the 32-bit movw is fully
 * replaced, so every intermediate stream branches over the half-written
 * literal instead of executing it. The branch target is the final target; the
 * only transient difference is that the preceding movs may not have run yet.
 * Apply/restore therefore only run when the video pipeline is not executing
 * these functions: apply at on_config_ready() before video is live, restore
 * after the recording / Live-View gates in on_deinit(). 1-halfword sites are
 * trivially atomic. */
static inline int nrof_core_write_site(NrofCoreCtx *c, const NrofCoreSite *s, int patched) {
    if (s->count == 3u) {
        if (patched) {
            nrof_core_write_if_needed(c, s->va + 2u, s->patch[1]);
            nrof_core_write_if_needed(c, s->va + 4u, s->patch[2]);
            nrof_core_write_if_needed(c, s->va + 0u, s->patch[0]);
        } else {
            nrof_core_write_if_needed(c, s->va + 4u, s->stock[2]);
            nrof_core_write_if_needed(c, s->va + 0u, s->stock[0]);
            nrof_core_write_if_needed(c, s->va + 2u, s->stock[1]);
        }
    } else {
        nrof_core_write_if_needed(c, s->va, patched ? s->patch[0] : s->stock[0]);
    }
    nrof_core_barrier();
    return nrof_core_site_is(s, patched);
}

static inline int nrof_core_apply(NrofCoreCtx *c) {
    if (!c || !c->dcache_clean_inv || !c->icache_sync_smp) {
        if (c) {
            c->bad_site = 0xFFFFFFFFu;
            c->rc = NROF_CORE_RC_WRITE_FAIL;
        }
        return 0;
    }
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        if (!nrof_core_write_site(c, &g_nrof_core_sites[i], 1)) {
            c->bad_site = i;
            c->rc = NROF_CORE_RC_WRITE_FAIL;
            return 0;
        }
    }
    return 1;
}

static inline int nrof_core_restore(NrofCoreCtx *c) {
    if (!c || !c->dcache_clean_inv || !c->icache_sync_smp) {
        if (c) {
            c->bad_site = 0xFFFFFFFFu;
            c->rc = NROF_CORE_RC_WRITE_FAIL;
        }
        return 0;
    }
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        if (!nrof_core_write_site(c, &g_nrof_core_sites[i], 0)) {
            c->bad_site = i;
            c->rc = NROF_CORE_RC_WRITE_FAIL;
            return 0;
        }
    }
    return 1;
}

#endif /* NROFF_CORE_H */
