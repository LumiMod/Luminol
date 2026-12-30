/* Luminol Unified Cooperative Scheduler & Budgeted Deferred-Work Engine (s5_sched.c) */
#include "s5_sched_abi.h"
#include "s5_plugin_abi.h"
#include "s5_sdk.h"
#include "common/s5_bits.h"

typedef struct {
    uint8_t           used;
    uint8_t           enabled;
    int8_t            owner_slot;
    uint8_t           armed;
    uint32_t          interval_ms;
    uint32_t          last_fire_ms;
    s5_sched_timer_cb cb;
    void             *ctx;
} S5SchedTimerSlot;

typedef struct {
    uint8_t         used;
    uint8_t         prio;
    int8_t          owner_slot;
    uint8_t         pad;
    uint32_t        seq;
    uint32_t        due_ms;
    s5_sched_job_cb cb;
    void           *ctx;
} S5SchedJobSlot;

#define S5_SCHED_ACTIVE_NONE (-2)

static S5SchedTimerSlot s_timers[S5_SCHED_MAX_TIMERS];
static S5SchedJobSlot   s_jobs[S5_SCHED_MAX_JOBS];
static S5SchedStats     s_stats;
static S5TaskMutex      s_sched_lock = S5_TASK_MUTEX_INIT;
static S5TryLock        s_tick_busy  = S5_TRYLOCK_INIT;
static volatile uint32_t s_cb_depth  = 0u;
static volatile int32_t s_active_owner = S5_SCHED_ACTIVE_NONE;
static int32_t          s_loading_owner = -1;
static uint32_t         s_job_seq = 1u;

static inline int32_t time_diff_ms(uint32_t a, uint32_t b) {
    return (int32_t)(a - b);
}

/* PC-first owner resolution: runtime timer/job registrations from plugin callbacks
 * always inherit their true plugin owner (preventing orphan-timer UAF on hot-unload),
 * and Core callbacks are never hijacked by a concurrent DevLink hot-load. */
static int8_t sched_resolve_owner(const void *cb_ptr) {
    if (cb_ptr) {
        int32_t by_pc = s5_plugin_find_owner_by_pc((uintptr_t)cb_ptr & ~(uintptr_t)1u);
        if (by_pc >= 0) return (int8_t)by_pc;
#ifndef S5_HOST_TEST
        return (int8_t)-1;
#endif
    }
    return (int8_t)s_loading_owner;
}

static int8_t sched_resolve_caller(uintptr_t caller_pc) {
    if (caller_pc != 0u) {
        int32_t by_pc = s5_plugin_find_owner_by_pc(caller_pc & ~(uintptr_t)1u);
        if (by_pc >= 0) return (int8_t)by_pc;
#ifndef S5_HOST_TEST
        return (int8_t)-1;
#endif
    }
    return (int8_t)s_loading_owner;
}

int s5_sched_is_busy(void) {
    s5_sync_dmb();
    return (s_tick_busy.busy != 0u || s_cb_depth != 0u) ? 1 : 0;
}

int s5_sched_is_owner_busy(int32_t owner_slot) {
    s5_sync_dmb();
    if (s_tick_busy.busy == 0u && s_cb_depth == 0u)
        return 0;
    int32_t active = __atomic_load_n(&s_active_owner, __ATOMIC_ACQUIRE);
    return (active == S5_SCHED_ACTIVE_NONE || active == owner_slot) ? 1 : 0;
}

