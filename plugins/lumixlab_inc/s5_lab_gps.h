#ifndef S5_LAB_GPS_H
#define S5_LAB_GPS_H

/* ============================================================================
 * s5_lab_gps.h — LUMIX Lab v3.1.0 Geotagging (BLE 16B & USB-C PTP 30B)
 *                -> DC-S5 V2.90 Native RTOS GPS / EXIF Double-Buffer Bridge
 *
 * Protocol SSOT: /work/notes/LUMIX_LAB_GEOTAGGING_ANALYSIS.md
 *   - BLE GATT:
 *       GPS_ACTION_START_CMD   (c289b6a4-...): {0x01}=ON, {0x02}=OFF
 *       GPS_ACTION_NOTIFICATION(437e6512-...): {0x01}=ON, {0x02}=OFF, {0x03}=REFRESH
 *       GPS_INFORMATION        (565b4253-...): 16B LE plaintext
 *         [0..3]  u32 gps_epoch_sec (since 1980-01-06 00:00:00 UTC)
 *         [4..7]  i32 lat_1e7       (lat_deg * 1e7, +N / -S)
 *         [8..11] i32 lon_1e7       (lon_deg * 1e7, +E / -W)
 *         [12..13]i16 altitude_m
 *         [14]    u8  status        ('A' = 0x41 valid)
 *         [15]    u8  pad           (0x00)
 *   - USB-C PTP:
 *       0x940A / 0x940B param 0x0800001C (LocationInformationSetting, 10B LE)
 *       0x9411          param 0x01000021 (GpsChangeNotification, 30B LE)
 *         status 0x0041 ('A' GPS) and 0x0034 ('4' network) both normalize to 'A'
 *   - DC-S5 V2.90 Native One-Stop Entry:
 *       0x066F0D72 (Thumb 0x066F0D73): int32_t s5_fw_gps_apply_16b(const uint8_t *pkt16)
 *         Decodes 16B -> 432B, updates *(u8*)0x08CC1E7E, notifies OSD (0x0683291C),
 *         and publishes 1,424B EXIF GPS block to lockless double buffer @ 0x08D0B800.
 *         Passing NULL clears GPS valid state and EXIF GPS validity flags.
 *
 * Concurrency:
 *   - All producers (BLE on uiTSK/poll, USB-C PTP on usbTSK, UI toggles on key
 *     task) stage validated state under a <1 us IRQ-disabling spinlock
 *     (eliminates uITRON strict-priority inversion livelock).
 *   - A single consumer on uiTSK (lab_timer_cb) invokes 0x066F0D72 and async
 *     BLE notifications, honoring the single-writer contract of DC-S5's
 *     lockless EXIF double buffer @ 0x08AA78B0 / 0x08D0B800.
 * ============================================================================ */

#include <stdint.h>
#include "common/s5_common.h"

#define LAB_GPS_VA_APPLY_16B       0x066F0D72u
#define LAB_GPS_VA_VALID_FLAG      0x08CC1E7Eu
#define LAB_GPS_VA_EXIF_CTRL       0x08AA78B0u
#define LAB_GPS_VA_EXIF_DBUF       0x08D0B800u
#define LAB_GPS_EXIF_SLOT_SIZE     0x00000590u /* 1,424 B per ExifGpsOut slot */

#define LAB_GPS_PTP_PROP_SETTING   0x0800001Cu /* LocationInformationSetting */
#define LAB_GPS_PTP_TAG_CHANGE     0x01000021u /* GpsChangeNotification */

#define LAB_GPS_LAT_MAX_1E7        900000000   /* +/- 90.0000000 deg */
#define LAB_GPS_LON_MAX_1E7        1800000000  /* +/- 180.0000000 deg */
#define LAB_GPS_EPOCH_MAX          0xFFF9687Fu /* 0xFFFFFFFFu - 432000u (5d offset in 0x066F0C58) */

#define LAB_GPS_REFRESH_MS         150000u     /* Nudge BLE peer (0x03) after 150 s (phone sends @120 s) */
#define LAB_GPS_STALE_MS           180000u     /* Expire & clear firmware GPS after 180 s without fix */

#define LAB_GPS_OP_NONE            0u
#define LAB_GPS_OP_APPLY           1u
#define LAB_GPS_OP_CLEAR           2u

#define LAB_GPS_SRC_NONE           0u
#define LAB_GPS_SRC_BLE            1u
#define LAB_GPS_SRC_USB            2u

