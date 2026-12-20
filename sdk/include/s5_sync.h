#ifndef S5_SYNC_H
#define S5_SYNC_H

#include <stdint.h>

/* ============================================================================
 * Luminol Unified Concurrency & Synchronization Primitives (s5_sync.h)
 *
 * Replaces fragmented unbounded `yield` spinlocks across Core & plugins with
 * context-aware primitives safe under uITRON strict-priority preemptive RTOS:
 *
 *   1. S5TaskMutex   : Task-context mutual exclusion. Short spin (<= 64 yields)
 *                      followed by RTOS dly_tsk(1) backoff to prevent single-core
 *                      priority-inversion livelock. NEVER call from ISR!
 *   2. S5IrqSpinlock : Ultra-short critical sections (< 20 us), safe in BOTH
 *                      task and ISR context across SMP cores. Disables local IRQ
 *                      before taking the atomic lock and restores CPSR on unlock.
 *   3. S5TryLock     : Non-blocking reentrancy guard (never spins or sleeps).
 * ============================================================================ */

#ifndef S5_HOST_TEST
#include "s5_fw_api.h"
#endif

typedef struct {
    volatile uint32_t locked;
} S5TaskMutex;

typedef struct {
    volatile uint32_t locked;
} S5IrqSpinlock;

typedef struct {
    volatile uint32_t busy;
} S5TryLock;

#define S5_TASK_MUTEX_INIT   { 0u }
#define S5_IRQ_SPINLOCK_INIT { 0u }
#define S5_TRYLOCK_INIT      { 0u }

static inline void s5_sync_dmb(void) {
#ifndef S5_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
}

/* --- 1. S5TaskMutex (Task context ONLY; backoff prevents priority-inversion livelock) --- */
static inline void s5_mutex_init(S5TaskMutex *m) {
    if (m) m->locked = 0u;
}

static inline void s5_mutex_lock(S5TaskMutex *m) {
#ifndef S5_HOST_TEST
    uint32_t spins = 0u;
    while (__sync_lock_test_and_set(&m->locked, 1u) != 0u) {
        if (++spins >= 64u) {
            spins = 0u;
            (void)s5_fw_rtos_dly_tsk(1u);
        } else {
            __asm__ volatile("yield" ::: "memory");
        }
    }
    s5_sync_dmb();
#else
    /* Non-recursive mutex self-deadlock detector in host unit tests */
    if (m) {
        if (m->locked != 0u)
            __builtin_trap();
        m->locked = 1u;
    }
#endif
}

static inline int s5_mutex_trylock_bounded(S5TaskMutex *m, uint32_t max_spins) {
#ifndef S5_HOST_TEST
    for (uint32_t i = 0u; i <= max_spins; ++i) {
        if (__sync_lock_test_and_set(&m->locked, 1u) == 0u) {
            s5_sync_dmb();
            return 1;
        }
        __asm__ volatile("yield" ::: "memory");
    }
    return 0;
#else
    (void)max_spins;
    if (!m || m->locked != 0u)
        return 0;
    m->locked = 1u;
    return 1;
#endif
}

static inline void s5_mutex_unlock(S5TaskMutex *m) {
#ifndef S5_HOST_TEST
    s5_sync_dmb();
    __sync_lock_release(&m->locked);
#else
    if (m) m->locked = 0u;
#endif
}

/* --- 2. S5IrqSpinlock (ISR-safe + SMP-safe; keep critical section < 20 us!) --- */
static inline void s5_irq_lock_init(S5IrqSpinlock *l) {
    if (l) l->locked = 0u;
}

static inline uint32_t s5_irq_lock_acquire(S5IrqSpinlock *l) {
#ifndef S5_HOST_TEST
    uint32_t cpsr = 0u;
    __asm__ volatile(
        "mrs %0, cpsr\n\t"
        "cpsid i"
        : "=r"(cpsr) :: "memory");
    while (__sync_lock_test_and_set(&l->locked, 1u) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
    s5_sync_dmb();
    return cpsr;
#else
    (void)l;
    return 0u;
#endif
}

static inline void s5_irq_lock_release(S5IrqSpinlock *l, uint32_t saved_cpsr) {
#ifndef S5_HOST_TEST
    s5_sync_dmb();
    __sync_lock_release(&l->locked);
    if ((saved_cpsr & 0x80u) == 0u) {
        __asm__ volatile("cpsie i" ::: "memory");
    }
#else
    (void)l;
    (void)saved_cpsr;
#endif
}

/* --- 3. S5TryLock (Non-blocking reentrancy guard) --- */
static inline void s5_trylock_init(S5TryLock *t) {
    if (t) t->busy = 0u;
}

static inline int s5_trylock_acquire(S5TryLock *t) {
    if (__sync_lock_test_and_set(&t->busy, 1u) != 0u)
        return 0;
    s5_sync_dmb();
    return 1;
}

static inline void s5_trylock_release(S5TryLock *t) {
    s5_sync_dmb();
    __sync_lock_release(&t->busy);
}

#endif /* S5_SYNC_H */
