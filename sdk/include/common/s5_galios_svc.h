#ifndef S5_GALIOS_SVC_H
#define S5_GALIOS_SVC_H

/* ============================================================================
 * s5_galios_svc.h — Inter-Plugin Service Contract for Remote Gallery & AP Control
 *
 * Registered by `galios.s5p` in Core's S5ServiceRegistry under S5_SVC_GALIOS
 * ("GIOS", v1) so `geotag.s5p` (or any future BLE/remote plugin) can start/stop
 * the Wireless Album server and camera 5 GHz / 2.4 GHz Wi-Fi AP on demand with
 * zero load-order dependency and zero Core ABI changes.
 *
 * Threading invariant: all vtable calls MUST be invoked from `uiTSK` (e.g. from
 * `s5_sched` timer/deferred callbacks), never directly from an async ISR/worker.
 * ============================================================================ */

#include <stdint.h>

#define S5_SVC_GALIOS             0x534F4947u /* "GIOS" */
#define S5_GALIOS_SVC_VER         1u

/* Bitmask for S5GaliosWifiInfo.flags */
#define S5_GAL_WIFI_F_RUNNING     (1u << 0) /* galios TCP/UDP/BUDP service running */
#define S5_GAL_WIFI_F_AP_ACTIVE   (1u << 1) /* Standalone AP started & owned by galios */
#define S5_GAL_WIFI_F_HIGH_SPEED  (1u << 2) /* High-Speed Wi-Fi profile active */
#define S5_GAL_WIFI_F_WIFI_UP     (1u << 3) /* Linux Wi-Fi interface up with IPv4 */

typedef struct {
    uint32_t struct_size;
    uint32_t flags;       /* S5_GAL_WIFI_F_* */
    uint32_t ipv4_be;     /* Current IPv4 in network byte order (0 if none) */
    uint16_t tcp_port;    /* Gallery TCP port (5588 when running, else 0) */
    uint8_t  band;        /* 0=none/STA, 2=2.4 GHz AP, 5=5 GHz AP */
    uint8_t  channel;     /* AP channel (36 or 6; 0 if STA/off) */
    char     ssid[32];    /* NUL-terminated AP SSID (empty if no AP) */
    char     psk[32];     /* NUL-terminated AP PSK (ONLY populated for camera AP; never STA!) */
} S5GaliosWifiInfo;

typedef struct {
    uint32_t version;     /* S5_GALIOS_SVC_VER (1) */
    uint32_t struct_size; /* sizeof(S5GaliosSvc) */
    /* Start Wireless Album + optional standalone AP.
     * band: 5 = 5 GHz AP (ch 36 VHT80), 2 = 2.4 GHz AP (ch 6), 0 = keep LAN / no AP.
     * Returns 0 on success, negative error code on failure. */
    int (*remote_start)(uint8_t band, uint8_t high_speed);
    /* Stop camera AP (and stop Wireless Album service when stop_service != 0). */
    int (*remote_stop)(uint8_t stop_service);
    /* Toggle High-Speed Wi-Fi profile (1 = High-Speed, 0 = Stock). */
    int (*remote_set_perf)(uint8_t high_speed);
    /* Fill snapshot of current Wireless Album & AP state + camera AP credentials. */
    int (*get_wifi_info)(S5GaliosWifiInfo *out);
} S5GaliosSvc;

#endif /* S5_GALIOS_SVC_H */
