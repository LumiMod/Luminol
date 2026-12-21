#ifndef S5_WIFI_UI_H
#define S5_WIFI_UI_H

#include <stdint.h>
#include "s5_net_abi.h"

/* ============================================================================
 * Luminol Core SDK Built-in Network Menu, Wi-Fi STA Manager & Benchmark Server
 *
 * - Persists up to 8 saved Wi-Fi networks & auto-connect flag via Core s5_kv
 *   ("__core__" namespace: "wifi.profiles" blob + "wifi.auto" i32).
 * - Uses Core Virtual Keyboard (OSK) for in-camera SSID & password entry.
 * - Includes built-in high-speed TCP throughput benchmark server (port 2224)
 *   using Plan A zero-copy RX/TX pools for PC <-> Camera speed measurement.
 * ============================================================================ */

#define S5_WIFI_MAX_SAVED        8u
#define S5_WIFI_SCAN_UI_MAX      12u
#define S5_WIFI_BENCH_PORT       2224u
#define S5_WIFI_BENCH_REQ_MAGIC  0x4D423553u /* "S5BM" */
#define S5_WIFI_BENCH_RSP_MAGIC  0x52423553u /* "S5BR" */

#define S5_WIFI_BENCH_MODE_RX    1u /* PC -> Camera Upload sink */
#define S5_WIFI_BENCH_MODE_TX    2u /* Camera -> PC Download blast */
#define S5_WIFI_BENCH_MODE_PING  3u /* RTT echo probe */

#define S5_WIFI_BAND_AUTO        0u /* Default: prefer 5 GHz, fallback 2.4 GHz */
#define S5_WIFI_BAND_5G          1u /* 5 GHz Only */
#define S5_WIFI_BAND_2G          2u /* 2.4 GHz Only */

#define S5_WIFI_PERF_STOCK       0u /* Default: 100% stock Wi-Fi (Fast PS ON, SDIO 24.75 MHz) */
#define S5_WIFI_PERF_FAST        1u /* High Speed (Power): CAM + SDIO 49.5 MHz + s5_perf + WMM AC_VI */

typedef struct {
    uint32_t magic;       /* S5_WIFI_BENCH_REQ_MAGIC */
    uint8_t  mode;        /* S5_WIFI_BENCH_MODE_* */
    uint8_t  flags;       /* reserved, 0 */
    uint16_t reserved;
    uint32_t total_bytes; /* Bytes to transfer (0..256 MiB) */
} S5WifiBenchReq;

typedef struct {
    uint32_t magic;       /* S5_WIFI_BENCH_RSP_MAGIC */
    uint32_t bytes_done;
    uint32_t elapsed_ms;
    uint32_t zc_pkts;
} S5WifiBenchResp;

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
/* Backward-compatible wrappers mapped to s5_wifi_ui_set_perf_mode() */
int      s5_wifi_ui_set_power_save(int enable);
int      s5_wifi_ui_get_power_save(void);
int      s5_wifi_ui_set_sdio_hs(int enable);
int      s5_wifi_ui_get_sdio_hs(void);
int      s5_wifi_ui_set_band_pref(int mode);
int      s5_wifi_ui_get_band_pref(void);
int      s5_wifi_ui_set_bench_enabled(int enable);
int      s5_wifi_ui_is_bench_enabled(void);
uint32_t s5_wifi_ui_get_last_rx_kibs(void);
uint32_t s5_wifi_ui_get_last_tx_kibs(void);

#endif /* S5_WIFI_UI_H */