void s5_sched_init(void) {
    s5_mutex_init(&s_sched_lock);
    s5_trylock_init(&s_tick_busy);
    s_cb_depth = 0u;
    __atomic_store_n(&s_active_owner, S5_SCHED_ACTIVE_NONE, __ATOMIC_RELEASE);
    s_loading_owner = -1;
    s_job_seq = 1u;
    for (uint32_t i = 0u; i < S5_SCHED_MAX_TIMERS; ++i) {
        s_timers[i].used         = 0u;
        s_timers[i].enabled      = 0u;
        s_timers[i].owner_slot   = -1;
        s_timers[i].armed        = 0u;
        s_timers[i].interval_ms  = 0u;
        s_timers[i].last_fire_ms = 0u;
        s_timers[i].cb           = 0;
        s_timers[i].ctx          = 0;
    }
    for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS; ++i) {
        s_jobs[i].used       = 0u;
        s_jobs[i].prio       = S5_SCHED_PRIO_NORMAL;
        s_jobs[i].owner_slot = -1;
        s_jobs[i].seq        = 0u;
        s_jobs[i].due_ms     = 0u;
        s_jobs[i].cb         = 0;
        s_jobs[i].ctx        = 0;
    }
    s_stats.active_timers = 0u;
    s_stats.pending_jobs  = 0u;
    s_stats.timers_fired  = 0u;
    s_stats.jobs_run      = 0u;
    s_stats.budget_yields = 0u;
    s_stats.last_tick_ms  = 0u;
}

void s5_sched_shutdown(void) {
    s5_mutex_lock(&s_sched_lock);
    for (uint32_t i = 0u; i < S5_SCHED_MAX_TIMERS; ++i) {
        s_timers[i].used    = 0u;
        s_timers[i].enabled = 0u;
        s_timers[i].cb      = 0;
    }
    for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS; ++i) {
        s_jobs[i].used = 0u;
        s_jobs[i].cb   = 0;
    }
    s_stats.active_timers = 0u;
    s_stats.pending_jobs  = 0u;
    s5_mutex_unlock(&s_sched_lock);
}

void s5_sched_shutdown_poweroff(void) {
    int got_lock = s5_mutex_trylock_bounded(&s_sched_lock, 1024u);
    for (uint32_t i = 0u; i < S5_SCHED_MAX_TIMERS; ++i) {
        s_timers[i].used    = 0u;
        s_timers[i].enabled = 0u;
        s_timers[i].cb      = 0;
    }
    for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS; ++i) {
        s_jobs[i].used = 0u;
        s_jobs[i].cb   = 0;
    }
    s_stats.active_timers = 0u;
    s_stats.pending_jobs  = 0u;
    if (got_lock)
        s5_mutex_unlock(&s_sched_lock);
}

void s5_sched_set_loading_owner(int32_t owner_slot) {
    s5_mutex_lock(&s_sched_lock);
    s_loading_owner = owner_slot;
    s5_mutex_unlock(&s_sched_lock);
}

uint32_t s5_sched_release_owner(int32_t owner_slot) {
    if (owner_slot < 0) return 0u;
    uint32_t removed = 0u;
    s5_mutex_lock(&s_sched_lock);
    for (uint32_t i = 0u; i < S5_SCHED_MAX_TIMERS; ++i) {
        if (s_timers[i].used && (int32_t)s_timers[i].owner_slot == owner_slot) {
            s_timers[i].used    = 0u;
            s_timers[i].enabled = 0u;
            s_timers[i].cb      = 0;
            if (s_stats.active_timers > 0u) s_stats.active_timers--;
            removed++;
        }
    }
    for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS; ++i) {
        if (s_jobs[i].used && (int32_t)s_jobs[i].owner_slot == owner_slot) {
            s_jobs[i].used = 0u;
            s_jobs[i].cb   = 0;
            if (s_stats.pending_jobs > 0u) s_stats.pending_jobs--;
            removed++;
        }
    }
    s5_mutex_unlock(&s_sched_lock);
    return removed;
}

S5SchedHandle s5_sched_add_timer(uint32_t interval_ms, s5_sched_timer_cb cb, void *ctx) {
    if (!cb) return S5_SCHED_INVALID_HANDLE;
    if (interval_ms == 0u) interval_ms = 10u;

    uint32_t base_ms = s5_sys_tick_ms();
    int8_t owner = sched_resolve_owner((const void *)(uintptr_t)cb);
    s5_mutex_lock(&s_sched_lock);
    if (base_ms == 0u) base_ms = s_stats.last_tick_ms;
    S5SchedHandle h = S5_SCHED_INVALID_HANDLE;
    for (uint32_t i = 0u; i < S5_SCHED_MAX_TIMERS; ++i) {
        if (!s_timers[i].used) {
            s_timers[i].used         = 1u;
            s_timers[i].enabled      = 1u;
            s_timers[i].owner_slot   = owner;
            s_timers[i].armed        = 1u;
            s_timers[i].interval_ms  = interval_ms;
            s_timers[i].last_fire_ms = base_ms;
            s_timers[i].cb           = cb;
            s_timers[i].ctx          = ctx;
            s_stats.active_timers++;
            h = (S5SchedHandle)i;
            break;
        }
    }
    s5_mutex_unlock(&s_sched_lock);
    return h;
}

