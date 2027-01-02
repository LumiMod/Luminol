#ifndef S5_COMMON_SMP_POOL_H
#define S5_COMMON_SMP_POOL_H

/* ============================================================================
 * Panasonic Lumix DC-S5 (MC801 V2.9) 3-Core Cortex-A7 SMP uITRON Worker Pool
 * Header-only, freestanding, Zero-libc, -mno-unaligned-access safe.
 * Compiles cleanly for both ARMv7-A (.s5p plugins) and host tests (-DS5_HOST_TEST).
 *
 * V2 Real-HW Burst-Hardened Design (verified across 312+ shots & 8 dram_sleep cycles):
 *   - Clean-Exit Transient `ext_tsk()` Workers (ZERO persistent sleeping threads
 *     in reloadable plugin arenas!): workers are created ONCE dormant (`cre_tsk`,
 *     `tskatr=0`), pinned to the two sibling cores (`set_tsk_affinity`), started per
 *     job (`sta_tsk`), and return naturally -> `0x0653A218` -> priority-0 kernel exit
 *     helper `uiSYST (0x065B6480)` -> `tx_thread_terminate` (`TTS_DMT`).
 *   - Unused Background Priority 222 (verified across all 287 `cre_tsk` calls in
 *     03_program.bin: Core 1 non-idle 5..216, Core 2 non-idle 100..217, any-core
 *     2..218, idle 226..228 -> band 219..222 is 100% unused): eliminates Core-2
 *     shutter-curtain / LiveView / UI preemption while harvesting 100% of idle
 *     sibling CPU cycles!
 *   - Core-0 Cooperative Yield (`tslp_tsk(1)` every 16 ms): prevents Core-0-only
 *     firmware dispatchers (pri 62..76) from ever starving while Core 1 & Core 2
 *     workers continue processing strips uninterrupted.
 *   - Zero-TID-Leak Dormant TCB Reuse across `dram_sleep` / same-address reload,
 *     full kernel TCB dormancy join (active_mask == 0 + TTS_DMT + not in cur/exec),
 *     and 64-byte cache-line isolation of hot atomic counters (zero false sharing).
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_bits.h"
#ifndef S5_HOST_TEST
#include "s5_prof.h"
#endif

/* Verified Panasonic DC-S5 (MC801 V2.9) 3-Core SMP uITRON / ThreadX addresses */
#define S5_VA_RTOS_MAX_TID      0x08AA7FD4u /* 290 on real HW; 0 in single-core QEMU */
#define S5_VA_RTOS_TCB_TBL      0x08E15798u /* void *tcb_tbl[max_tid] indexed [tid - 1] */
#define S5_VA_TX_CUR_PTR        0x00020040u /* _tx_thread_current_ptr[0..2] (0x06498820) */
#define S5_VA_TX_EXEC_PTR       0x0002004Cu /* _tx_thread_execute_ptr[0..2] (0x06498A64) */
#define S5_FN_RTOS_CRE_TSK      0x063BF4ADu /* Thumb |1 */
#define S5_FN_RTOS_SET_AFF      0x06479F67u /* Thumb |1 */
#define S5_FN_RTOS_STA_TSK      0x0647ED1Du /* Thumb |1 */
#define S5_FN_RTOS_TSLP_TSK     0x066F2485u /* Thumb |1 */

#define S5_SMP_BG_WORKER_PRI    222u        /* 100% unused band 219..222 (below all stock tasks) */
#define S5_SMP_COOP_YIELD_MS    16u         /* Main-core cooperative 1ms yield cadence */

typedef struct {
    uint32_t tskatr;
    uint32_t exinf;
    void    *task;
    uint32_t itskpri;
    uint32_t stksz;
    void    *stk;
} S5RtosCtsk;

typedef int32_t (*s5_rtos_cre_tsk_fn)(int32_t tid, const S5RtosCtsk *ctsk);
typedef int32_t (*s5_rtos_set_aff_fn)(int32_t tid, uint32_t core_mask);
typedef int32_t (*s5_rtos_sta_tsk_fn)(int32_t tid, uint32_t stacd);
typedef int32_t (*s5_rtos_tslp_tsk_fn)(int32_t tmout_ms);

/* Per-chunk work callback:
 *   user_ctx   : plugin-owned job context
 *   u0 .. u1   : half-open unit range [u0, u1) (e.g. 16-row image strip or 1 LUT Z-slice)
 *   worker_idx : 0 = calling (main) core, 1 = worker 0, 2 = worker 1 */
typedef void (*s5_smp_chunk_fn)(void *user_ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx);

struct S5SmpPool;

