#ifndef S5_SCHED_ABI_H
#define S5_SCHED_ABI_H

#include <stdint.h>

/* ============================================================================
 * Luminol Unified Cooperative Scheduler & Deferred-Work Service (s5_sched)
 *
 * Centralizes all periodic work & post-boot deferred initialization onto Core's
 * single uiTSK ~100 Hz heartbeat (0x06475E62), replacing scattered plugin
 * heartbeat hooks with:
 *   1. Periodic Timers        (owner-tracked, auto-reclaimed on hot-unload)
 *   2. Budgeted Deferred Jobs (priority-ordered, hard <= 4 ms/tick budget)
 * ============================================================================ */

typedef int32_t S5SchedHandle;
#define S5_SCHED_INVALID_HANDLE  ((S5SchedHandle)-1)

#define S5_SCHED_MAX_TIMERS      24u
#define S5_SCHED_MAX_JOBS        32u
#define S5_SCHED_BUDGET_MS       4u

#define S5_SCHED_PRIO_HIGH       0u
#define S5_SCHED_PRIO_NORMAL     1u
#define S5_SCHED_PRIO_LOW        2u

typedef void (*s5_sched_timer_cb)(void *ctx, uint32_t now_ms);
typedef void (*s5_sched_job_cb)(void *ctx);

typedef struct {
    uint32_t active_timers;
    uint32_t pending_jobs;
    uint32_t timers_fired;
    uint32_t jobs_run;
    uint32_t budget_yields;
    uint32_t last_tick_ms;
} S5SchedStats;

void          s5_sched_init(void);
void          s5_sched_shutdown(void);
void          s5_sched_shutdown_poweroff(void);
void          s5_sched_set_loading_owner(int32_t owner_slot);
uint32_t      s5_sched_release_owner(int32_t owner_slot);

S5SchedHandle s5_sched_add_timer(uint32_t interval_ms, s5_sched_timer_cb cb, void *ctx);
int           s5_sched_del_timer(S5SchedHandle h);
int           s5_sched_set_timer_enabled(S5SchedHandle h, int enabled);

int           s5_sched_post_deferred(uint32_t delay_ms, uint8_t prio, s5_sched_job_cb cb, void *ctx);

/* Drive timers + budgeted deferred jobs from Core's single uiTSK heartbeat */
uint32_t      s5_sched_tick(uint32_t now_ms);
int           s5_sched_is_busy(void);
int           s5_sched_is_owner_busy(int32_t owner_slot);
void          s5_sched_get_stats(S5SchedStats *out_stats);

#endif /* S5_SCHED_ABI_H */