int s5_sched_del_timer(S5SchedHandle h) {
    if (h < 0 || (uint32_t)h >= S5_SCHED_MAX_TIMERS)
        return S5_ERR_INVAL;
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    int8_t caller = sched_resolve_caller(caller_pc);
    s5_mutex_lock(&s_sched_lock);
    if (!s_timers[h].used) {
        s5_mutex_unlock(&s_sched_lock);
        return S5_ERR_INVAL;
    }
    if (caller >= 0 && s_timers[h].owner_slot != caller) {
        s5_mutex_unlock(&s_sched_lock);
        return S5_ERR_INVAL;
    }
    s_timers[h].used    = 0u;
    s_timers[h].enabled = 0u;
    s_timers[h].cb      = 0;
    if (s_stats.active_timers > 0u) s_stats.active_timers--;
    s5_mutex_unlock(&s_sched_lock);
    return S5_OK;
}

int s5_sched_set_timer_enabled(S5SchedHandle h, int enabled) {
    if (h < 0 || (uint32_t)h >= S5_SCHED_MAX_TIMERS)
        return S5_ERR_INVAL;
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    int8_t caller = sched_resolve_caller(caller_pc);
    uint32_t base_ms = s5_sys_tick_ms();
    s5_mutex_lock(&s_sched_lock);
    if (base_ms == 0u) base_ms = s_stats.last_tick_ms;
    if (!s_timers[h].used) {
        s5_mutex_unlock(&s_sched_lock);
        return S5_ERR_INVAL;
    }
    if (caller >= 0 && s_timers[h].owner_slot != caller) {
        s5_mutex_unlock(&s_sched_lock);
        return S5_ERR_INVAL;
    }
    s_timers[h].enabled = enabled ? 1u : 0u;
    if (enabled) {
        s_timers[h].armed        = 1u;
        s_timers[h].last_fire_ms = base_ms;
    }
    s5_mutex_unlock(&s_sched_lock);
    return S5_OK;
}

int s5_sched_post_deferred(uint32_t delay_ms, uint8_t prio, s5_sched_job_cb cb, void *ctx) {
    if (!cb) return S5_ERR_INVAL;
    if (prio > S5_SCHED_PRIO_LOW) prio = S5_SCHED_PRIO_LOW;

    uint32_t base_ms = s5_sys_tick_ms();
    int8_t owner = sched_resolve_owner((const void *)(uintptr_t)cb);
    s5_mutex_lock(&s_sched_lock);
    if (base_ms == 0u) base_ms = s_stats.last_tick_ms;

    int rc = S5_ERR_BUSY;
    for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS; ++i) {
        if (!s_jobs[i].used) {
            s_jobs[i].used       = 1u;
            s_jobs[i].prio       = prio;
            s_jobs[i].owner_slot = owner;
            s_jobs[i].seq        = s_job_seq++;
            s_jobs[i].due_ms     = base_ms + delay_ms;
            s_jobs[i].cb         = cb;
            s_jobs[i].ctx        = ctx;
            s_stats.pending_jobs++;
            rc = S5_OK;
            break;
        }
    }
    s5_mutex_unlock(&s_sched_lock);
    return rc;
}

