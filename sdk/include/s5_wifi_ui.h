#ifndef S5_WIFI_UI_H
#define S5_WIFI_UI_H

#include <stdint.h>
#include "s5_net_abi.h"

/* ============================================================================
 * Luminol Core SDK Built-in Network Menu & Wi-Fi STA Manager
 *
 * - Persists up to 8 saved Wi-Fi networks & auto-connect flag via Core s5_kv
 *   ("__core__" namespace: "wifi.profiles" blob + "wifi.auto" i32).
 * - Uses Core Virtual Keyboard (OSK) for in-camera SSID & password entry.
 * ============================================================================ */

#define S5_WIFI_MAX_SAVED        8u
#define S5_WIFI_SCAN_UI_MAX      12u

#define S5_WIFI_BAND_AUTO        0u /* Default: prefer 5 GHz, fallback 2.4 GHz */
#define S5_WIFI_BAND_5G          1u /* 5 GHz Only */
#define S5_WIFI_BAND_2G          2u /* 2.4 GHz Only */

#define S5_WIFI_PERF_STOCK       0u /* Default: 100% stock Wi-Fi (Fast PS ON, SDIO 24.75 MHz) */
#define S5_WIFI_PERF_FAST        1u /* High Speed (Power): CAM + SDIO 49.5 MHz + s5_perf + WMM AC_VI */

/* Lifecycle hooks called by Core UI & Core Main */
void s5_wifi_ui_init(void);
void s5_wifi_ui_register_ui(void);
void s5_wifi_ui_on_poll_tick(uint32_t elapsed_ms);
void s5_wifi_ui_shutdown(void);
void s5_wifi_ui_shutdown_poweroff(void);

/* Programmatic / test helpers */
int      s5_wifi_ui_save_profile(const char *ssid, const char *psk, uint8_t sec);
int      s5_wifi_ui_delete_profile(const char *ssid);
int      s5_wifi_ui_find_profile(const char *ssid);
uint32_t s5_wifi_ui_saved_count(void);
int      s5_wifi_ui_set_enabled(int enable);
int      s5_wifi_ui_is_enabled(void);
int      s5_wifi_ui_set_auto_connect(int enable);
int      s5_wifi_ui_get_auto_connect(void);
int      s5_wifi_ui_set_perf_mode(int mode);
int      s5_wifi_ui_get_perf_mode(void);
int      s5_wifi_ui_set_band_pref(int mode);
int      s5_wifi_ui_get_band_pref(void);

#endif /* S5_WIFI_UI_H */