typedef struct {
    uint32_t epoch_sec;
    int32_t  lat_1e7;
    int32_t  lon_1e7;
    int16_t  alt_m;
    uint8_t  status;
    uint8_t  pad;
} LabGpsFix;

typedef struct {
    volatile uint32_t lock;            /* <1 us IRQ-disabling spinlock (matches S5IrqSpinlock) */
    uint8_t           enabled;         /* 0=OFF, 1=ON (synced across BLE, USB-C PTP, UI, KV) */
    uint8_t           has_fix;         /* 1 while a valid fix is live in DC-S5 EXIF buffer */
    uint8_t           fw_dirty;        /* 1 from pre-apply until post-clear (POWER_OFF guard) */
    uint8_t           has_rx_ts;       /* 1 once last_rx_ms holds a valid monotonic timestamp */
    uint8_t           pending_op;      /* LAB_GPS_OP_* consumed exclusively on uiTSK */
    uint8_t           notify_pending;  /* 0=none, 1=ON, 2=OFF, 3=REFRESH (BLE notify queue) */
    uint8_t           refresh_sent;    /* 1 after 150 s BLE 0x03 nudge was emitted */
    uint8_t           kv_dirty;        /* 1 when enabled needs KV update on uiTSK */
    uint8_t           source;          /* LAB_GPS_SRC_* of active/pending fix */
    uint8_t           reconnect_armed; /* 1 after BLE connect while enabled==1, awaiting discovery */
    uint8_t           pad0[2];

    uint8_t           pending_pkt[16] __attribute__((aligned(4)));
    uint8_t           active_pkt[16]  __attribute__((aligned(4)));

    uint32_t          last_rx_ms;      /* SYSTIM ms when last valid fix arrived */
    uint32_t          epoch_sec;
    int32_t           lat_1e7;
    int32_t           lon_1e7;
    int16_t           alt_m;
    uint16_t          rx_count;
    uint16_t          drop_count;
    uint16_t          pad1;
} LabGpsState;

/* IRQ-disabling spinlock (matches S5IrqSpinlock in sdk/include/s5_sync.h).
 * Prevents uITRON strict-priority preemption livelock on same core; hold < 2 us, never sleep! */
static inline uint32_t lab_gps_lock(LabGpsState *g) {
#ifndef S5_HOST_TEST
    uint32_t cpsr = 0u;
    __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr) :: "memory");
    while (__sync_lock_test_and_set(&g->lock, 1u) != 0u)
        __asm__ volatile("yield" ::: "memory");
    s5_dmb_sy();
    return cpsr;
#else
    (void)g;
    return 0u;
#endif
}

static inline void lab_gps_unlock(LabGpsState *g, uint32_t cpsr) {
#ifndef S5_HOST_TEST
    s5_dmb_sy();
    __sync_lock_release(&g->lock);
    if ((cpsr & 0x80u) == 0u)
        __asm__ volatile("cpsie i" ::: "memory");
#else
    (void)g; (void)cpsr;
#endif
}

static inline void lab_gps_init(LabGpsState *g) {
    uint8_t *p = (uint8_t *)g;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*g); ++i) p[i] = 0u;
}

