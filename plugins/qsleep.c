/* Quick Sleep Plugin: qsleep.s5p (strict FAT32 8.3)
 *
 * One-press physical key (default: DISP in Live View, rebindable in Luminol
 * Global Key Mapping) to enter Panasonic DC-S5 native Sleep Mode (dram_sleep)
 * or soft screen/LiveView standby, with native half-press shutter (S1) wake!
 *
 * Luminol Submenu ("一键休眠" / "Quick Sleep"):
 *   - 一键休眠 / Quick Sleep : 关 (Off) / 开 (On, default, KV-persisted)
 *   - 触发方式 / Trigger     : 短按 (Short Press, default) / 长按 (0.5s Long Press)
 *   - 休眠模式 / Sleep Mode  :
 *       0 = 立即真休眠 (Instant Sleep -> native 0x06844BEE -> 0x066C1486(8) -> dram_sleep;
 *           sensor/lens/SoC power down, wake via half-press shutter in ~0.55s)
 *       1 = 5秒延迟休眠 (5s Delay Sleep -> native 0x06844F66 hidden sleep-key handler;
 *           blanks display + 5s cancellable countdown -> dram_sleep)
 *       2 = 仅关屏待机 (Screen Standby -> native Auto-LVF-Off 0x066AE118 + 0x0667B842;
 *           instant wake on half-press shutter / key press without dram_sleep)
 *   - 当前状态 / Status      : Read-only active key binding & standby readiness snapshot
 *   - 立即休眠 / Sleep Now   : Manual one-shot action from inside Luminol menu
 *
 * Disassembly-Verified MC801 V2.90 Addresses (03_program.bin, all in registry/s5_v29.json,
 * strictly outside all 60 protected redline regions):
 *   - 0x06844862 (Thumb): s5_fw_eco_can_sleep(9, 0) -> returns 9 iff safe to sleep
 *                         (blocks during video recording, USB/HDMI busy, menu/playback, etc.).
 *   - 0x068449A6 (Thumb): s5_fw_eco_fsm_step() -> Eco FSM state handler (state 7/4 -> 5 -> poff(8)).
 *   - 0x06844BEE (Thumb): s5_fw_eco_ps_lvf_sleep() -> native Power-Save LVF Shooting immediate sleep:
 *                         sets *(u8*)0x08AA0D00 = 7, *(u16*)0x062B5C4C = 1 (skips 0x23 toast & uses
 *                         0x1D fast sleep screen), branches to 0x068449A6 -> 0x066C1486(8).
 *   - 0x06844CCA (Thumb): s5_fw_eco_is_mon_off() -> returns 1 iff state==2 && state[1]!=0.
 *   - 0x06844DD4 (Thumb): s5_fw_eco_timer_reset() -> wakes soft standby & resets eco timers.
 *   - 0x06844F66 (Thumb): s5_fw_eco_key_sleep_req() -> native B2 bit21 sleep-key handler (5s delay).
 *   - 0x06842A8E (Thumb): s5_fw_eco_timer_stop(1) -> stops Eco Timer #1 before soft standby.
 *   - 0x066ABCDC (Thumb): s5_fw_eco_busy_check() -> returns non-zero when capture/mode busy.
 *   - 0x066AE118 (Thumb): s5_fw_disp_mon_off_set(1, 2) -> native Monitor/LVF power-save blank.
 *   - 0x0667B842 (Thumb): s5_fw_lv_standby_enter() -> sends msg 0x17 to task 0x76 (LV standby).
 *   - 0x066C1486 (Thumb): s5_fw_poff_request(8) -> sets reason bit 0x08 & [0x062B5C1A]=1 -> dram_sleep.
 *   - 0x08AA0D00 (u8[4]): s5_var_eco_state ([0]=state, [1]=mon_off_cfg, [2]=sleep_cfg, [3]=ps_lvf).
 *   - 0x08AA1130 (u32):   s5_var_poff_reason (0x08AA10FC + 0x34).
 *   - 0x08CA96AC (u32):   s5_var_phys_pwr_sw (bit 0 == 1 -> Physical Power Switch ON).
 *
 * Safety & ABI v3 Guarantees:
 *   1. ZERO raw firmware hooks installed; uses Core S5KeySvc::register_action + S5SchedSvc::post_deferred
 *      so sleep/power-off FSM NEVER executes synchronously inside physical key dispatchers.
 *   2. Runtime 16-bit Thumb prologue fingerprints verified for all 10 called firmware functions before
 *      enabling; fail-closed on firmware mismatch.
 *   3. Release-cancellation race prevented: 5s-delay and soft-standby modes wait for key RELEASE
 *      (and 20 ms settle) so lifting the finger off DISP cannot trigger stock 0x06642FFE -> 0x06844DD4
 *      and immediately cancel sleep / wake the screen.
 *   4. Interoperates cleanly with shutoff.s5p (reason 0x08 + physical switch ON is ignored by shutoff)
 *      and Core's dram_sleep teardown (0 ms pure-RAM unload + automatic Stage-1 reload on S1 wake).
 *   5. Zero-FPU, Zero-ARM-BLX, Zero-libc/heap, stack <= 256 B, .bss < 128 B.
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

/* ========================= Disassembly-Verified Addresses (s5_v29.json) ========================= */
#define VA_ECO_CAN_SLEEP            0x06844862u /* uint32_t (uint32_t mode, uint32_t flag) */
#define VA_ECO_FSM_STEP             0x068449A6u /* void (void) */
#define VA_ECO_PS_LVF_SLEEP         0x06844BEEu /* void (void) -> state=7, [0x062B5C4C]=1, -> 0x068449A6 */
#define VA_ECO_IS_MON_OFF           0x06844CCAu /* uint32_t (void) -> 1 iff state==2 && state[1]!=0 */
#define VA_ECO_TIMER_RESET          0x06844DD4u /* void (void) -> wake standby & reset eco timers */
#define VA_ECO_KEY_SLEEP_REQ        0x06844F66u /* void (void) -> native B2 bit21 5s sleep request */
#define VA_ECO_TIMER_STOP           0x06842A8Eu /* void (uint32_t timer_id) */
#define VA_ECO_BUSY_CHECK           0x066ABCDCu /* uint32_t (void) */
#define VA_DISP_MON_OFF_SET         0x066AE118u /* void (uint32_t enable, uint32_t mask) */
#define VA_LV_STANDBY_ENTER         0x0667B842u /* void (void) */
#define VA_POFF_REQUEST             0x066C1486u /* void (uint32_t reason_mask) */