typedef struct {
    struct S5SmpPool *pool;
    uint32_t          idx;          /* 0 or 1 */
    volatile uint32_t expected_gen; /* Dispatch generation guard for single-shot broadcast */
} S5SmpWorkerCtx;

typedef struct {
    uint32_t units_done[3]; /* [0]=main core, [1]=worker 0, [2]=worker 1 */
    uint32_t w_core[2];     /* Physical Cortex-A7 MPIDR core ID of worker 0/1 (9=unused) */
    uint64_t cyc_wait;      /* Cycles main core spent waiting at dormancy join barrier */
    uint32_t yields;        /* Main-core cooperative 1ms yields during this run */
    uint8_t  smp_used;      /* 1 if SMP workers were dispatched */
    uint8_t  pad[3];
} S5SmpRunStats;

typedef struct S5SmpPool {
    /* Configuration (set by s5_smp_pool_init) */
    uint8_t        *stacks_base;  /* Caller-owned 8B-aligned static .bss [2 * stack_size] */
    uint32_t        stack_size;   /* Bytes per worker stack (e.g. 4096) */
    uint32_t        pri_delta;    /* Legacy backoff param or explicit 200..225 priority */

    /* Persistent dormant worker TCB handles (ZERO threads active outside s5_smp_pool_run!) */
    uint8_t         state;        /* 0=uninit, 1=ready, 2=disabled/single-core */
    uint8_t         workers;      /* Dormant worker TCB count (0..2) */
    uint8_t         w_slot[2];    /* Bound w_ctx[] / stack index (0 or 1) per worker */
    int32_t         w_tid[2];
    const volatile uint32_t *w_tcb[2];
    uint32_t        w_aff[2];
    uint32_t        w_pri;
    int32_t         w_rc[6];      /* [i*3 + 0=cre, 1=aff, 2=sta] diagnostic RCs */
    uint32_t        total_yields; /* Cumulative cooperative yields for telemetry */
    S5SmpWorkerCtx  w_ctx[2];

    /* Read-only job dispatch parameters during an active run */
    s5_smp_chunk_fn   job_fn;
    void             *job_ctx;
    uint32_t          job_total;
    uint32_t          job_chunk;
    volatile uint32_t job_gen;
    volatile uint32_t last_timed_out;
    volatile uint32_t running;
    volatile uint32_t shutting_down;
    volatile uint32_t run_in_flight;

    /* Hot SMP atomic fields isolated onto separate 64-byte Cortex-A7 cache lines */
    uint32_t          _pad_line0[16];
    volatile uint32_t next_unit    __attribute__((aligned(64)));
    uint32_t          _pad_line1[15];
    volatile uint32_t active_mask  __attribute__((aligned(64)));
    uint32_t          _pad_line2[15];
    volatile uint32_t units_done[3] __attribute__((aligned(64)));
    volatile uint32_t w_core[2];
} S5SmpPool;

static inline void s5_smp_pool_init(S5SmpPool *pool, void *stacks_2x,
                                    uint32_t stack_size_each, uint32_t pri_delta) {
    if (!pool) return;
    uint8_t *raw = (uint8_t *)pool;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*pool); ++i)
        raw[i] = 0u;
    pool->stacks_base = (uint8_t *)stacks_2x;
    pool->stack_size  = stack_size_each;
    pool->pri_delta   = pri_delta;
    pool->w_pri       = (pri_delta >= 200u && pri_delta <= 225u) ? pri_delta : S5_SMP_BG_WORKER_PRI;
    pool->w_ctx[0].pool = pool;
    pool->w_ctx[0].idx  = 0u;
    pool->w_ctx[1].pool = pool;
    pool->w_ctx[1].idx  = 1u;
}

#ifndef S5_HOST_TEST
static inline uint32_t s5_smp_read_mpidr(void) {
    uint32_t mpidr = 0u;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
    return mpidr;
}

static inline int s5_smp_rtos_is_live(uint32_t cur_core) {
    uint32_t mpidr   = s5_smp_read_mpidr();
    uint32_t max_tid = *(const volatile uint32_t *)(uintptr_t)S5_VA_RTOS_MAX_TID;
    if ((mpidr & 0xC0000000u) != 0x80000000u ||
        max_tid < 16u || max_tid > 2048u || cur_core >= 3u)
        return 0;
    void *const volatile *tcb_tbl    = (void *const volatile *)(uintptr_t)S5_VA_RTOS_TCB_TBL;
    const volatile uint32_t *cur_ptr = (const volatile uint32_t *)(uintptr_t)S5_VA_TX_CUR_PTR;
    uint32_t tid1_va = (uint32_t)(uintptr_t)tcb_tbl[0];
    uint32_t cur_va  = cur_ptr[cur_core];
    if (tid1_va < 0x06000000u || tid1_va >= 0x40000000u ||
        cur_va  < 0x06000000u || cur_va  >= 0x40000000u)
        return 0;
    return 1;
}

