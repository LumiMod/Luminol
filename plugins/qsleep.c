/* Quick Sleep Plugin: qsleep.s5p (strict FAT32 8.3, Core s5_pwr API)
 *
 * One-press physical key (default: DISP in Live View, rebindable in Luminol
 * Global Key Mapping) to enter Panasonic DC-S5 native Sleep Mode (dram_sleep)
 * or soft screen/LiveView standby, with native half-press shutter (S1) wake
 * and Core EVF eye-sensor standby wake suppression!
 *
 * Built strictly on Core S5SysSvc v4+ Power API (pwr_sleep / pwr_wake_standby /
 * pwr_get_state) — ZERO hardcoded firmware addresses, ZERO raw hooks, ZERO
 * runtime prologue fingerprints!
 *
 * Luminol Submenu ("一键休眠" / "Quick Sleep"):
 *   - 一键休眠 / Quick Sleep : 关 (Off) / 开 (On, default, KV-persisted)
 *   - 触发方式 / Trigger     : 短按 (Short Press, default) / 长按 (0.5s Long Press)
 *   - 休眠模式 / Sleep Mode  :
 *       0 = 立即真休眠 (S5_PWR_MODE_SLEEP_IMM -> 0x06844BEE -> dram_sleep)
 *       1 = 5秒延迟休眠 (S5_PWR_MODE_SLEEP_5S -> 0x06844F66 -> 5s countdown)
 *       2 = 仅关屏待机 (S5_PWR_MODE_STANDBY   -> screen + LiveView standby)
 *   - 当前状态 / Status      : Read-only active key binding & standby readiness snapshot
 *   - 立即休眠 / Sleep Now   : Manual one-shot action from inside Luminol menu
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_QSLP                 0x504C5351u /* "QSLP" */
#define QSLEEP_DIAG_MAGIC           0x504C5351u /* "QSLP" */

/* ========================= Bilingual Translations (EN / ZH, sorted for O(log N)) ========================= */
static const S5TrEntry k_qsleep_tr[] = {
    TRANSLATION("qs.act",     S5_LANG_EN, "Quick Sleep"),
    TRANSLATION("qs.act",     S5_LANG_ZH, "一键休眠"),
    TRANSLATION("qs.en",      S5_LANG_EN, "Quick Sleep Key"),
    TRANSLATION("qs.en",      S5_LANG_ZH, "一键休眠开关"),
    TRANSLATION("qs.m0",      S5_LANG_EN, "Instant Sleep"),
    TRANSLATION("qs.m0",      S5_LANG_ZH, "立即真休眠"),
    TRANSLATION("qs.m1",      S5_LANG_EN, "5s Delay Sleep"),
    TRANSLATION("qs.m1",      S5_LANG_ZH, "5秒延迟休眠"),
    TRANSLATION("qs.m2",      S5_LANG_EN, "Screen Standby"),
    TRANSLATION("qs.m2",      S5_LANG_ZH, "仅关屏待机"),
    TRANSLATION("qs.mode",    S5_LANG_EN, "Sleep Mode"),
    TRANSLATION("qs.mode",    S5_LANG_ZH, "休眠模式"),
    TRANSLATION("qs.now",     S5_LANG_EN, "Sleep Now"),
    TRANSLATION("qs.now",     S5_LANG_ZH, "立即测试休眠"),
    TRANSLATION("qs.off",     S5_LANG_EN, "Off"),
    TRANSLATION("qs.off",     S5_LANG_ZH, "已关闭"),
    TRANSLATION("qs.ready",   S5_LANG_EN, "Ready"),
    TRANSLATION("qs.ready",   S5_LANG_ZH, "就绪"),
    TRANSLATION("qs.st",      S5_LANG_EN, "Binding / Status"),
    TRANSLATION("qs.st",      S5_LANG_ZH, "绑定按键与状态"),
    TRANSLATION("qs.stby",    S5_LANG_EN, "Standby"),
    TRANSLATION("qs.stby",    S5_LANG_ZH, "待机中"),
    TRANSLATION("qs.t_blk",   S5_LANG_EN, "Sleep blocked (Rec / USB / Busy)"),
    TRANSLATION("qs.t_blk",   S5_LANG_ZH, "当前状态无法休眠 (录像/USB/忙)"),
    TRANSLATION("qs.t_busy",  S5_LANG_EN, "Camera busy, sleep skipped"),
    TRANSLATION("qs.t_busy",  S5_LANG_ZH, "相机忙碌，已跳过休眠"),
    TRANSLATION("qs.t_off",   S5_LANG_EN, "Quick Sleep: Off"),
    TRANSLATION("qs.t_off",   S5_LANG_ZH, "一键休眠：已关闭"),
    TRANSLATION("qs.t_on",    S5_LANG_EN, "Quick Sleep: On (Half-shutter wakes)"),
    TRANSLATION("qs.t_on",    S5_LANG_ZH, "一键休眠：已开启 (半按快门唤醒)"),
    TRANSLATION("qs.tab",     S5_LANG_EN, "Quick Sleep"),
    TRANSLATION("qs.tab",     S5_LANG_ZH, "一键休眠"),
    TRANSLATION("qs.tr0",     S5_LANG_EN, "Short Press"),
    TRANSLATION("qs.tr0",     S5_LANG_ZH, "短按"),
    TRANSLATION("qs.tr1",     S5_LANG_EN, "Long Press (0.5s)"),
    TRANSLATION("qs.tr1",     S5_LANG_ZH, "长按 (0.5秒)"),
    TRANSLATION("qs.trig",    S5_LANG_EN, "Key Trigger"),
    TRANSLATION("qs.trig",    S5_LANG_ZH, "按键触发方式"),
    TRANSLATION("qs.unbound", S5_LANG_EN, "Unbound"),
    TRANSLATION("qs.unbound", S5_LANG_ZH, "未绑定"),
};