/* Strict byte-by-byte LE deserialization (safe under -mno-unaligned-access, zero signed-shift UB) */
static inline int lab_gps_parse_ble16(const uint8_t *raw, uint32_t len,
                                      uint8_t out_pkt16[16], LabGpsFix *out_fix) {
    if (!raw || !out_pkt16 || len < 16u) return -1;

    uint32_t epoch_sec = s5_rd_u32le(raw + 0u);
    uint32_t u_lat     = s5_rd_u32le(raw + 4u);
    uint32_t u_lon     = s5_rd_u32le(raw + 8u);
    uint16_t u_alt     = s5_rd_u16le(raw + 12u);
    uint8_t  status    = raw[14];

    int32_t lat_1e7 = (int32_t)u_lat;
    int32_t lon_1e7 = (int32_t)u_lon;
    int16_t alt_m   = (int16_t)u_alt;

    /* DC-S5 0x066F0C58 requires status == 'A' (0x41) */
    if (status != 0x41u) return -2;
    /* Guard 0x066F0C58 against u32 overflow on (epoch_sec + 432000) */
    if (epoch_sec > LAB_GPS_EPOCH_MAX) return -3;
    /* Guard 0x066F0C58 against out-of-range coordinates or INT32_MIN negation */
    if (lat_1e7 < -LAB_GPS_LAT_MAX_1E7 || lat_1e7 > LAB_GPS_LAT_MAX_1E7) return -4;
    if (lon_1e7 < -LAB_GPS_LON_MAX_1E7 || lon_1e7 > LAB_GPS_LON_MAX_1E7) return -5;
    /* Reject LUMIX Lab C2538k2.s(null) Null-Island (0.0, 0.0) fallback packet */
    if (lat_1e7 == 0 && lon_1e7 == 0) return -6;

    s5_wr_u32le(out_pkt16 + 0u,  epoch_sec);
    s5_wr_u32le(out_pkt16 + 4u,  u_lat);
    s5_wr_u32le(out_pkt16 + 8u,  u_lon);
    s5_wr_u16le(out_pkt16 + 12u, u_alt);
    out_pkt16[14] = 0x41u; /* 'A' */
    out_pkt16[15] = 0x00u;

    if (out_fix) {
        out_fix->epoch_sec = epoch_sec;
        out_fix->lat_1e7   = lat_1e7;
        out_fix->lon_1e7   = lon_1e7;
        out_fix->alt_m     = alt_m;
        out_fix->status    = 0x41u;
        out_fix->pad       = 0x00u;
    }
    return 0;
}

/* Parse LUMIX Lab USB-C PTP 0x9411 (LumixSendGPSData, 30B LE) into canonical 16B BLE packet */
static inline int lab_gps_parse_ptp30(const uint8_t *raw, uint32_t len,
                                      uint8_t out_pkt16[16], LabGpsFix *out_fix) {
    if (!raw || !out_pkt16 || len < 28u) return -1;

    uint32_t tag  = s5_rd_u32le(raw + 0u);
    uint32_t plen = s5_rd_u32le(raw + 4u);
    if (tag != LAB_GPS_PTP_TAG_CHANGE || plen < 20u || plen > len - 8u) return -2;

    uint16_t status16 = s5_rd_u16le(raw + 26u);
    /* u0.java encodes 'A' (0x0041) for GPS and '4' (0x0034) for network; 'V' (0x0056) is invalid.
     * Normalize '4' -> 'A' so DC-S5 0x066F0C58 accepts network fixes identically to BLE. */
    uint8_t norm_status = 0u;
    if (status16 == 0x0041u || status16 == 0x0034u)
        norm_status = 0x41u;
    else
        return -3;

    uint8_t tmp16[16] __attribute__((aligned(4)));
    for (uint32_t i = 0u; i < 14u; ++i) tmp16[i] = raw[12u + i];
    tmp16[14] = norm_status;
    tmp16[15] = 0x00u;
    return lab_gps_parse_ble16(tmp16, 16u, out_pkt16, out_fix);
}

/* Stage a validated 16B packet from BLE or USB-C PTP for uiTSK single-writer apply */
static inline int lab_gps_stage_pkt(LabGpsState *g, const uint8_t pkt16[16],
                                    const LabGpsFix *fix, uint8_t src, uint32_t now_ms) {
    if (!g || !pkt16 || !fix) return -1;
    uint32_t fl = lab_gps_lock(g);
    if (!g->enabled) {
        lab_gps_unlock(g, fl);
        return -2;
    }
    for (uint32_t i = 0u; i < 16u; ++i) g->pending_pkt[i] = pkt16[i];
    g->epoch_sec    = fix->epoch_sec;
    g->lat_1e7      = fix->lat_1e7;
    g->lon_1e7      = fix->lon_1e7;
    g->alt_m        = fix->alt_m;
    g->last_rx_ms   = now_ms;
    g->has_rx_ts    = (now_ms != 0u) ? 1u : 0u;
    g->source       = src;
    g->refresh_sent = 0u;
    g->pending_op   = LAB_GPS_OP_APPLY;
    g->rx_count++;
    lab_gps_unlock(g, fl);
    return 0;
}

static inline int lab_gps_stage_ble16(LabGpsState *g, const uint8_t *raw, uint32_t len, uint32_t now_ms) {
    if (!g) return -1;
    uint8_t pkt16[16] __attribute__((aligned(4)));
    LabGpsFix fix;
    int rc = lab_gps_parse_ble16(raw, len, pkt16, &fix);
    if (rc != 0) {
        uint32_t fl = lab_gps_lock(g);
        g->drop_count++;
        lab_gps_unlock(g, fl);
        return rc;
    }
    return lab_gps_stage_pkt(g, pkt16, &fix, LAB_GPS_SRC_BLE, now_ms);
}

