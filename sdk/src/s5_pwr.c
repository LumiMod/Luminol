/* Luminol Core Power / Sleep Primitives (S5SysSvc v4)
 *
 * Wraps verified MC801 V2.90 Eco/Standby firmware routines with native safety
 * gates (Eco FSM states 3/4/5/7, power-off, LiveView, busy, can_sleep):
 *   - Standby mode (S5_PWR_MODE_STANDBY) stops Eco Timer #1, blanks LCD/EVF
 *     (0x08AA0CC6 bit 1), sets ECO_STATE_MON_OFF (2) WITHOUT modifying
 *     S5_VAR_ECO_STATE[1] (avoiding stock 0x06844EE8 immediate wake-back when
 *     menu Auto-LVF-Off is disabled), and enters LiveView standby (0x08AA68DC=1).
 *   - s5_pwr_poll_tick() runs from ui_hook_heartbeat(): when a native S1/key/
 *     touch/dial wake calls 0x06844DD4 -> lv_standby_exit() (clearing
 *     0x08AA68DC to 0) while disp_mon_mask bit 1 is still set, it completes
 *     s5_fw_disp_mon_off_set(0, 2) within ~10-16 ms.
 *   - s5_pwr_keep_awake(1) skips s5_fw_eco_timer_reset() while in standby so
 *     periodic network keep-alive does NOT wake the screen or CMOS.
 *   - s5_pwr_init() installs a single BL hook at 0x06642E30 (eye_sensor_sw_call,
 *     0x06642D22 -> 0x06642056) that masks ONLY pkt[0x32] bits 2..3 (EVF eye-sensor)
 *     to cached prev_pkt[0x32] @ 0x08CA9656 while soft standby is active, then always
 *     forwards so all other physical switches/buttons and non-EVF bits work normally.
 */
#include "s5_pwr_abi.h"
#include "s5_sdk.h"
#include "s5_hook.h"
#include "s5_ui_abi.h"
#include "s5_key_abi.h"
#include "common/s5_bits.h"

#define VA_EYE_SENSOR_SW_CALL   0x06642E30u /* BL 0x06642056 inside 0x06642D22 (stock: fff7 11f9) */
#define VA_PHYS_PREV_EYE_BYTE   0x08CA9656u /* Cached prev_pkt[0x32] @ 0x08CA9624 + 0x32 */
#define PHYS_EYE_SENSOR_OFF     0x32u       /* pkt[0x32] bits 2..3 = [pkt+0x30] bits 18..19 */
#define PHYS_EYE_SENSOR_MASK    0x0Cu       /* 0x00=away, 0x04=near */

#define ECO_STATE_MON_OFF       2u
#define ECO_STATE_PRE_MON_OFF   3u
#define ECO_STATE_DELAY_5S      4u
#define ECO_STATE_SLEEP_COMMIT  5u
#define ECO_STATE_SLEEP_PREP    7u
#define ECO_CAN_SLEEP_MODE      9u
#define PHYS_PWR_SW_ON_BIT      0x00000001u

typedef void (*s5_eye_sensor_fn)(void *pkt);

static volatile uint8_t s_standby_armed   = 0u;
static S5HookId         s_hk_eye_sensor   = S5_HOOK_INVALID_ID;
static s5_eye_sensor_fn s_next_eye_sensor = 0;
#ifdef S5_HOST_TEST
static uint8_t          s_mock_prev_eye_byte = 0u;
#endif

static int pwr_is_standby_hw(void) {
    return ((S5_VAR_DISP_MON_MASK & 2u) != 0u || S5_VAR_LV_STANDBY != 0u) ? 1 : 0;
}

static void pwr_hook_eye_sensor(void *pkt) {
    if (s_standby_armed != 0u && pkt != 0) {
        uint32_t eco_st = (uint32_t)S5_VAR_ECO_STATE[0];
        if ((S5_VAR_PHYS_PWR_SW & PHYS_PWR_SW_ON_BIT) != 0u &&
            S5_VAR_POFF_REASON == 0u &&
            eco_st != ECO_STATE_SLEEP_COMMIT &&
            eco_st != ECO_STATE_SLEEP_PREP &&
            (S5_VAR_DISP_MON_MASK & 2u) != 0u &&
            S5_VAR_LV_STANDBY != 0u) {
#ifdef S5_HOST_TEST
            uint8_t prev_b = s_mock_prev_eye_byte;
#else
            uint8_t prev_b = *(const volatile uint8_t *)(uintptr_t)VA_PHYS_PREV_EYE_BYTE;
#endif
            volatile uint8_t *new_b = (volatile uint8_t *)pkt + PHYS_EYE_SENSOR_OFF;
            *new_b = (uint8_t)((*new_b & ~PHYS_EYE_SENSOR_MASK) | (prev_b & PHYS_EYE_SENSOR_MASK));
        }
    }
    if (s_next_eye_sensor)
        s_next_eye_sensor(pkt);
}

