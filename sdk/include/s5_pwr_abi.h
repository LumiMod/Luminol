#ifndef S5_PWR_ABI_H
#define S5_PWR_ABI_H

#include <stdint.h>

/* ============================================================================
 * Luminol Core Power / Sleep API (exposed via S5SysSvc v4+)
 *
 * Modes:
 *   - S5_PWR_MODE_STANDBY   : Soft LCD/EVF off + LiveView/CMOS standby.
 *                             Keeps RTOS, CPU3 Linux, Wi-Fi/BLE, and SD alive.
 *                             Half-press shutter (S1) or key wakes in ms.
 *   - S5_PWR_MODE_SLEEP_IMM : Native Power-Save LVF immediate true sleep
 *                             (0x06844BEE -> dram_sleep; S1 wakes in ~0.55s).
 *   - S5_PWR_MODE_SLEEP_5S  : Native hidden sleep-key 5s cancellable countdown
 *                             (0x06844F66 -> dram_sleep).
 * ============================================================================ */

#define S5_PWR_MODE_STANDBY   0u
#define S5_PWR_MODE_SLEEP_IMM 1u
#define S5_PWR_MODE_SLEEP_5S  2u

#define S5_PWR_F_CLOSE_UI     (1u << 0)
#define S5_PWR_F_ALLOW_NON_LV (1u << 1)
#define S5_PWR_F_VALID_MASK   (S5_PWR_F_CLOSE_UI | S5_PWR_F_ALLOW_NON_LV)

#define S5_PWR_OK             0
#define S5_PWR_ERR_INVAL      (-1)
#define S5_PWR_ERR_UI_OPEN    (-3)
#define S5_PWR_ERR_NOT_LV     (-4)
#define S5_PWR_ERR_POFF       (-5)
#define S5_PWR_ERR_ALREADY    (-6)
#define S5_PWR_ERR_BUSY       (-7)
#define S5_PWR_ERR_BLOCKED    (-8)

typedef struct {
    uint8_t in_standby;
    uint8_t eco_state;
    uint8_t can_standby;
    uint8_t reserved;
} S5PwrState;

/* Task-context ONLY: NEVER call s5_pwr_sleep / s5_pwr_wake_standby / s5_pwr_keep_awake
 * from an ISR or S5_DEINIT_POWER_OFF! */
int  s5_pwr_sleep(uint32_t mode, uint32_t flags);
int  s5_pwr_wake_standby(void);
void s5_pwr_keep_awake(int preserve_standby);
int  s5_pwr_get_state(S5PwrState *out_state);

/* Core-internal lifecycle & ui_hook_heartbeat() helpers (NOT part of S5SysSvc v4 ABI struct). */
void s5_pwr_init(void);
void s5_pwr_shutdown(void);
void s5_pwr_shutdown_poweroff(void);
void s5_pwr_poll_tick(void);
#ifdef S5_HOST_TEST
void s5_pwr_test_eye_sensor_hook(void *pkt, uint8_t prev_eye_byte, void (*orig_fn)(void *));
#endif

#endif /* S5_PWR_ABI_H */