/* Config enums & timing constants */
#define QSLEEP_TRIG_SHORT           0
#define QSLEEP_TRIG_LONG            1
#define QSLEEP_TRIG_COUNT           2u

#define QSLEEP_MODE_IMMEDIATE       0 /* S5_PWR_MODE_SLEEP_IMM */
#define QSLEEP_MODE_DELAY_5S        1 /* S5_PWR_MODE_SLEEP_5S  */
#define QSLEEP_MODE_STANDBY         2 /* S5_PWR_MODE_STANDBY   */
#define QSLEEP_MODE_COUNT           3u

#define QSLEEP_LONG_PRESS_MS        500u
#define QSLEEP_DEBOUNCE_MS          400u
#define QSLEEP_RELEASE_SETTLE_MS    20u
#define QSLEEP_WAIT_REL_MAX_MS      5000u
#define QSLEEP_MANUAL_CLOSE_MS      150u

/* Diagnostic result codes (for ring-log & QEMU inspection) */
#define QSLEEP_RC_IDLE              0u
#define QSLEEP_RC_SLEEP_IMM         1u
#define QSLEEP_RC_SLEEP_5S          2u
#define QSLEEP_RC_STANDBY           3u
#define QSLEEP_RC_SKIP_DISABLED     4u
#define QSLEEP_RC_SKIP_UI_OPEN      5u
#define QSLEEP_RC_SKIP_NOT_LV       6u
#define QSLEEP_RC_SKIP_POFF         7u
#define QSLEEP_RC_SKIP_ALREADY      8u
#define QSLEEP_RC_SKIP_BUSY         9u
#define QSLEEP_RC_SKIP_GATE         10u

typedef struct {
    uint32_t magic;          /* QSLEEP_DIAG_MAGIC ("QSLP") */
    uint32_t press_count;    /* Matched key action triggers */
    uint32_t exec_attempts;  /* Deferred sleep job invocations */
    uint32_t sleep_ok_count; /* Successful sleep/standby entries */
    uint32_t last_rc;        /* QSLEEP_RC_* */
    uint32_t last_mode;      /* QSLEEP_MODE_* */
    uint32_t last_pwr_rc;    /* Last return code from Core s_sys->pwr_sleep() */
    uint32_t last_eco_state; /* Last observed S5PwrState::eco_state */
} QsleepDiagState;