static inline int s5_smp_tcb_is_dormant(const volatile uint32_t *tcb, int allow_initial_susp) {
    if (!tcb)
        return 1;
    uint32_t tskstat = tcb[0xECu / 4u];
    uint32_t tx_st   = tcb[0x30u / 4u];
    uint32_t tx_susp = tcb[0x38u / 4u];
    if (tskstat != 0x10u || tx_susp != 0u)
        return 0;
    if (!(tx_st == 1u || tx_st == 2u || (allow_initial_susp && tx_st == 3u)))
        return 0;
    const volatile uint32_t *cur  = (const volatile uint32_t *)(uintptr_t)S5_VA_TX_CUR_PTR;
    const volatile uint32_t *exec = (const volatile uint32_t *)(uintptr_t)S5_VA_TX_EXEC_PTR;
    uint32_t tva = (uint32_t)(uintptr_t)tcb;
    for (uint32_t c = 0u; c < 3u; ++c) {
        if (cur[c] == tva || exec[c] == tva)
            return 0;
    }
    return 1;
}

static inline int s5_smp_is_reloadable_pc(uint32_t pc) {
    return (pc >= S5_PLUGIN_ARENA2_ADDR && pc < (S5_PLUGIN_ARENA2_ADDR + S5_PLUGIN_ARENA2_SIZE)) ||
           (pc >= 0x07100000u           && pc < (S5_PLUGIN_ARENA1_ADDR + S5_PLUGIN_ARENA1_SIZE)) ||
           (pc >= S5_PLUGIN_ARENA_ADDR  && pc < (S5_PLUGIN_ARENA_ADDR  + S5_PLUGIN_ARENA_SIZE));
}

/* Clean-exit transient worker: executes chunks then RETURNS naturally ->
 * 0x0653A218 -> priority-0 kernel exit helper `uiSYST (0x065B6480)` -> TTS_DMT! */
static void s5_smp_worker_entry(uint32_t arg) {
    if (!arg)
        return;
    S5SmpWorkerCtx *wctx = (S5SmpWorkerCtx *)(uintptr_t)arg;
    S5SmpPool *pool = wctx->pool;
    uint32_t   idx  = (wctx->idx > 1u) ? 0u : wctx->idx;
    if (!pool)
        return;

    uint32_t my_bit = 1u << idx;
    s5_atomic_or_u32(&pool->active_mask, my_bit);
    s5_dmb_sy();
    s5_prof_pmu_enable();
    pool->w_core[idx] = s5_prof_core_id();

    if (pool->running) {
        uint32_t        my_gen = wctx->expected_gen;
        s5_smp_chunk_fn fn     = pool->job_fn;
        void           *ctx    = pool->job_ctx;
        uint32_t        total  = pool->job_total;
        uint32_t        chunk  = pool->job_chunk;
        uint32_t        done   = 0u;
        if (fn && chunk > 0u) {
            for (;;) {
                if (!pool->running)
                    break;
                uint32_t u0 = s5_atomic_fetch_add_u32(&pool->next_unit, chunk);
                if (u0 >= total)
                    break;
                uint32_t u1 = u0 + chunk;
                if (u1 > total)
                    u1 = total;
                fn(ctx, u0, u1, idx + 1u);
                done += (u1 - u0);
            }
        } else if (fn && chunk == 0u && my_gen != 0u && pool->job_gen == my_gen) {
            /* Single-shot per-core broadcast mode (e.g. CP14 VBAR/watchpoint arm/disarm).
             * Generation check prevents a late-starting timed-out worker from executing a newer job_fn. */
            fn(ctx, 0u, 1u, idx + 1u);
            done = 1u;
        }
        pool->units_done[idx + 1u] = done;
        s5_dsb_sy();
    }

    s5_dmb_sy();
    s5_atomic_and_not_u32(&pool->active_mask, my_bit);
    s5_dsb_sy();
}