static inline int lab_gps_stage_ptp30(LabGpsState *g, const uint8_t *raw, uint32_t len, uint32_t now_ms) {
    if (!g) return -1;
    uint8_t pkt16[16] __attribute__((aligned(4)));
    LabGpsFix fix;
    int rc = lab_gps_parse_ptp30(raw, len, pkt16, &fix);
    if (rc != 0) {
        uint32_t fl = lab_gps_lock(g);
        g->drop_count++;
        lab_gps_unlock(g, fl);
        return rc;
    }
    return lab_gps_stage_pkt(g, pkt16, &fix, LAB_GPS_SRC_USB, now_ms);
}

/* Request clearing DC-S5 native GPS state on next uiTSK tick.
 * If only_src != LAB_GPS_SRC_NONE, clears only when active/pending source matches only_src. */
static inline void lab_gps_stage_clear(LabGpsState *g, uint8_t only_src) {
    if (!g) return;
    uint32_t fl = lab_gps_lock(g);
    if (only_src == LAB_GPS_SRC_NONE || g->source == only_src) {
        if (g->has_fix || g->fw_dirty || g->pending_op == LAB_GPS_OP_APPLY || g->source != LAB_GPS_SRC_NONE) {
            g->pending_op   = LAB_GPS_OP_CLEAR;
            g->source       = LAB_GPS_SRC_NONE;
            g->refresh_sent = 0u;
        }
    }
    lab_gps_unlock(g, fl);
}

/* Change enabled flag atomically (from BLE, USB-C PTP, or Luminol UI).
 * Always overwrites notify_pending so a stale queued notification can never flip
 * the peer's toggle back to an obsolete state. */
static inline void lab_gps_set_enabled_state(LabGpsState *g, uint8_t enable,
                                             uint8_t queue_ble_notify, uint8_t mark_kv_dirty) {
    if (!g) return;
    uint8_t en = enable ? 1u : 0u;
    uint32_t fl = lab_gps_lock(g);
    g->enabled         = en;
    g->reconnect_armed = 0u;
    g->refresh_sent    = 0u;
    g->notify_pending  = queue_ble_notify ? (en ? 1u : 2u) : 0u;
    if (mark_kv_dirty) g->kv_dirty = 1u;
    if (!en) {
        g->source     = LAB_GPS_SRC_NONE;
        g->pending_op = LAB_GPS_OP_CLEAR;
    }
    lab_gps_unlock(g, fl);
}

/* Direct DC-S5 native firmware invocation (MUST only be called from uiTSK single writer!). */
#ifdef S5_HOST_TEST
static uint32_t s_lab_gps_host_apply_calls = 0u;
static uint32_t s_lab_gps_host_clear_calls = 0u;
static uint8_t  s_lab_gps_host_valid       = 0u;
static uint8_t  s_lab_gps_host_last_pkt[16];

static inline int32_t lab_gps_fw_apply(const uint8_t *pkt16) {
    if (pkt16) {
        s_lab_gps_host_apply_calls++;
        s_lab_gps_host_valid = 1u;
        for (uint32_t i = 0u; i < 16u; ++i) s_lab_gps_host_last_pkt[i] = pkt16[i];
    } else {
        s_lab_gps_host_clear_calls++;
        s_lab_gps_host_valid = 0u;
        for (uint32_t i = 0u; i < 16u; ++i) s_lab_gps_host_last_pkt[i] = 0u;
    }
    return 1;
}

static inline void lab_gps_fw_clear_poweroff(void) {
    s_lab_gps_host_clear_calls++;
    s_lab_gps_host_valid = 0u;
}
#else
static inline int32_t lab_gps_fw_apply(const uint8_t *pkt16) {
    typedef int32_t (*fw_gps_apply_fn)(const uint8_t *);
    return ((fw_gps_apply_fn)(uintptr_t)(LAB_GPS_VA_APPLY_16B | 1u))(pkt16);
}

/* Pure-RAM power-off clear (dram_sleep safe: zero OSD/UI calls, zero VFS/NAND I/O).
 * Clears both EXIF double-buffer slots so an interrupted publish can never leave valid data. */