_Static_assert(sizeof(QsleepDiagState) == 32u, "QsleepDiagState ABI size mismatch");

/* ========================= Plugin State (< 128 B .bss) ========================= */
static const S5SysSvc   *s_sys          = 0;
static const S5SchedSvc *s_sched        = 0;
static const S5UiSvc    *s_ui           = 0;
static const S5KeySvc   *s_key          = 0;

static S5KeyHandle       s_act_h        = S5_KEY_INVALID_HANDLE;

static volatile uint8_t  s_enabled      = 1u; /* Default ON: press DISP in LiveView -> sleep */
static volatile uint8_t  s_trigger      = (uint8_t)QSLEEP_TRIG_SHORT;
static volatile uint8_t  s_mode         = (uint8_t)QSLEEP_MODE_IMMEDIATE;
static volatile uint8_t  s_config_ready = 0u;
static volatile uint8_t  s_deinit       = 0u;
static volatile uint8_t  s_job_pending  = 0u;
static volatile uint8_t  s_wait_rel     = 0u;
static volatile uint8_t  s_swallow_rel  = 0u;
static volatile uint8_t  s_manual_test  = 0u;
static volatile uint8_t  s_soft_standby = 0u;
static volatile uint8_t  s_has_trig     = 0u;
static volatile uint32_t s_last_trig_ms = 0u;
static volatile uint32_t s_wait_rel_ms  = 0u;

/* Exported in .bss for QEMU / DevLink telemetry inspection */
QsleepDiagState g_qsleep_diag;

static const char *const QSLEEP_TRIG_LABELS[QSLEEP_TRIG_COUNT] = {
    "qs.tr0",
    "qs.tr1",
};

static const char *const QSLEEP_MODE_LABELS[QSLEEP_MODE_COUNT] = {
    "qs.m0",
    "qs.m1",
    "qs.m2",
};

static void qsleep_log_rc(uint32_t rc, uint32_t mode, int pwr_rc, uint32_t eco_st) {
    S5_SYS_LOG_BLOCK(s_sys, {
        char buf[80];
        uint32_t pos = 0u;
        buf[0] = '\0';
        s5_str_append(buf, &pos, sizeof(buf), "[qsleep] rc=");
        s5_str_append_u32(buf, &pos, sizeof(buf), rc);
        s5_str_append(buf, &pos, sizeof(buf), " mode=");
        s5_str_append_u32(buf, &pos, sizeof(buf), mode);
        s5_str_append(buf, &pos, sizeof(buf), " pwr=");
        if (pwr_rc < 0) {
            s5_str_append(buf, &pos, sizeof(buf), "-");
            s5_str_append_u32(buf, &pos, sizeof(buf), (uint32_t)(-pwr_rc));
        } else {
            s5_str_append_u32(buf, &pos, sizeof(buf), (uint32_t)pwr_rc);
        }
        s5_str_append(buf, &pos, sizeof(buf), " eco=");
        s5_str_append_u32(buf, &pos, sizeof(buf), eco_st);
        s5_str_append(buf, &pos, sizeof(buf), "\n");
        S5_SYS_LOG(s_sys, buf);
    });
}

/* ========================= Deferred Sleep Execution (uiTSK top-level) ========================= */