static inline void s5_smp_pool_ensure_init(S5SmpPool *pool, uint32_t cur_core) {
    if (!pool || pool->state == 2u)
        return;

    if (!s5_smp_rtos_is_live(cur_core) || !pool->stacks_base || pool->stack_size < 1024u) {
        /* Single-core QEMU or non-RTOS environment: safely stay in 1-core mode */
        pool->state   = 2u;
        pool->workers = 0u;
        return;
    }

    uint32_t other_cores[2] = { (cur_core + 1u) % 3u, (cur_core + 2u) % 3u };
    s5_rtos_set_aff_fn fn_aff = (s5_rtos_set_aff_fn)(uintptr_t)S5_FN_RTOS_SET_AFF;

    if (pool->state == 1u) {
        for (uint32_t i = 0u; i < pool->workers; ++i) {
            uint32_t want_mask = 1u << other_cores[i];
            if (pool->w_aff[i] != want_mask && s5_smp_tcb_is_dormant(pool->w_tcb[i], 1)) {
                if (fn_aff(pool->w_tid[i], want_mask) == 0)
                    pool->w_aff[i] = want_mask;
            }
        }
        return;
    }

    uint32_t max_tid = *(const volatile uint32_t *)(uintptr_t)S5_VA_RTOS_MAX_TID;
    void *const volatile *tcb_tbl = (void *const volatile *)(uintptr_t)S5_VA_RTOS_TCB_TBL;

    uint32_t my_entry = (uint32_t)(uintptr_t)&s5_smp_worker_entry;
    uint32_t my_stksz = pool->stack_size;
    uint32_t my_stk0  = (uint32_t)(uintptr_t)pool->stacks_base;
    uint32_t my_stk1  = my_stk0 + my_stksz;
    uint32_t my_end   = my_stk1 + my_stksz;
    uint32_t w_pri    = (pool->pri_delta >= 200u && pool->pri_delta <= 225u)
                        ? pool->pri_delta : S5_SMP_BG_WORKER_PRI;
    pool->w_pri = w_pri;

    int32_t reused_tid[2] = { 0, 0 };
    const volatile uint32_t *reused_tcb[2] = { 0, 0 };
    int conflict_tcb = 0;

    /* Pass 1: Reuse exact dormant TCBs across dram_sleep / same-address reload (0 TID leak) */
    for (int32_t tid = (int32_t)max_tid; tid >= 1; --tid) {
        uint32_t tva = (uint32_t)(uintptr_t)tcb_tbl[tid - 1];
        if (tva < 0x06000000u || tva >= 0x40000000u || (tva & 3u))
            continue;
        const volatile uint32_t *tcb = (const volatile uint32_t *)(uintptr_t)tva;
        uint32_t entry_fn = tcb[0xD8u / 4u];
        uint32_t entry_pc = entry_fn & ~1u;
        if (!s5_smp_is_reloadable_pc(entry_pc))
            continue;

        uint32_t stk_va = tcb[0x0Cu / 4u];
        uint32_t stk_sz = tcb[0x14u / 4u];
        int dormant     = s5_smp_tcb_is_dormant(tcb, 1);

        if (entry_fn == my_entry && stk_sz == my_stksz && dormant) {
            if (stk_va == my_stk0 && reused_tid[0] == 0) {
                reused_tid[0] = tid;
                reused_tcb[0] = tcb;
                continue;
            }
            if (stk_va == my_stk1 && reused_tid[1] == 0) {
                reused_tid[1] = tid;
                reused_tcb[1] = tcb;
                continue;
            }
        }
        /* Reject only if an overlapping stack or non-dormant matching entry is still alive */
        uint32_t stk_end = (stk_va <= 0xFFFFFFFFu - stk_sz) ? (stk_va + stk_sz) : 0xFFFFFFFFu;
        if ((stk_va < my_end && stk_end > my_stk0) || (!dormant && entry_fn == my_entry))
            conflict_tcb = 1;
    }

    if (conflict_tcb) {
        pool->workers = 0u;
        pool->state   = 2u;
        return;
    }

    /* Pass 2: Reuse matched dormant TCBs or create fresh dormant background tasks (pri=222).
     * Always preserve >= 1 spare stock TID so relocated reloads never exhaust Panasonic's TID table! */
    uint32_t free_tids = 0u;
    for (int32_t cand = (int32_t)max_tid; cand >= 1; --cand) {
        if (tcb_tbl[cand - 1] == 0)
            free_tids++;
    }

    s5_rtos_cre_tsk_fn fn_cre = (s5_rtos_cre_tsk_fn)(uintptr_t)S5_FN_RTOS_CRE_TSK;
    uint8_t active = 0u;

    for (uint32_t i = 0u; i < 2u; ++i) {
        pool->w_ctx[i].pool = pool;
        pool->w_ctx[i].idx  = i;
        uint32_t arg = (uint32_t)(uintptr_t)&pool->w_ctx[i];

        int32_t tid = reused_tid[i];
        const volatile uint32_t *tcb = reused_tcb[i];
        int32_t rc_cre = 0;

        if (tid == 0) {
            if (free_tids < 2u)
                break;
            for (int32_t cand = (int32_t)max_tid; cand >= 1; --cand) {
                if (tcb_tbl[cand - 1] == 0) {
                    tid = cand;
                    break;
                }
            }
            if (tid == 0)
                break;

            S5RtosCtsk ctsk;
            ctsk.tskatr  = 0u; /* TA_HLNG (dormant) */
            ctsk.exinf   = arg;
            ctsk.task    = (void *)(uintptr_t)my_entry;
            ctsk.itskpri = w_pri;
            ctsk.stksz   = my_stksz;
            ctsk.stk     = (void *)(pool->stacks_base + i * my_stksz);

            rc_cre = fn_cre(tid, &ctsk);
            pool->w_rc[i * 3u + 0u] = rc_cre;
            if (rc_cre != 0)
                continue;
            free_tids--;

            uint32_t tva = (uint32_t)(uintptr_t)tcb_tbl[tid - 1];
            if (tva < 0x06000000u || tva >= 0x40000000u || (tva & 3u))
                continue;
            tcb = (const volatile uint32_t *)(uintptr_t)tva;
        } else {
            pool->w_rc[i * 3u + 0u] = 0;
        }

        uint32_t aff_mask = 1u << other_cores[i];
        int32_t  rc_aff   = fn_aff(tid, aff_mask);
        pool->w_rc[i * 3u + 1u] = rc_aff;
        pool->w_rc[i * 3u + 2u] = 0;

        if (rc_aff == 0) {
            pool->w_tid[active]  = tid;
            pool->w_tcb[active]  = tcb;
            pool->w_aff[active]  = aff_mask;
            pool->w_slot[active] = (uint8_t)i;
            active++;
        }
    }

    pool->workers = active;
    pool->state   = (active > 0u) ? 1u : 2u;
}
#endif /* !S5_HOST_TEST */