static inline void lab_gps_fw_clear_poweroff(void) {
    *(volatile uint8_t *)(uintptr_t)LAB_GPS_VA_VALID_FLAG = 0u;
    if (*(const volatile uint8_t *)(uintptr_t)LAB_GPS_VA_EXIF_CTRL != 0u) {
        for (uint32_t slot = 0u; slot < 2u; ++slot) {
            uint32_t slot_va = LAB_GPS_VA_EXIF_DBUF + slot * LAB_GPS_EXIF_SLOT_SIZE;
            *(volatile uint32_t *)(uintptr_t)(slot_va + 0x000u) = 0u;
            *(volatile uint32_t *)(uintptr_t)(slot_va + 0x358u) = 0u;
        }
    }
    s5_dmb_sy();
}
#endif

/* Consume any pending APPLY/CLEAR op on uiTSK (sole writer to 0x066F0D72).
 * Returns 1 if firmware GPS state changed. */
static __attribute__((noinline, unused)) int lab_gps_service_pending_on_ui(LabGpsState *g, uint32_t hw_now_ms) {
    if (!g) return 0;
    uint8_t op = LAB_GPS_OP_NONE;
    uint8_t pkt[16] __attribute__((aligned(4)));

    uint32_t fl = lab_gps_lock(g);
    op = g->pending_op;
    if (op != LAB_GPS_OP_NONE) {
        g->pending_op = LAB_GPS_OP_NONE;
        if (op == LAB_GPS_OP_APPLY) {
            g->fw_dirty = 1u; /* Arm POWER_OFF guard before touching 0x08CC1E7E / 0x08D0B800 */
            for (uint32_t i = 0u; i < 16u; ++i) pkt[i] = g->pending_pkt[i];
        }
    }
    lab_gps_unlock(g, fl);

    if (op == LAB_GPS_OP_APPLY) {
        int32_t rc = lab_gps_fw_apply(pkt);
        fl = lab_gps_lock(g);
        if (rc != 0) {
            for (uint32_t i = 0u; i < 16u; ++i) g->active_pkt[i] = pkt[i];
            if (!g->has_rx_ts && hw_now_ms != 0u) {
                g->last_rx_ms = hw_now_ms;
                g->has_rx_ts  = 1u;
            }
            if (g->pending_op != LAB_GPS_OP_CLEAR)
                g->has_fix = 1u;
        } else if (!g->has_fix && g->pending_op == LAB_GPS_OP_NONE) {
            g->fw_dirty = 0u;
        }
        lab_gps_unlock(g, fl);
        return (rc != 0) ? 1 : 0;
    }
    if (op == LAB_GPS_OP_CLEAR) {
        (void)lab_gps_fw_apply(0);
        fl = lab_gps_lock(g);
        if (g->pending_op != LAB_GPS_OP_APPLY) {
            g->has_fix   = 0u;
            g->fw_dirty  = 0u;
            g->has_rx_ts = 0u;
            for (uint32_t i = 0u; i < 16u; ++i) g->active_pkt[i] = 0u;
        }
        lab_gps_unlock(g, fl);
        return 1;
    }
    return 0;
}

/* Synchronous full clear ONLY for quiesced hot-unload teardown (S5_DEINIT_UNLOAD). */
static inline void lab_gps_clear_now_on_unload(LabGpsState *g) {
    if (!g) return;
    uint32_t fl = lab_gps_lock(g);
    int need_fw = (g->has_fix || g->fw_dirty ||
                   g->pending_op == LAB_GPS_OP_APPLY || g->pending_op == LAB_GPS_OP_CLEAR);
    g->has_fix         = 0u;
    g->fw_dirty        = 0u;
    g->has_rx_ts       = 0u;
    g->pending_op      = LAB_GPS_OP_NONE;
    g->notify_pending  = 0u;
    g->refresh_sent    = 0u;
    g->reconnect_armed = 0u;
    g->source          = LAB_GPS_SRC_NONE;
    for (uint32_t i = 0u; i < 16u; ++i) {
        g->pending_pkt[i] = 0u;
        g->active_pkt[i]  = 0u;
    }
    lab_gps_unlock(g, fl);
    if (need_fw) (void)lab_gps_fw_apply(0);
}

/* Pure integer formatter for Luminol UI INFO row (atomic IRQ-spinlock snapshot, zero float/libm). */
static inline void lab_gps_fmt_append_str(char *dst, uint32_t *p, uint32_t cap, const char *s) {
    while (s && *s && *p + 1u < cap) dst[(*p)++] = *s++;
    if (*p < cap) dst[*p] = '\0';
}