void s5_pwr_init(void) {
    s_standby_armed   = 0u;
    s_hk_eye_sensor   = S5_HOOK_INVALID_ID;
    s_next_eye_sensor = 0;
#ifndef S5_HOST_TEST
    s5_hook_heal_stale_bl(VA_EYE_SENSOR_SW_CALL, 0xF911F7FFu);
    (void)s5_hook_bl(VA_EYE_SENSOR_SW_CALL, (void *)pwr_hook_eye_sensor,
                     &s_hk_eye_sensor, (void **)&s_next_eye_sensor);
#endif
}

void s5_pwr_shutdown(void) {
    s_standby_armed = 0u;
    s5_dmb_sy();
#ifndef S5_HOST_TEST
    if (s_hk_eye_sensor != S5_HOOK_INVALID_ID) {
        (void)s5_hook_remove(s_hk_eye_sensor);
        s5_yield_ms(5u);
    }
#endif
    s_hk_eye_sensor   = S5_HOOK_INVALID_ID;
    s_next_eye_sensor = 0;
}

void s5_pwr_shutdown_poweroff(void) {
    /* Strictly pure-RAM, 0 ms teardown; code restoration is handled by s5_hook_remove_all_poweroff(). */
    s_standby_armed   = 0u;
    s_hk_eye_sensor   = S5_HOOK_INVALID_ID;
    s_next_eye_sensor = 0;
}

#ifdef S5_HOST_TEST
void s5_pwr_test_eye_sensor_hook(void *pkt, uint8_t prev_eye_byte, void (*orig_fn)(void *)) {
    s5_eye_sensor_fn prev = s_next_eye_sensor;
    uint8_t prev_b = s_mock_prev_eye_byte;
    s_next_eye_sensor = orig_fn;
    s_mock_prev_eye_byte = prev_eye_byte;
    pwr_hook_eye_sensor(pkt);
    s_next_eye_sensor = prev;
    s_mock_prev_eye_byte = prev_b;
}
#endif

int s5_pwr_sleep(uint32_t mode, uint32_t flags) {
    if (mode > S5_PWR_MODE_SLEEP_5S || (flags & ~S5_PWR_F_VALID_MASK) != 0u)
        return S5_PWR_ERR_INVAL;
    if ((S5_VAR_PHYS_PWR_SW & PHYS_PWR_SW_ON_BIT) == 0u || S5_VAR_POFF_REASON != 0u)
        return S5_PWR_ERR_POFF;

    uint32_t eco_st = (uint32_t)S5_VAR_ECO_STATE[0];
    if (eco_st == ECO_STATE_SLEEP_COMMIT || eco_st == ECO_STATE_SLEEP_PREP)
        return S5_PWR_ERR_ALREADY;
    if (mode == S5_PWR_MODE_SLEEP_5S && eco_st == ECO_STATE_DELAY_5S)
        return S5_PWR_ERR_ALREADY;
    if (eco_st == ECO_STATE_PRE_MON_OFF ||
        (mode == S5_PWR_MODE_STANDBY && eco_st == ECO_STATE_DELAY_5S))
        return S5_PWR_ERR_BUSY;

    if (s5_ui_is_open() && !(flags & S5_PWR_F_CLOSE_UI))
        return S5_PWR_ERR_UI_OPEN;

    /* Idempotent standby check BEFORE LiveView/gate checks because display is already off */
    if (mode == S5_PWR_MODE_STANDBY &&
        (S5_VAR_DISP_MON_MASK & 2u) != 0u && S5_VAR_LV_STANDBY != 0u) {
        if (s5_ui_is_open() && (flags & S5_PWR_F_CLOSE_UI))
            s5_ui_close(1);
        s5_fw_eco_timer_stop(1u);
        s_standby_armed = 1u;
        s5_dmb_sy();
        return S5_PWR_OK;
    }

    if (!(flags & S5_PWR_F_ALLOW_NON_LV) && !s5_is_live_shooting_view())
        return S5_PWR_ERR_NOT_LV;
    if (s5_fw_eco_busy_check() != 0u)
        return S5_PWR_ERR_BUSY;
    if (s5_fw_eco_can_sleep(ECO_CAN_SLEEP_MODE, 0u) != ECO_CAN_SLEEP_MODE)
        return S5_PWR_ERR_BLOCKED;

    if (s5_ui_is_open())
        s5_ui_close(1);

    if (mode == S5_PWR_MODE_SLEEP_IMM) {
        s_standby_armed = 0u;
        s5_dmb_sy();
        s5_fw_eco_ps_lvf_sleep();
        return S5_PWR_OK;
    }
    if (mode == S5_PWR_MODE_SLEEP_5S) {
        s_standby_armed = 0u;
        s5_dmb_sy();
        s5_fw_eco_key_sleep_req();
        return S5_PWR_OK;
    }

    /* Never touch S5_VAR_ECO_STATE[1] — stock 0x06844EE8 reverts mismatches immediately. */
    s5_fw_eco_timer_stop(1u);
    s5_fw_disp_mon_off_set(1u, 2u);
    S5_VAR_ECO_STATE[0] = ECO_STATE_MON_OFF;
    s5_dmb_sy();
    s5_fw_lv_standby_enter();
    s5_dmb_sy();
    if (S5_VAR_LV_STANDBY != 0u) {
        s_standby_armed = 1u;
        s5_dmb_sy();
        return S5_PWR_OK;
    }
    /* Previous lv_standby_exit still settling; revert monitor blank cleanly */
    s5_fw_disp_mon_off_set(0u, 2u);
    s5_fw_eco_timer_reset();
    return S5_PWR_ERR_BUSY;
}