/* Execute [0, total_units) across up to 3 Cortex-A7 cores in dynamic chunks of chunk_size.
 * Uses V2 clean-exit transient ext_tsk() workers at background pri=222 + 16 ms cooperative
 * main-core yield. Falls back cleanly to 1-core execution when smp_en==0, total_units < min_units,
 * or running in single-core QEMU / S5_HOST_TEST. */
static inline void s5_smp_pool_run(S5SmpPool *pool, int smp_en,
                                   uint32_t total_units, uint32_t chunk_size,
                                   uint32_t min_units,
                                   s5_smp_chunk_fn fn, void *user_ctx,
                                   S5SmpRunStats *out_stats) {
    if (out_stats) {
        out_stats->units_done[0] = 0u;
        out_stats->units_done[1] = 0u;
        out_stats->units_done[2] = 0u;
        out_stats->w_core[0]     = 9u;
        out_stats->w_core[1]     = 9u;
        out_stats->cyc_wait      = 0u;
        out_stats->yields        = 0u;
        out_stats->smp_used      = 0u;
    }
    if (!fn || total_units == 0u || chunk_size == 0u)
        return;

#ifdef S5_HOST_TEST
    (void)pool;
    (void)smp_en;
    (void)min_units;
    for (uint32_t u0 = 0u; u0 < total_units; u0 += chunk_size) {
        uint32_t u1 = u0 + chunk_size;
        if (u1 > total_units) u1 = total_units;
        fn(user_ctx, u0, u1, 0u);
    }
    if (out_stats)
        out_stats->units_done[0] = total_units;
#else
    uint32_t cur_core  = s5_prof_core_id();
    int      can_yield = s5_smp_rtos_is_live(cur_core);
    uint32_t yields    = 0u;
    s5_rtos_tslp_tsk_fn fn_tslp = (s5_rtos_tslp_tsk_fn)(uintptr_t)S5_FN_RTOS_TSLP_TSK;

    if (pool) {
        s5_atomic_fetch_add_u32(&pool->run_in_flight, 1u);
        s5_dmb_sy();
        if (pool->shutting_down) {
            s5_atomic_fetch_add_u32(&pool->run_in_flight, 0xFFFFFFFFu);
            s5_dsb_sy();
            return;
        }
    }

    s5_dsb_sy();
    if (pool && smp_en && total_units >= min_units)
        s5_smp_pool_ensure_init(pool, cur_core);

    if (pool && smp_en && !pool->shutting_down && pool->state == 1u &&
        pool->workers > 0u && total_units >= min_units) {
        pool->job_fn        = fn;
        pool->job_ctx       = user_ctx;
        pool->job_total     = total_units;
        pool->job_chunk     = chunk_size;
        pool->next_unit     = 0u;
        pool->active_mask   = 0u;
        pool->units_done[0] = 0u;
        pool->units_done[1] = 0u;
        pool->units_done[2] = 0u;
        pool->w_core[0]     = 9u;
        pool->w_core[1]     = 9u;
        s5_dmb_sy();
        pool->running       = 1u;
        s5_dsb_sy();

        s5_rtos_sta_tsk_fn fn_sta = (s5_rtos_sta_tsk_fn)(uintptr_t)S5_FN_RTOS_STA_TSK;
        const volatile uint32_t *started_tcb[2] = { 0, 0 };
        uint32_t started_cnt = 0u;
        for (uint32_t i = 0u; i < pool->workers; ++i) {
            if (pool->shutting_down)
                break;
            if (s5_smp_tcb_is_dormant(pool->w_tcb[i], 1)) {
                uint32_t sl  = pool->w_slot[i];
                uint32_t arg = (uint32_t)(uintptr_t)&pool->w_ctx[sl];
                int32_t  rc  = fn_sta(pool->w_tid[i], arg);
                pool->w_rc[sl * 3u + 2u] = rc;
                if (rc == 0)
                    started_tcb[started_cnt++] = pool->w_tcb[i];
            }
        }

        /* Main core steals dynamic chunks in parallel with cooperative 16ms yield */
        uint32_t done0         = 0u;
        uint32_t last_yield_ms = can_yield ? s5_prof_tick_ms() : 0u;
        for (;;) {
            if (!pool->running || pool->shutting_down)
                break;
            uint32_t u0 = s5_atomic_fetch_add_u32(&pool->next_unit, chunk_size);
            if (u0 >= total_units)
                break;
            uint32_t u1 = u0 + chunk_size;
            if (u1 > total_units)
                u1 = total_units;
            fn(user_ctx, u0, u1, 0u);
            done0 += (u1 - u0);

            if (can_yield) {
                uint32_t now = s5_prof_tick_ms();
                if ((uint32_t)(now - last_yield_ms) >= S5_SMP_COOP_YIELD_MS) {
                    (void)fn_tslp(1);
                    last_yield_ms = s5_prof_tick_ms();
                    yields++;
                }
            }
        }
        pool->units_done[0] = done0;

        /* Close dispatch BEFORE waiting for active_mask == 0 & full kernel TCB dormancy */
        pool->running = 0u;
        s5_dsb_sy();

        uint64_t cyc_wait = 0u;
        if (started_cnt > 0u) {
            uint32_t tw_prev = s5_prof_cyc();
            uint32_t spins   = 0u;
            for (;;) {
                s5_dmb_sy();
                int all_dormant = (pool->active_mask == 0u);
                if (all_dormant) {
                    for (uint32_t i = 0u; i < started_cnt; ++i) {
                        if (!s5_smp_tcb_is_dormant(started_tcb[i], 0)) {
                            all_dormant = 0;
                            break;
                        }
                    }
                }
                if (all_dormant)
                    break;
                if (++spins < 2048u) {
                    s5_cpu_yield();
                } else {
                    (void)fn_tslp(1); /* guarantee priority-0 uiSYST exit helper never starves */
                    spins = 0u;
                }
                uint32_t tw_now = s5_prof_cyc();
                cyc_wait += (uint64_t)(uint32_t)(tw_now - tw_prev);
                tw_prev = tw_now;
            }
            uint32_t tw_end = s5_prof_cyc();
            cyc_wait += (uint64_t)(uint32_t)(tw_end - tw_prev);
        }

        pool->total_yields += yields;
        if (out_stats) {
            out_stats->units_done[0] = pool->units_done[0];
            out_stats->units_done[1] = pool->units_done[1];
            out_stats->units_done[2] = pool->units_done[2];
            out_stats->w_core[0]     = pool->w_core[0];
            out_stats->w_core[1]     = pool->w_core[1];
            out_stats->cyc_wait      = cyc_wait;
            out_stats->yields        = yields;
            out_stats->smp_used      = (started_cnt > 0u) ? 1u : 0u;
        }
    } else if (can_yield && total_units > chunk_size) {
        /* Real-HW 1-core path: chunked with 16ms cooperative yield so Core 0 never starves */
        uint32_t done0         = 0u;
        uint32_t last_yield_ms = s5_prof_tick_ms();
        for (uint32_t u0 = 0u; u0 < total_units; u0 += chunk_size) {
            if (pool && pool->shutting_down)
                break;
            uint32_t u1 = u0 + chunk_size;
            if (u1 > total_units)
                u1 = total_units;
            fn(user_ctx, u0, u1, 0u);
            done0 += (u1 - u0);
            uint32_t now = s5_prof_tick_ms();
            if ((uint32_t)(now - last_yield_ms) >= S5_SMP_COOP_YIELD_MS) {
                (void)fn_tslp(1);
                last_yield_ms = s5_prof_tick_ms();
                yields++;
            }
        }
        if (pool)
            pool->total_yields += yields;
        if (out_stats) {
            out_stats->units_done[0] = done0;
            out_stats->yields        = yields;
        }
    } else {
        /* QEMU / tiny-job fast path: pass full range in one shot (zero extra loop overhead) */
        fn(user_ctx, 0u, total_units, 0u);
        if (out_stats)
            out_stats->units_done[0] = total_units;
    }
    s5_dsb_sy();
    if (pool) {
        s5_atomic_fetch_add_u32(&pool->run_in_flight, 0xFFFFFFFFu);
        s5_dsb_sy();
    }
#endif
}

