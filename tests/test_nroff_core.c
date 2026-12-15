/* Host-native unit tests for plugins/nroff_inc/nroff_core.h (Gate 2 & ASan/UBSan). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define S5_HOST_TEST 1
#include "nroff_inc/nroff_core.h"

/* Simulated memory table covering NROF_CORE_MODEL_VA (3 halfwords) + all 6 sites (12 halfwords). */
typedef struct {
    uint32_t va;
    uint16_t val;
    int      ro; /* If non-zero, writes are ignored (simulates write failure). */
} MockSlot;

#define MAX_SLOTS 20u
static MockSlot s_slots[MAX_SLOTS];
static uint32_t s_slot_cnt = 0u;

typedef enum {
    EV_WR_LO = 1,
    EV_WR_HI = 2,
    EV_DC    = 3,
    EV_IC    = 4,
} EvKind;

typedef struct {
    EvKind   kind;
    uint32_t addr;
    uint32_t arg;
} Ev;

#define MAX_EVS 256u
static Ev       s_evs[MAX_EVS];
static uint32_t s_ev_cnt = 0u;

static void log_ev(EvKind kind, uint32_t addr, uint32_t arg) {
    assert(s_ev_cnt < MAX_EVS);
    s_evs[s_ev_cnt].kind = kind;
    s_evs[s_ev_cnt].addr = addr;
    s_evs[s_ev_cnt].arg  = arg;
    s_ev_cnt++;
}

static MockSlot *find_slot(uint32_t va_lo) {
    for (uint32_t i = 0u; i < s_slot_cnt; ++i) {
        if (s_slots[i].va == va_lo)
            return &s_slots[i];
    }
    return NULL;
}

static void add_slot(uint32_t va, uint16_t val) {
    assert(s_slot_cnt < MAX_SLOTS);
    s_slots[s_slot_cnt].va  = va & 0x7FFFFFFFu;
    s_slots[s_slot_cnt].val = val;
    s_slots[s_slot_cnt].ro  = 0;
    s_slot_cnt++;
}

static void reset_stock_mem(void) {
    s_slot_cnt = 0u;
    s_ev_cnt   = 0u;
    add_slot(NROF_CORE_MODEL_VA + 0u, 0x434Du); /* 'M','C' */
    add_slot(NROF_CORE_MODEL_VA + 2u, 0x3038u); /* '8','0' */
    add_slot(NROF_CORE_MODEL_VA + 4u, 0x0031u); /* '1','\0' */
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        const NrofCoreSite *s = &g_nrof_core_sites[i];
        for (uint32_t j = 0u; j < (uint32_t)s->count; ++j)
            add_slot(s->va + j * 2u, s->stock[j]);
    }
}

uint16_t nrof_host_rd16(uint32_t va) {
    MockSlot *sl = find_slot(va & 0x7FFFFFFFu);
    assert(sl != NULL);
    return sl->val;
}

void nrof_host_wr16(uint32_t va, uint16_t val) {
    uint32_t lo = va & 0x7FFFFFFFu;
    MockSlot *sl = find_slot(lo);
    assert(sl != NULL);
    log_ev((va & 0x80000000u) ? EV_WR_HI : EV_WR_LO, va, val);
    if (!sl->ro)
        sl->val = val;
}

static void mock_dcache_clean_inv(uint32_t addr, uint32_t bytes) {
    log_ev(EV_DC, addr, bytes);
}

static void mock_icache_sync_smp(uint32_t addr, uint32_t bytes) {
    log_ev(EV_IC, addr, bytes);
}

static NrofCoreCtx make_ctx(void) {
    NrofCoreCtx c;
    c.dcache_clean_inv = mock_dcache_clean_inv;
    c.icache_sync_smp  = mock_icache_sync_smp;
    c.bad_site         = 0xFFFFFFFFu;
    c.rc               = NROF_CORE_RC_OK;
    return c;
}

static void assert_write_quad(uint32_t *idx, uint32_t va, uint16_t val) {
    uint32_t lo = va & 0x7FFFFFFFu;
    uint32_t hi = va | 0x80000000u;
    assert(*idx + 4u <= s_ev_cnt);
    assert(s_evs[*idx + 0u].kind == EV_WR_LO && s_evs[*idx + 0u].addr == lo && s_evs[*idx + 0u].arg == val);
    assert(s_evs[*idx + 1u].kind == EV_DC    && s_evs[*idx + 1u].addr == lo && s_evs[*idx + 1u].arg == 2u);
    assert(s_evs[*idx + 2u].kind == EV_WR_HI && s_evs[*idx + 2u].addr == hi && s_evs[*idx + 2u].arg == val);
    assert(s_evs[*idx + 3u].kind == EV_IC    && s_evs[*idx + 3u].addr == lo && s_evs[*idx + 3u].arg == 2u);
    *idx += 4u;
}