static void qsleep_exec_job(void *ctx) {
    (void)ctx;
    __asm__ volatile("dmb sy" ::: "memory");
    s_job_pending = 0u;

    uint8_t manual = s_manual_test;
    s_manual_test  = 0u;

    if (s_deinit || !s_sys || !s_sys->pwr_sleep || !s_sys->pwr_get_state)
        return;

    uint32_t mode = (uint32_t)s_mode;
    S5PwrState pst = { 0u, 0u, 0u, 0u };
    (void)s_sys->pwr_get_state(&pst);

    g_qsleep_diag.exec_attempts++;
    g_qsleep_diag.last_mode      = mode;
    g_qsleep_diag.last_eco_state = (uint32_t)pst.eco_state;
    g_qsleep_diag.last_pwr_rc    = 0u;

    if (!manual && !s_enabled) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_DISABLED;
        qsleep_log_rc(QSLEEP_RC_SKIP_DISABLED, mode, 0, (uint32_t)pst.eco_state);
        return;
    }

    uint32_t pwr_mode = (mode == QSLEEP_MODE_IMMEDIATE) ? S5_PWR_MODE_SLEEP_IMM
                      : (mode == QSLEEP_MODE_DELAY_5S)  ? S5_PWR_MODE_SLEEP_5S
                                                        : S5_PWR_MODE_STANDBY;
    int prc = s_sys->pwr_sleep(pwr_mode, 0u);
    g_qsleep_diag.last_pwr_rc = (uint32_t)prc;

    if (prc == S5_PWR_OK) {
        uint32_t ok_rc = (mode == QSLEEP_MODE_IMMEDIATE) ? QSLEEP_RC_SLEEP_IMM
                       : (mode == QSLEEP_MODE_DELAY_5S)  ? QSLEEP_RC_SLEEP_5S
                                                         : QSLEEP_RC_STANDBY;
        if (mode == QSLEEP_MODE_STANDBY)
            s_soft_standby = 1u;
        g_qsleep_diag.sleep_ok_count++;
        g_qsleep_diag.last_rc = ok_rc;
        qsleep_log_rc(ok_rc, mode, prc, (uint32_t)pst.eco_state);
        return;
    }

    uint32_t map_rc = QSLEEP_RC_SKIP_GATE;
    if (prc == S5_PWR_ERR_UI_OPEN)      map_rc = QSLEEP_RC_SKIP_UI_OPEN;
    else if (prc == S5_PWR_ERR_NOT_LV)  map_rc = QSLEEP_RC_SKIP_NOT_LV;
    else if (prc == S5_PWR_ERR_POFF)    map_rc = QSLEEP_RC_SKIP_POFF;
    else if (prc == S5_PWR_ERR_ALREADY) map_rc = QSLEEP_RC_SKIP_ALREADY;
    else if (prc == S5_PWR_ERR_BUSY) {
        map_rc = QSLEEP_RC_SKIP_BUSY;
        if (s_ui) s_ui->toast("qs.t_busy", 1200u);
    } else if (prc == S5_PWR_ERR_BLOCKED) {
        map_rc = QSLEEP_RC_SKIP_GATE;
        if (s_ui) s_ui->toast("qs.t_blk", 1500u);
    }
    g_qsleep_diag.last_rc = map_rc;
    qsleep_log_rc(map_rc, mode, prc, (uint32_t)pst.eco_state);
}

static int qsleep_schedule_exec(uint32_t delay_ms, uint8_t manual) {
    if (!s_sched || s_deinit)
        return 0;
    if (!__sync_bool_compare_and_swap(&s_job_pending, 0u, 1u))
        return 0;
    s_manual_test = manual;
    if (s_sched->post_deferred(delay_ms, S5_SCHED_PRIO_HIGH, qsleep_exec_job, 0) < 0) {
        s_manual_test = 0u;
        s_job_pending = 0u;
        return 0;
    }
    return 1;
}

/* ========================= Physical Key Action Handler ========================= */