/* Execute fn(user_ctx, 0, 1, worker_idx) once on EACH live RTOS Cortex-A7 core
 * (calling core + up to 2 affinity-pinned sibling workers).
 * Returns bitmask of physical cores executed (bit k == core k).
 * On single-core QEMU / S5_HOST_TEST / non-RTOS, runs once on current core only. */
static inline uint32_t s5_smp_pool_run_per_core(S5SmpPool *pool,
                                                s5_smp_chunk_fn fn,
                                                void *user_ctx) {
    if (!fn)
        return 0u;
#ifdef S5_HOST_TEST
    (void)pool;
    fn(user_ctx, 0u, 1u, 0u);
    return 1u;
#else
    uint32_t cur_core = s5_prof_core_id();
    uint32_t core_mask = (cur_core < 32u) ? (1u << cur_core) : 1u;
    int      can_yield = s5_smp_rtos_is_live(cur_core);
    s5_rtos_tslp_tsk_fn fn_tslp = (s5_rtos_tslp_tsk_fn)(uintptr_t)S5_FN_RTOS_TSLP_TSK;

    if (pool) {
        s5_atomic_fetch_add_u32(&pool->run_in_flight, 1u);
        s5_dmb_sy();
        if (pool->shutting_down) {
            s5_atomic_fetch_add_u32(&pool->run_in_flight, 0xFFFFFFFFu);
            s5_dsb_sy();
            return 0u;
        }
    }

    s5_dsb_sy();
    if (pool && can_yield)
        s5_smp_pool_ensure_init(pool, cur_core);

    if (pool && can_yield && !pool->shutting_down && pool->state == 1u && pool->workers > 0u) {
        /* Refuse to overwrite dispatch fields if a prior timed-out worker is still active */
        uint32_t busy_worker = 0u;
        for (uint32_t i = 0u; i < pool->workers; ++i) {
            if (!s5_smp_tcb_is_dormant(pool->w_tcb[i], 1)) {
                busy_worker = 1u;
                break;
            }
        }
        if (busy_worker) {
            pool->last_timed_out = 1u;
            fn(user_ctx, 0u, 1u, 0u);
            s5_dsb_sy();
            s5_atomic_fetch_add_u32(&pool->run_in_flight, 0xFFFFFFFFu);
            s5_dsb_sy();
            return core_mask;
        }

        uint32_t gen = pool->job_gen + 1u;
        if (gen == 0u) gen = 1u;
        pool->job_fn         = fn;
        pool->job_ctx        = user_ctx;
        pool->job_total      = 1u;
        pool->job_chunk      = 0u; /* Per-core single-shot broadcast sentinel */
        pool->job_gen        = gen;
        pool->last_timed_out = 0u;
        pool->next_unit      = 0u;
        pool->active_mask    = 0u;
        pool->units_done[0]  = 0u;
        pool->units_done[1]  = 0u;
        pool->units_done[2]  = 0u;
        pool->w_core[0]      = 9u;
        pool->w_core[1]      = 9u;
        s5_dmb_sy();
        pool->running        = 1u;
        s5_dsb_sy();

        s5_rtos_sta_tsk_fn fn_sta = (s5_rtos_sta_tsk_fn)(uintptr_t)S5_FN_RTOS_STA_TSK;
        const volatile uint32_t *started_tcb[2] = { 0, 0 };
        uint32_t started_cnt = 0u;
        uint32_t started_slot[2] = { 0u, 1u };
        for (uint32_t i = 0u; i < pool->workers; ++i) {
            if (pool->shutting_down)
                break;
            if (s5_smp_tcb_is_dormant(pool->w_tcb[i], 1)) {
                uint32_t sl  = pool->w_slot[i];
                pool->w_ctx[sl].expected_gen = gen;
                s5_dmb_sy();
                uint32_t arg = (uint32_t)(uintptr_t)&pool->w_ctx[sl];
                int32_t  rc  = fn_sta(pool->w_tid[i], arg);
                pool->w_rc[sl * 3u + 2u] = rc;
                if (rc == 0) {
                    started_tcb[started_cnt]  = pool->w_tcb[i];
                    started_slot[started_cnt] = sl;
                    started_cnt++;
                }
            }
        }

        fn(user_ctx, 0u, 1u, 0u);
        pool->units_done[0] = 1u;
        s5_dsb_sy();

        /* Wait until all started workers complete fn() and return to TTS_DMT (bounded ~1500 ms) */
        uint32_t wait_ms = 0u;
        uint32_t spins   = 0u;
        int all_dormant  = 1;
        while (started_cnt > 0u && wait_ms < 1500u) {
            s5_dmb_sy();
            all_dormant = (pool->active_mask == 0u);
            if (all_dormant) {
                for (uint32_t i = 0u; i < started_cnt; ++i) {
                    if (!s5_smp_tcb_is_dormant(started_tcb[i], 0)) {
                        all_dormant = 0;
                        break;
                    }
                }
            }
            if (all_dormant)
                break;
            if (++spins < 1024u) {
                s5_cpu_yield();
            } else {
                (void)fn_tslp(1);
                wait_ms++;
                spins = 0u;
            }
        }

        pool->last_timed_out = (!all_dormant) ? 1u : 0u;
        /* Advance generation before clearing running so late workers never run this or a future job_fn */
        pool->job_gen = (gen + 1u == 0u) ? 1u : (gen + 1u);
        pool->running = 0u;
        s5_dsb_sy();
        for (uint32_t i = 0u; i < started_cnt; ++i) {
            uint32_t sl = started_slot[i];
            if (pool->units_done[sl + 1u] != 0u && pool->w_core[sl] < 32u)
                core_mask |= (1u << pool->w_core[sl]);
        }
    } else {
        if (pool) pool->last_timed_out = 0u;
        fn(user_ctx, 0u, 1u, 0u);
    }

    s5_dsb_sy();
    if (pool) {
        s5_atomic_fetch_add_u32(&pool->run_in_flight, 0xFFFFFFFFu);
        s5_dsb_sy();
    }
    return core_mask;
#endif
}