#define VA_ECO_STATE_BASE           0x08AA0D00u /* u8[4]: [0]=state, [1]=mon_off_cfg, [2]=sleep_cfg, [3]=ps_lvf */
#define VA_POFF_REASON_U32          0x08AA1130u /* 0x08AA10FC + 0x34 */
#define VA_PHYS_PWR_SW_U32          0x08CA96ACu /* bit 0 == 1 -> Physical Power Switch ON */

#define PHYS_PWR_SW_ON_BIT          0x00000001u
#define ECO_STATE_MON_OFF           2u
#define ECO_STATE_DELAY_5S          4u
#define ECO_STATE_SLEEP_COMMIT      5u
#define ECO_STATE_SLEEP_PREP        7u
#define ECO_CAN_SLEEP_MODE          9u

/* MC801 V2.90 runtime 16-bit Thumb prologue fingerprints (safe on 4n+2) */
#define FP_ECO_CAN_SLEEP_HW0        0xB570u
#define FP_ECO_CAN_SLEEP_HW1        0x460Du
#define FP_ECO_FSM_STEP_HW0         0xB570u
#define FP_ECO_FSM_STEP_HW1         0xF667u
#define FP_ECO_PS_LVF_SLEEP_HW0     0x49EFu
#define FP_ECO_PS_LVF_SLEEP_HW1     0x2007u
#define FP_ECO_IS_MON_OFF_HW0       0x49B8u
#define FP_ECO_IS_MON_OFF_HW1       0x2000u
#define FP_ECO_TIMER_RESET_HW0      0xB570u
#define FP_ECO_TIMER_RESET_HW1      0x4D75u
#define FP_ECO_KEY_SLEEP_REQ_HW0    0x2100u
#define FP_ECO_KEY_SLEEP_REQ_HW1    0x2009u
#define FP_ECO_TIMER_STOP_HW0       0x2800u
#define FP_ECO_TIMER_STOP_HW1       0xB510u
#define FP_ECO_BUSY_CHECK_HW0       0xF7FFu
#define FP_ECO_BUSY_CHECK_HW1       0xBB75u
#define FP_DISP_MON_OFF_SET_HW0     0xB510u
#define FP_DISP_MON_OFF_SET_HW1     0x4CA2u
#define FP_LV_STANDBY_ENTER_HW0     0xB51Fu
#define FP_LV_STANDBY_ENTER_HW1     0x488Eu
#define FP_POFF_REQUEST_HW0         0xE92Du
#define FP_POFF_REQUEST_HW1         0x41FFu