static int qsleep_on_action(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (!ev || s_deinit || !s_enabled)
        return S5_KEY_PASS;
    if (s_ui && s_ui->is_open())
        return S5_KEY_PASS;
    if ((ev->screen_mask & S5_KEY_SCOPE_LIVEVIEW) == 0u)
        return S5_KEY_PASS;

    /* Clear soft-standby latch if native S1/key wake already exited standby */
    if (s_soft_standby && s_sys && s_sys->pwr_get_state) {
        S5PwrState pst = { 0u, 0u, 0u, 0u };
        if (s_sys->pwr_get_state(&pst) == S5_PWR_OK && !pst.in_standby)
            s_soft_standby = 0u;
    }

    uint32_t flags = ev->ev_flags;
    uint32_t trig  = (uint32_t)s_trigger;
    uint32_t mode  = (uint32_t)s_mode;
    uint32_t now   = s_sys ? s_sys->tick_ms() : 0u;

    if (trig == QSLEEP_TRIG_SHORT) {
        if ((flags & S5_KEY_EV_PRESS) != 0u) {
            if (s_has_trig && (uint32_t)(now - s_last_trig_ms) < QSLEEP_DEBOUNCE_MS) {
                s_swallow_rel = 1u;
                return S5_KEY_CONSUME;
            }
            s_has_trig     = 1u;
            s_last_trig_ms = now;
            g_qsleep_diag.press_count++;

            if (mode == QSLEEP_MODE_IMMEDIATE) {
                s_wait_rel    = 0u;
                s_swallow_rel = 1u;
                (void)qsleep_schedule_exec(0u, 0u);
            } else {
                /* Wait for key release so lifting DISP cannot trigger 0x06642FFE -> 0x06844DD4 */
                s_wait_rel    = 1u;
                s_wait_rel_ms = now;
                s_swallow_rel = 0u;
            }
            return S5_KEY_CONSUME;
        }
        if ((flags & S5_KEY_EV_RELEASE) != 0u) {
            if (s_wait_rel) {
                s_wait_rel = 0u;
                if ((uint32_t)(now - s_wait_rel_ms) < QSLEEP_WAIT_REL_MAX_MS)
                    (void)qsleep_schedule_exec(QSLEEP_RELEASE_SETTLE_MS, 0u);
                return S5_KEY_CONSUME;
            }
            if (s_swallow_rel) {
                s_swallow_rel = 0u;
                return S5_KEY_CONSUME;
            }
        }
        return S5_KEY_PASS;
    }

    /* Long-Press mode: allow normal short tap to pass through to native DISP! */
    if ((flags & S5_KEY_EV_PRESS) != 0u) {
        s_wait_rel    = 0u;
        s_swallow_rel = 0u;
        return S5_KEY_PASS;
    }
    if ((flags & S5_KEY_EV_LONG_PRESS) != 0u) {
        if (s_has_trig && (uint32_t)(now - s_last_trig_ms) < QSLEEP_DEBOUNCE_MS) {
            s_swallow_rel = 1u;
            return S5_KEY_CONSUME;
        }
        s_has_trig     = 1u;
        s_last_trig_ms = now;
        g_qsleep_diag.press_count++;

        if (mode == QSLEEP_MODE_IMMEDIATE) {
            s_wait_rel    = 0u;
            s_swallow_rel = 1u;
            (void)qsleep_schedule_exec(0u, 0u);
        } else {
            s_wait_rel    = 1u;
            s_wait_rel_ms = now;
            s_swallow_rel = 0u;
        }
        return S5_KEY_CONSUME;
    }
    if ((flags & S5_KEY_EV_RELEASE) != 0u) {
        if (s_wait_rel) {
            s_wait_rel = 0u;
            if ((uint32_t)(now - s_wait_rel_ms) < QSLEEP_WAIT_REL_MAX_MS)
                (void)qsleep_schedule_exec(QSLEEP_RELEASE_SETTLE_MS, 0u);
            return S5_KEY_CONSUME;
        }
        if (s_swallow_rel) {
            s_swallow_rel = 0u;
            return S5_KEY_CONSUME;
        }
    }
    return S5_KEY_PASS;
}

/* ========================= Luminol Declarative UI Callbacks ========================= */

static int32_t qsleep_get_enabled(void *ctx) {
    (void)ctx;
    return (int32_t)s_enabled;
}

static void qsleep_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    uint8_t next = v ? 1u : 0u;
    int changed  = (s_enabled != next) ? 1 : 0;
    s_enabled     = next;
    s_wait_rel    = 0u;
    s_swallow_rel = 0u;
    if (s_ui && s_config_ready && s_ui->is_open()) {
        s_ui->invalidate();
        if (changed)
            s_ui->toast(next ? "qs.t_on" : "qs.t_off", 1400u);
    }
}