/* Graceful hot-unload & warm-reboot cleanup:
 * Signals shutdown, aborts any in-flight main-core run loop, drains run_in_flight == 0
 * AND verifies active_mask == 0 + kernel TTS_DMT dormancy on all workers.
 * Returns 0 when 100% quiescent (handles cleared, dormant TCBs left intact for reuse),
 * or -1 on timeout (handles RETAINED and pool disabled so live threads are never orphaned). */
static inline int s5_smp_pool_shutdown(S5SmpPool *pool, const S5CoreApi *api) {
    if (!pool)
        return 0;
#ifndef S5_HOST_TEST
    pool->shutting_down = 1u;
    pool->running       = 0u;
    s5_dsb_sy();

    int quiescent = 0;
    s5_rtos_tslp_tsk_fn fn_tslp = (s5_rtos_tslp_tsk_fn)(uintptr_t)S5_FN_RTOS_TSLP_TSK;
    int can_tslp = s5_smp_rtos_is_live(s5_prof_core_id());

    for (uint32_t wait_ms = 0u; wait_ms < 2000u; wait_ms += 2u) {
        s5_dmb_sy();
        int ok = (pool->run_in_flight == 0u && pool->active_mask == 0u);
        if (ok && pool->workers > 0u) {
            for (uint32_t i = 0u; i < pool->workers; ++i) {
                if (!s5_smp_tcb_is_dormant(pool->w_tcb[i], 1)) {
                    ok = 0;
                    break;
                }
            }
        }
        if (ok) {
            quiescent = 1;
            break;
        }
        if (api && api->yield_ms)
            api->yield_ms(2u);
        else if (can_tslp)
            (void)fn_tslp(2);
        else
            s5_cpu_yield();
    }

    if (!quiescent) {
        /* Retain w_tid / w_tcb / workers so caller knows teardown did not fully drain */
        pool->state = 2u;
        return -1;
    }
#else
    (void)api;
#endif
    pool->workers       = 0u;
    pool->state         = 0u;
    pool->w_tid[0]      = 0;
    pool->w_tid[1]      = 0;
    pool->w_tcb[0]      = 0;
    pool->w_tcb[1]      = 0;
    pool->w_aff[0]      = 0u;
    pool->w_aff[1]      = 0u;
    pool->shutting_down = 0u;
    return 0;
}

#endif /* S5_COMMON_SMP_POOL_H */