int s5_pwr_wake_standby(void) {
    if ((S5_VAR_PHYS_PWR_SW & PHYS_PWR_SW_ON_BIT) == 0u || S5_VAR_POFF_REASON != 0u)
        return S5_PWR_ERR_POFF;

    uint32_t eco_st = (uint32_t)S5_VAR_ECO_STATE[0];
    if (eco_st == ECO_STATE_SLEEP_COMMIT || eco_st == ECO_STATE_SLEEP_PREP)
        return S5_PWR_ERR_ALREADY;

    if (pwr_is_standby_hw() || s_standby_armed != 0u) {
        if (s5_fw_eco_busy_check() != 0u)
            return S5_PWR_ERR_BUSY;
        s_standby_armed = 0u;
        s5_dmb_sy();
        s5_fw_disp_mon_off_set(0u, 2u);
        s5_fw_lv_standby_exit();
        s5_fw_eco_timer_reset();
        if (pwr_is_standby_hw())
            return S5_PWR_ERR_BUSY;
    }
    return S5_PWR_OK;
}

void s5_pwr_poll_tick(void) {
    if (!s_standby_armed)
        return;

    uint32_t eco_st = (uint32_t)S5_VAR_ECO_STATE[0];
    if ((S5_VAR_PHYS_PWR_SW & PHYS_PWR_SW_ON_BIT) == 0u ||
        S5_VAR_POFF_REASON != 0u ||
        eco_st == ECO_STATE_SLEEP_COMMIT ||
        eco_st == ECO_STATE_SLEEP_PREP) {
        s_standby_armed = 0u;
        s5_dmb_sy();
        return;
    }

    if (S5_VAR_LV_STANDBY == 0u) {
        s_standby_armed = 0u;
        s5_dmb_sy();
        if ((S5_VAR_DISP_MON_MASK & 2u) != 0u)
            s5_fw_disp_mon_off_set(0u, 2u);
    }
}

void s5_pwr_keep_awake(int preserve_standby) {
    if ((S5_VAR_PHYS_PWR_SW & PHYS_PWR_SW_ON_BIT) == 0u || S5_VAR_POFF_REASON != 0u)
        return;
    if (s5_fw_phys_key_gate() != 0)
        return;

    if (preserve_standby && pwr_is_standby_hw()) {
        /* NEVER call s5_fw_eco_timer_reset() in standby — it wakes LCD/EVF & LiveView! */
        s5_fw_eco_timer_stop(1u);
        s5_fw_eco_5min_reset();
    } else {
        s5_fw_eco_timer_reset();
        s5_fw_eco_5min_reset();
    }
}

int s5_pwr_get_state(S5PwrState *out_state) {
    if (!out_state)
        return S5_PWR_ERR_INVAL;
    uint8_t eco_st = S5_VAR_ECO_STATE[0];
    uint8_t in_stb = (uint8_t)pwr_is_standby_hw();

    out_state->in_standby  = in_stb;
    out_state->eco_state   = eco_st;
    out_state->can_standby = 0u;
    out_state->reserved    = 0u;

    if (!s5_ui_is_open() &&
        (S5_VAR_PHYS_PWR_SW & PHYS_PWR_SW_ON_BIT) != 0u &&
        S5_VAR_POFF_REASON == 0u &&
        eco_st != ECO_STATE_PRE_MON_OFF &&
        eco_st != ECO_STATE_DELAY_5S &&
        eco_st != ECO_STATE_SLEEP_COMMIT &&
        eco_st != ECO_STATE_SLEEP_PREP) {
        if (in_stb ||
            (s5_is_live_shooting_view() &&
             s5_fw_eco_busy_check() == 0u &&
             s5_fw_eco_can_sleep(ECO_CAN_SLEEP_MODE, 0u) == ECO_CAN_SLEEP_MODE)) {
            out_state->can_standby = 1u;
        }
    }
    return S5_PWR_OK;
}