static int32_t qsleep_get_trigger(void *ctx) {
    (void)ctx;
    return (int32_t)s_trigger;
}

static void qsleep_set_trigger(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0 || v >= (int32_t)QSLEEP_TRIG_COUNT)
        v = QSLEEP_TRIG_SHORT;
    s_trigger     = (uint8_t)v;
    s_wait_rel    = 0u;
    s_swallow_rel = 0u;
    if (s_ui && s_config_ready && s_ui->is_open())
        s_ui->invalidate();
}

static int32_t qsleep_get_mode(void *ctx) {
    (void)ctx;
    return (int32_t)s_mode;
}

static void qsleep_set_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0 || v >= (int32_t)QSLEEP_MODE_COUNT)
        v = QSLEEP_MODE_IMMEDIATE;
    s_mode = (uint8_t)v;
    if (s_ui && s_config_ready && s_ui->is_open())
        s_ui->invalidate();
}

static void qsleep_fmt_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    if (!buf || max_len < 4u)
        return;
    uint32_t pos = 0u;
    buf[0] = '\0';

    if (!s_enabled) {
        s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, "qs.off"));
        return;
    }

    const char *key_label = S5_UI_TR(s_ui, "qs.unbound");
    if (s_key && s_act_h >= 0) {
        S5KeyBindingInfo binfo;
        if (s_key->action_get_binding(s_act_h, &binfo) == 0 && binfo.key_id != 0u) {
            const S5KeyDesc *desc = s_key->get_desc(binfo.key_id);
            if (desc && desc->label && desc->label[0])
                key_label = desc->label;
        }
    }

    s5_str_append(buf, &pos, max_len, key_label);
    s5_str_append(buf, &pos, max_len, " · ");
    S5PwrState pst = { 0u, 0u, 0u, 0u };
    if (s_sys && s_sys->pwr_get_state && s_sys->pwr_get_state(&pst) == S5_PWR_OK && pst.in_standby)
        s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, "qs.stby"));
    else
        s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, "qs.ready"));
}

static void qsleep_on_manual_sleep(void *ctx) {
    (void)ctx;
    if (s_deinit)
        return;
    if (s_ui && s_ui->is_open())
        s_ui->close(1);
    (void)qsleep_schedule_exec(QSLEEP_MANUAL_CLOSE_MS, 1u);
}

/* ========================= Plugin Lifecycle (Native ABI v3) ========================= */