/* Config enums & timing constants */
#define QSLEEP_TRIG_SHORT           0
#define QSLEEP_TRIG_LONG            1
#define QSLEEP_TRIG_COUNT           2u

#define QSLEEP_MODE_IMMEDIATE       0 /* Native Power-Save LVF instant dram_sleep (0x06844BEE) */
#define QSLEEP_MODE_DELAY_5S        1 /* Native B2 bit21 5s cancellable dram_sleep (0x06844F66) */
#define QSLEEP_MODE_STANDBY         2 /* Native Auto-LVF-Off screen + LV standby (0x066AE118 + 0x0667B842) */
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

/* ========================= Firmware Typedefs & Telemetry ========================= */
typedef void     (*fn_void_void)(void);
typedef uint32_t (*fn_u32_void)(void);
typedef void     (*fn_void_u32)(uint32_t a);
typedef void     (*fn_void_u32_u32)(uint32_t a, uint32_t b);
typedef uint32_t (*fn_u32_u32_u32)(uint32_t a, uint32_t b);

typedef struct {
    uint32_t magic;          /* QSLEEP_DIAG_MAGIC ("QSLP") */
    uint32_t press_count;    /* Matched key action triggers */
    uint32_t exec_attempts;  /* Deferred sleep job invocations */
    uint32_t sleep_ok_count; /* Successful sleep/standby entries */
    uint32_t last_rc;        /* QSLEEP_RC_* */
    uint32_t last_mode;      /* QSLEEP_MODE_* */
    uint32_t last_gate_val;  /* Last return value of 0x06844862(9, 0) */
    uint32_t last_eco_state; /* Last observed *(u8*)0x08AA0D00 */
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

/* ========================= Safe Volatile Access Helpers ========================= */

static inline uint8_t rd_u8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline uint16_t rd_u16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static inline uint32_t rd_u32(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

static inline void wr_u8(uint32_t va, uint8_t v) {
    *(volatile uint8_t *)(uintptr_t)va = v;
}

/* ========================= Runtime Firmware Fingerprint Check ========================= */

static int fp_match(uint32_t va, uint16_t hw0, uint16_t hw1) {
    return (rd_u16(va) == hw0 && rd_u16(va + 2u) == hw1) ? 1 : 0;
}

static int qsleep_verify_stock_fingerprints(void) {
    if (!fp_match(VA_ECO_CAN_SLEEP,     FP_ECO_CAN_SLEEP_HW0,     FP_ECO_CAN_SLEEP_HW1))     return 0;
    if (!fp_match(VA_ECO_FSM_STEP,      FP_ECO_FSM_STEP_HW0,      FP_ECO_FSM_STEP_HW1))      return 0;
    if (!fp_match(VA_ECO_PS_LVF_SLEEP,  FP_ECO_PS_LVF_SLEEP_HW0,  FP_ECO_PS_LVF_SLEEP_HW1))  return 0;
    if (!fp_match(VA_ECO_IS_MON_OFF,    FP_ECO_IS_MON_OFF_HW0,    FP_ECO_IS_MON_OFF_HW1))    return 0;
    if (!fp_match(VA_ECO_TIMER_RESET,   FP_ECO_TIMER_RESET_HW0,   FP_ECO_TIMER_RESET_HW1))   return 0;
    if (!fp_match(VA_ECO_KEY_SLEEP_REQ, FP_ECO_KEY_SLEEP_REQ_HW0, FP_ECO_KEY_SLEEP_REQ_HW1)) return 0;
    if (!fp_match(VA_ECO_TIMER_STOP,    FP_ECO_TIMER_STOP_HW0,    FP_ECO_TIMER_STOP_HW1))    return 0;
    if (!fp_match(VA_ECO_BUSY_CHECK,    FP_ECO_BUSY_CHECK_HW0,    FP_ECO_BUSY_CHECK_HW1))    return 0;
    if (!fp_match(VA_DISP_MON_OFF_SET,  FP_DISP_MON_OFF_SET_HW0,  FP_DISP_MON_OFF_SET_HW1))  return 0;
    if (!fp_match(VA_LV_STANDBY_ENTER,  FP_LV_STANDBY_ENTER_HW0,  FP_LV_STANDBY_ENTER_HW1))  return 0;
    if (!fp_match(VA_POFF_REQUEST,      FP_POFF_REQUEST_HW0,      FP_POFF_REQUEST_HW1))      return 0;
    return 1;
}

static void qsleep_log_rc(uint32_t rc, uint32_t mode, uint32_t gate, uint32_t eco_st) {
    S5_SYS_LOG_BLOCK(s_sys, {
        char buf[80];
        uint32_t pos = 0u;
        buf[0] = '\0';
        s5_str_append(buf, &pos, sizeof(buf), "[qsleep] rc=");
        s5_str_append_u32(buf, &pos, sizeof(buf), rc);
        s5_str_append(buf, &pos, sizeof(buf), " mode=");
        s5_str_append_u32(buf, &pos, sizeof(buf), mode);
        s5_str_append(buf, &pos, sizeof(buf), " gate=");
        s5_str_append_u32(buf, &pos, sizeof(buf), gate);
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

    if (s_deinit)
        return;

    uint32_t mode   = (uint32_t)s_mode;
    uint32_t eco_st = (uint32_t)rd_u8(VA_ECO_STATE_BASE);

    g_qsleep_diag.exec_attempts++;
    g_qsleep_diag.last_mode      = mode;
    g_qsleep_diag.last_eco_state = eco_st;
    g_qsleep_diag.last_gate_val  = 0u;

    if (!manual && !s_enabled) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_DISABLED;
        qsleep_log_rc(QSLEEP_RC_SKIP_DISABLED, mode, 0u, eco_st);
        return;
    }

    if (s_ui && s_ui->is_open()) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_UI_OPEN;
        qsleep_log_rc(QSLEEP_RC_SKIP_UI_OPEN, mode, 0u, eco_st);
        return;
    }

    if (s_key && !s_key->is_live_shooting_view()) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_NOT_LV;
        qsleep_log_rc(QSLEEP_RC_SKIP_NOT_LV, mode, 0u, eco_st);
        return;
    }

    /* Require physical Power Switch ON and no active power-off sequence */
    if ((rd_u32(VA_PHYS_PWR_SW_U32) & PHYS_PWR_SW_ON_BIT) == 0u ||
        rd_u32(VA_POFF_REASON_U32) != 0u) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_POFF;
        qsleep_log_rc(QSLEEP_RC_SKIP_POFF, mode, 0u, eco_st);
        return;
    }

    /* Guard against re-entering while sleep is already committed or in countdown */
    if (eco_st == ECO_STATE_SLEEP_COMMIT || eco_st == ECO_STATE_SLEEP_PREP ||
        (mode != QSLEEP_MODE_IMMEDIATE && eco_st == ECO_STATE_DELAY_5S)) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_ALREADY;
        qsleep_log_rc(QSLEEP_RC_SKIP_ALREADY, mode, 0u, eco_st);
        return;
    }

    /* Native busy check (0x066ABCDC — checked at top of 0x068449A6) */
    uint32_t busy = ((fn_u32_void)(uintptr_t)(VA_ECO_BUSY_CHECK | 1u))();
    if (busy != 0u) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_BUSY;
        qsleep_log_rc(QSLEEP_RC_SKIP_BUSY, mode, 0u, eco_st);
        if (s_ui)
            s_ui->toast("qs.t_busy", 1200u);
        return;
    }

    /* Official Panasonic Sleep Safety Gate: 0x06844862(9, 0) == 9
     * Blocks safely during video recording, USB/HDMI transfer, menu/playback, etc. */
    uint32_t gate = ((fn_u32_u32_u32)(uintptr_t)(VA_ECO_CAN_SLEEP | 1u))(ECO_CAN_SLEEP_MODE, 0u);
    g_qsleep_diag.last_gate_val = gate;
    if (gate != ECO_CAN_SLEEP_MODE) {
        g_qsleep_diag.last_rc = QSLEEP_RC_SKIP_GATE;
        qsleep_log_rc(QSLEEP_RC_SKIP_GATE, mode, gate, eco_st);
        if (s_ui)
            s_ui->toast("qs.t_blk", 1500u);
        return;
    }

    if (mode == QSLEEP_MODE_IMMEDIATE) {
        /* Mode 0: Native Power-Save LVF immediate true sleep -> dram_sleep.
         * 0x06844BEE sets *(u8*)0x08AA0D00=7, *(u16*)0x062B5C4C=1, jumps 0x068449A6 -> 0x066C1486(8).
         * Wakes in ~0.55s via hardware half-press shutter (S1). */
        g_qsleep_diag.sleep_ok_count++;
        g_qsleep_diag.last_rc = QSLEEP_RC_SLEEP_IMM;
        qsleep_log_rc(QSLEEP_RC_SLEEP_IMM, mode, gate, eco_st);
        ((fn_void_void)(uintptr_t)(VA_ECO_PS_LVF_SLEEP | 1u))();
    } else if (mode == QSLEEP_MODE_DELAY_5S) {
        /* Mode 1: Native hidden sleep-key handler (5s cancellable countdown -> dram_sleep). */
        g_qsleep_diag.sleep_ok_count++;
        g_qsleep_diag.last_rc = QSLEEP_RC_SLEEP_5S;
        qsleep_log_rc(QSLEEP_RC_SLEEP_5S, mode, gate, eco_st);
        ((fn_void_void)(uintptr_t)(VA_ECO_KEY_SLEEP_REQ | 1u))();
    } else {
        /* Mode 2: Soft Screen + LiveView Standby (mirrors stock 0x068449D2).
         * Ensure state[1] != 0 so 0x06844CCA() returns 1 even if user's native Auto-LVF-Off
         * menu setting is OFF, allowing stock 0x06844DD4 (eco_timer_reset) on half-press shutter
         * or any key press to cleanly turn the display & LiveView back on! */
        ((fn_void_u32)(uintptr_t)(VA_ECO_TIMER_STOP | 1u))(1u);
        ((fn_void_u32_u32)(uintptr_t)(VA_DISP_MON_OFF_SET | 1u))(1u, 2u);
        wr_u8(VA_ECO_STATE_BASE, ECO_STATE_MON_OFF);
        if (rd_u8(VA_ECO_STATE_BASE + 1u) == 0u)
            wr_u8(VA_ECO_STATE_BASE + 1u, 1u);
        ((fn_void_void)(uintptr_t)(VA_LV_STANDBY_ENTER | 1u))();
        s_soft_standby = 1u;
        g_qsleep_diag.sleep_ok_count++;
        g_qsleep_diag.last_rc = QSLEEP_RC_STANDBY;
        qsleep_log_rc(QSLEEP_RC_STANDBY, mode, gate, eco_st);
    }
}