static void test_model_and_anchors(void) {
    reset_stock_mem();
    NrofCoreCtx c = make_ctx();
    assert(nrof_core_model_ok() == 1);
    assert(nrof_core_check(&c) == 1);
    assert(nrof_core_all_are(0) == 1);
    assert(nrof_core_all_are(1) == 0);
    assert(nrof_core_any_patched() == 0);

    /* Corrupt model byte -> fail closed */
    find_slot(NROF_CORE_MODEL_VA + 4u)->val = 0x0032u; /* "MC802" */
    assert(nrof_core_model_ok() == 0);
    find_slot(NROF_CORE_MODEL_VA + 4u)->val = 0x0031u;

    /* Corrupt anchor at site 3 halfword 1 -> ANCHOR_BAD, bad_site=3 */
    find_slot(g_nrof_core_sites[3].va + 2u)->val = 0xDEADu;
    assert(nrof_core_check(&c) == 0);
    assert(c.rc == NROF_CORE_RC_ANCHOR_BAD);
    assert(c.bad_site == 3u);
    assert(s_ev_cnt == 0u);
    printf("[PASS] 1. Model gate & anchor mismatch fail-closed (0 writes)\n");
}

static void test_missing_cache_ops_fail_closed(void) {
    reset_stock_mem();
    NrofCoreCtx c = make_ctx();
    c.dcache_clean_inv = NULL;
    assert(nrof_core_apply(&c) == 0);
    assert(c.rc == NROF_CORE_RC_WRITE_FAIL);
    assert(s_ev_cnt == 0u);
    assert(nrof_core_all_are(0) == 1);

    c = make_ctx();
    c.icache_sync_smp = NULL;
    assert(nrof_core_restore(&c) == 0);
    assert(c.rc == NROF_CORE_RC_WRITE_FAIL);
    assert(s_ev_cnt == 0u);
    printf("[PASS] 2. Missing D/I-cache callbacks fail-closed (0 writes)\n");
}

static void test_exact_apply_and_restore_order(void) {
    reset_stock_mem();
    NrofCoreCtx c = make_ctx();
    assert(nrof_core_apply(&c) == 1);
    assert(c.rc == NROF_CORE_RC_OK);
    assert(nrof_core_all_are(1) == 1);
    assert(nrof_core_any_patched() == 1);

    /* Verify exact write ordering: 1-hw sites direct; 3-hw sites mid -> last -> first */
    uint32_t idx = 0u;
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        const NrofCoreSite *s = &g_nrof_core_sites[i];
        if (s->count == 3u) {
            assert_write_quad(&idx, s->va + 2u, s->patch[1]);
            assert_write_quad(&idx, s->va + 4u, s->patch[2]);
            assert_write_quad(&idx, s->va + 0u, s->patch[0]);
        } else {
            assert_write_quad(&idx, s->va + 0u, s->patch[0]);
        }
    }
    assert(idx == s_ev_cnt);

    /* Idempotency: second apply emits 0 events */
    s_ev_cnt = 0u;
    assert(nrof_core_apply(&c) == 1);
    assert(s_ev_cnt == 0u);

    /* Restore ordering: 3-hw sites last -> first -> mid */
    assert(nrof_core_restore(&c) == 1);
    assert(nrof_core_all_are(0) == 1);
    assert(nrof_core_any_patched() == 0);
    idx = 0u;
    for (uint32_t i = 0u; i < NROF_CORE_SITE_COUNT; ++i) {
        const NrofCoreSite *s = &g_nrof_core_sites[i];
        if (s->count == 3u) {
            assert_write_quad(&idx, s->va + 4u, s->stock[2]);
            assert_write_quad(&idx, s->va + 0u, s->stock[0]);
            assert_write_quad(&idx, s->va + 2u, s->stock[1]);
        } else {
            assert_write_quad(&idx, s->va + 0u, s->stock[0]);
        }
    }
    assert(idx == s_ev_cnt);

    /* Idempotency: second restore emits 0 events */
    s_ev_cnt = 0u;
    assert(nrof_core_restore(&c) == 1);
    assert(s_ev_cnt == 0u);
    printf("[PASS] 3. Dual-alias D/I-cache + 3-hw apply(mid->last->first) & restore(last->first->mid) order verified\n");
}

static void test_mid_apply_failure_and_rollback(void) {
    reset_stock_mem();
    NrofCoreCtx c = make_ctx();
    /* Lock site 4 halfword 1 as read-only so apply fails partway after sites 0..3 */
    find_slot(g_nrof_core_sites[4].va + 2u)->ro = 1;
    assert(nrof_core_apply(&c) == 0);
    assert(c.rc == NROF_CORE_RC_WRITE_FAIL);
    assert(c.bad_site == 4u);
    assert(nrof_core_any_patched() == 1);
    /* Interrupted state must still satisfy nrof_core_check() */
    NrofCoreCtx chk = make_ctx();
    assert(nrof_core_check(&chk) == 1);

    /* Best-effort rollback restores all written sites back to stock */
    assert(nrof_core_restore(&c) == 1);
    assert(nrof_core_all_are(0) == 1);
    assert(nrof_core_any_patched() == 0);
    /* Error code remains WRITE_FAIL so UI still surfaces failure */
    assert(c.rc == NROF_CORE_RC_WRITE_FAIL);
    printf("[PASS] 4. Mid-apply write failure rollback preserves stock + WRITE_FAIL telemetry\n");
}

int main(void) {
    test_model_and_anchors();
    test_missing_cache_ops_fail_closed();
    test_exact_apply_and_restore_order();
    test_mid_apply_failure_and_rollback();
    printf("ALL 4 NROFF_CORE HOST TESTS PASSED!\n");
    return 0;
}