uint32_t s5_sched_tick(uint32_t now_ms) {
    if (!s5_trylock_acquire(&s_tick_busy))
        return 0u;

    uint32_t start_hw = s5_sys_tick_ms();
    if (now_ms == 0u) now_ms = start_hw;
    s_stats.last_tick_ms = now_ms;

    uint32_t dispatched = 0u;

    /* 1. Fire ready periodic timers (snapshot & release lock so callbacks may re-enter safely) */
    for (uint32_t i = 0u; i < S5_SCHED_MAX_TIMERS; ++i) {
        s5_sched_timer_cb cb = 0;
        void *ctx = 0;
        int32_t cb_owner = S5_SCHED_ACTIVE_NONE;
        s5_mutex_lock(&s_sched_lock);
        S5SchedTimerSlot *t = &s_timers[i];
        if (t->used && t->enabled && t->cb) {
            if (!t->armed) {
                t->armed = 1u;
                t->last_fire_ms = now_ms;
            } else if ((uint32_t)(now_ms - t->last_fire_ms) >= t->interval_ms) {
                t->last_fire_ms = now_ms;
                cb       = t->cb;
                ctx      = t->ctx;
                cb_owner = (int32_t)t->owner_slot;
                s_stats.timers_fired++;
            }
        }
        s5_mutex_unlock(&s_sched_lock);

        if (cb) {
            __atomic_store_n(&s_active_owner, cb_owner, __ATOMIC_RELEASE);
            (void)s5_atomic_fetch_add_u32(&s_cb_depth, 1u);
            s5_sync_dmb();
            cb(ctx, now_ms);
            s5_sync_dmb();
            (void)s5_atomic_fetch_add_u32(&s_cb_depth, 0xFFFFFFFFu);
            __atomic_store_n(&s_active_owner, S5_SCHED_ACTIVE_NONE, __ATOMIC_RELEASE);
            dispatched++;
        }
    }

    /* 2. Drain ready deferred jobs in (prio, FIFO seq) order within hard S5_SCHED_BUDGET_MS */
    for (;;) {
        int32_t best_idx = -1;
        uint8_t best_prio = 0xFFu;
        uint32_t best_seq = 0xFFFFFFFFu;
        s5_sched_job_cb cb = 0;
        void *ctx = 0;
        int32_t cb_owner = S5_SCHED_ACTIVE_NONE;

        s5_mutex_lock(&s_sched_lock);
        for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS; ++i) {
            S5SchedJobSlot *j = &s_jobs[i];
            if (!j->used || !j->cb) continue;
            if (time_diff_ms(now_ms, j->due_ms) < 0) continue;
            if (j->prio < best_prio ||
                (j->prio == best_prio && (int32_t)(j->seq - best_seq) < 0)) {
                best_idx  = (int32_t)i;
                best_prio = j->prio;
                best_seq  = j->seq;
            }
        }
        if (best_idx >= 0) {
            cb       = s_jobs[best_idx].cb;
            ctx      = s_jobs[best_idx].ctx;
            cb_owner = (int32_t)s_jobs[best_idx].owner_slot;
            s_jobs[best_idx].used = 0u;
            s_jobs[best_idx].cb   = 0;
            if (s_stats.pending_jobs > 0u) s_stats.pending_jobs--;
            s_stats.jobs_run++;
        }
        s5_mutex_unlock(&s_sched_lock);

        if (!cb)
            break;

        __atomic_store_n(&s_active_owner, cb_owner, __ATOMIC_RELEASE);
        (void)s5_atomic_fetch_add_u32(&s_cb_depth, 1u);
        s5_sync_dmb();
        cb(ctx);
        s5_sync_dmb();
        (void)s5_atomic_fetch_add_u32(&s_cb_depth, 0xFFFFFFFFu);
        __atomic_store_n(&s_active_owner, S5_SCHED_ACTIVE_NONE, __ATOMIC_RELEASE);
        dispatched++;

        /* Check hard per-heartbeat time slice budget (<= 4 ms) */
        uint32_t cur_hw = s5_sys_tick_ms();
        if (cur_hw != 0u && start_hw != 0u && (uint32_t)(cur_hw - start_hw) >= S5_SCHED_BUDGET_MS) {
            if (s_stats.pending_jobs > 0u)
                s_stats.budget_yields++;
            break;
        }
    }

    s5_trylock_release(&s_tick_busy);
    return dispatched;
}

void s5_sched_get_stats(S5SchedStats *out_stats) {
    if (!out_stats) return;
    s5_mutex_lock(&s_sched_lock);
    *out_stats = s_stats;
    s5_mutex_unlock(&s_sched_lock);
}