static int qsleep_schedule_exec(uint32_t delay_ms) {
    if (!s_sched || s_deinit)
        return 0;
    if (!__sync_bool_compare_and_swap(&s_job_pending, 0u, 1u))
        return 0;
    if (s_sched->post_deferred(delay_ms, S5_SCHED_PRIO_HIGH, qsleep_exec_job, 0) < 0) {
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

    /* If we were in soft standby and a waking press reached us after stock woke display,
     * clear our soft-standby latch and let this key pass normally on subsequent presses. */
    if (s_soft_standby && ((fn_u32_void)(uintptr_t)(VA_ECO_IS_MON_OFF | 1u))() == 0u)
        s_soft_standby = 0u;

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
                /* Instant true sleep (state=5) is immune to key-release cancellation in 0x06844DD8 */
                s_wait_rel    = 0u;
                s_swallow_rel = 1u;
                (void)qsleep_schedule_exec(0u);
            } else {
                /* Wait for key release so lifting DISP does not trigger 0x06642FFE -> 0x06844DD4 */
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
                    (void)qsleep_schedule_exec(QSLEEP_RELEASE_SETTLE_MS);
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
            (void)qsleep_schedule_exec(0u);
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
                (void)qsleep_schedule_exec(QSLEEP_RELEASE_SETTLE_MS);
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

/* Pure RAM status formatter (ZERO firmware function calls during UI hash/render!) */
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
    uint8_t eco_st = rd_u8(VA_ECO_STATE_BASE);
    if (eco_st == ECO_STATE_MON_OFF && rd_u8(VA_ECO_STATE_BASE + 1u) != 0u)
        s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, "qs.stby"));
    else
        s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, "qs.ready"));
}