static inline void lab_gps_fmt_append_u32(char *dst, uint32_t *p, uint32_t cap, uint32_t v) {
    char t[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*p + 1u < cap) { dst[(*p)++] = '0'; dst[*p] = '\0'; }
        return;
    }
    while (v > 0u && n < sizeof(t)) { t[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0u && *p + 1u < cap) dst[(*p)++] = t[--n];
    if (*p < cap) dst[*p] = '\0';
}

static inline void lab_gps_fmt_append_deg4(char *dst, uint32_t *p, uint32_t cap,
                                           int32_t v_1e7, int32_t max_1e7, char pos_ch, char neg_ch) {
    if (v_1e7 < -max_1e7) v_1e7 = -max_1e7;
    if (v_1e7 >  max_1e7) v_1e7 =  max_1e7;
    char hemi = (v_1e7 < 0) ? neg_ch : pos_ch;
    uint32_t av = (uint32_t)((v_1e7 < 0) ? -v_1e7 : v_1e7);
    uint32_t deg  = av / 10000000u;
    uint32_t frac = (av % 10000000u) / 1000u; /* 0000..9999 */
    lab_gps_fmt_append_u32(dst, p, cap, deg);
    if (*p + 1u < cap) { dst[(*p)++] = '.'; dst[*p] = '\0'; }
    char f4[5];
    f4[0] = (char)('0' + ((frac / 1000u) % 10u));
    f4[1] = (char)('0' + ((frac / 100u)  % 10u));
    f4[2] = (char)('0' + ((frac / 10u)   % 10u));
    f4[3] = (char)('0' + (frac % 10u));
    f4[4] = '\0';
    lab_gps_fmt_append_str(dst, p, cap, f4);
    if (*p + 1u < cap) { dst[(*p)++] = hemi; dst[*p] = '\0'; }
}

static inline void lab_gps_fmt_status_tr(LabGpsState *g, uint32_t now_ms,
                                         int transport_ready,
                                         const char *str_off,
                                         const char *str_wait_fix,
                                         const char *str_wait_link,
                                         char *buf, uint32_t cap) {
    if (!buf || cap < 2u) return;
    if (!str_off)       str_off       = "Off";
    if (!str_wait_fix)  str_wait_fix  = "Waiting for GPS...";
    if (!str_wait_link) str_wait_link = "On (BLE/USB)";
    uint32_t p = 0u;
    buf[0] = '\0';
    if (!g) {
        lab_gps_fmt_append_str(buf, &p, cap, str_off);
        return;
    }

    uint32_t fl = lab_gps_lock(g);
    uint8_t  enabled    = g->enabled;
    uint8_t  has_fix    = g->has_fix;
    uint8_t  has_rx_ts  = g->has_rx_ts;
    int32_t  lat_1e7    = g->lat_1e7;
    int32_t  lon_1e7    = g->lon_1e7;
    uint32_t last_rx_ms = g->last_rx_ms;
    lab_gps_unlock(g, fl);

    if (!enabled) {
        lab_gps_fmt_append_str(buf, &p, cap, str_off);
        return;
    }
    if (!has_fix) {
        lab_gps_fmt_append_str(buf, &p, cap, transport_ready ? str_wait_fix : str_wait_link);
        return;
    }
    lab_gps_fmt_append_deg4(buf, &p, cap, lat_1e7, LAB_GPS_LAT_MAX_1E7, 'N', 'S');
    lab_gps_fmt_append_str(buf, &p, cap, " ");
    lab_gps_fmt_append_deg4(buf, &p, cap, lon_1e7, LAB_GPS_LON_MAX_1E7, 'E', 'W');
    if (now_ms != 0u && has_rx_ts) {
        int32_t delta = (int32_t)(now_ms - last_rx_ms);
        uint32_t age_s = (delta > 0) ? ((uint32_t)delta / 1000u) : 0u;
        if (age_s > 999u) age_s = 999u;
        lab_gps_fmt_append_str(buf, &p, cap, " ");
        lab_gps_fmt_append_u32(buf, &p, cap, age_s);
        lab_gps_fmt_append_str(buf, &p, cap, "s");
    }
}

static inline void lab_gps_fmt_status(LabGpsState *g, uint32_t now_ms,
                                      int transport_ready, char *buf, uint32_t cap) {
    lab_gps_fmt_status_tr(g, now_ms, transport_ready, 0, 0, 0, buf, cap);
}

#endif /* S5_LAB_GPS_H */