static int qsleep_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   4u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_key   = (const S5KeySvc   *)ctx->query_service(S5_SVC_KEY,   1u);
    if (!s_sys || !s_sched || !s_ui || !s_key ||
        s_sys->struct_size < (uint32_t)(offsetof(S5SysSvc, pwr_get_state) + sizeof(s_sys->pwr_get_state)) ||
        !s_sys->pwr_sleep || !s_sys->pwr_wake_standby || !s_sys->pwr_get_state)
        return -2;

    (void)S5_UI_REG_TR(s_ui, k_qsleep_tr);

    s_act_h        = S5_KEY_INVALID_HANDLE;
    s_enabled      = 1u;
    s_trigger      = (uint8_t)QSLEEP_TRIG_SHORT;
    s_mode         = (uint8_t)QSLEEP_MODE_IMMEDIATE;
    s_config_ready = 0u;
    s_deinit       = 0u;
    s_job_pending  = 0u;
    s_wait_rel     = 0u;
    s_swallow_rel  = 0u;
    s_manual_test  = 0u;
    s_soft_standby = 0u;
    s_has_trig     = 0u;
    s_last_trig_ms = 0u;
    s_wait_rel_ms  = 0u;

    uint8_t *dp = (uint8_t *)&g_qsleep_diag;
    for (uint32_t i = 0u; i < sizeof(g_qsleep_diag); ++i)
        dp[i] = 0u;
    g_qsleep_diag.magic = QSLEEP_DIAG_MAGIC;

    S5UiHandle l1 = s_ui->add_l1_tab("qs.tab", FOURCC_QSLP);
    if (l1 < 0)
        return -10;

    static const S5UiItemSpec items[5] = {
        {
            .plugin_fourcc = FOURCC_QSLP,
            .item_id       = 1u,
            .kind          = S5_UI_TOGGLE,
            .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "qs.en",
            .get_val       = qsleep_get_enabled,
            .set_val       = qsleep_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_QSLP,
            .item_id       = 2u,
            .kind          = S5_UI_ENUM,
            .flags         = S5_UI_FLAG_PERSIST,
            .label         = "qs.trig",
            .enum_labels   = QSLEEP_TRIG_LABELS,
            .enum_count    = QSLEEP_TRIG_COUNT,
            .get_val       = qsleep_get_trigger,
            .set_val       = qsleep_set_trigger,
        },
        {
            .plugin_fourcc = FOURCC_QSLP,
            .item_id       = 3u,
            .kind          = S5_UI_ENUM,
            .flags         = S5_UI_FLAG_PERSIST,
            .label         = "qs.mode",
            .enum_labels   = QSLEEP_MODE_LABELS,
            .enum_count    = QSLEEP_MODE_COUNT,
            .get_val       = qsleep_get_mode,
            .set_val       = qsleep_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_QSLP,
            .item_id       = 4u,
            .kind          = S5_UI_INFO,
            .flags         = S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "qs.st",
            .get_val       = qsleep_get_enabled,
            .format_val    = qsleep_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_QSLP,
            .item_id       = 5u,
            .kind          = S5_UI_ACTION,
            .flags         = S5_UI_FLAG_NONE,
            .label         = "qs.now",
            .on_action     = qsleep_on_manual_sleep,
        },
    };

    for (uint32_t i = 0u; i < 5u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11 - (int)i;
    }

    static const S5KeyActionSpec act_spec = {
        .plugin_fourcc   = FOURCC_QSLP,
        .action_id       = 1u,
        .long_press_ms   = QSLEEP_LONG_PRESS_MS,
        .label           = "qs.act",
        .default_key_id  = S5_KEY_ID_DISP,
        .default_hold_id = 0u,
        .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask         = S5_KEY_EV_PRESS | S5_KEY_EV_RELEASE | S5_KEY_EV_LONG_PRESS,
        .priority        = 20,
        .ctx             = 0,
        .on_action       = qsleep_on_action,
    };
    s_act_h = s_key->register_action(&act_spec);
    if (s_act_h < 0)
        return -20;

    s_sys->trace_push('Q');
    S5_SYS_LOG(s_sys, "[qsleep] Quick Sleep plugin ready (Core s5_pwr API, DISP -> Sleep)\n");
    return 0;
}

static void qsleep_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    __asm__ volatile("dmb sy" ::: "memory");
    s_config_ready = 1u;
    __asm__ volatile("dmb sy" ::: "memory");
}

static void qsleep_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinit      = 1u;
    s_job_pending = 0u;
    s_wait_rel    = 0u;
    s_swallow_rel = 0u;
    s_manual_test = 0u;
    __asm__ volatile("dmb sy" ::: "memory");

    if (reason == S5_DEINIT_UNLOAD) {
        if (s_key && s_act_h >= 0) {
            (void)s_key->unregister_action(s_act_h);
            s_act_h = S5_KEY_INVALID_HANDLE;
        }
        /* If hot-unloaded while in soft screen standby, wake display cleanly via Core s5_pwr! */
        if (s_soft_standby) {
            s_soft_standby = 0u;
            if (s_sys && s_sys->pwr_wake_standby)
                (void)s_sys->pwr_wake_standby();
        }
    } else {
        /* S5_DEINIT_POWER_OFF (dram_sleep): 0 ms pure-RAM teardown only! */
        s_act_h        = S5_KEY_INVALID_HANDLE;
        s_soft_standby = 0u;
    }
}

static const S5PluginDesc g_qsleep_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "qsleep",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = qsleep_on_register,
    .on_config_ready = qsleep_on_config_ready,
    .on_deinit       = qsleep_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_qsleep_desc;
}