static void qsleep_on_manual_sleep(void *ctx) {
    (void)ctx;
    if (s_deinit)
        return;
    s_manual_test = 1u;
    if (s_ui && s_ui->is_open())
        s_ui->close(1);
    if (!qsleep_schedule_exec(QSLEEP_MANUAL_CLOSE_MS))
        s_manual_test = 0u;
}

/* ========================= Plugin Lifecycle (Native ABI v3) ========================= */

static int qsleep_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_key   = (const S5KeySvc   *)ctx->query_service(S5_SVC_KEY,   1u);
    if (!s_sys || !s_sched || !s_ui || !s_key ||
        s_ui->struct_size < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close)) ||
        s_key->struct_size < (uint32_t)(offsetof(S5KeySvc, action_get_binding) + sizeof(s_key->action_get_binding)))
        return -1;

    /* Fail-closed runtime fingerprint verification against stock MC801 V2.90 */
    if (!qsleep_verify_stock_fingerprints())
        return -3;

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
    S5_SYS_LOG(s_sys, "[qsleep] Quick Sleep plugin ready (DISP -> Sleep, S1 half-shutter wakes)\n");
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
        /* If hot-unloaded while in soft screen standby, wake display cleanly! */
        if (s_soft_standby) {
            s_soft_standby = 0u;
            if (((fn_u32_void)(uintptr_t)(VA_ECO_IS_MON_OFF | 1u))() != 0u)
                ((fn_void_void)(uintptr_t)(VA_ECO_TIMER_RESET | 1u))();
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
