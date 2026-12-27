#ifndef S5_GEO_CORE_H
#define S5_GEO_CORE_H

/* ============================================================================
 * s5_geo_core.h — Lightweight BLE Geotag & Auto Clock Sync Core Engine
 *
 * Bridges a minimal 3-characteristic BLE GATT service directly to DC-S5 V2.90
 * native RTOS firmware entry points (no pixel pipeline / EXIF hook overhead):
 *
 *   1. Native EXIF GPS IFD + OSD GPS icon (JPEG & RAW/RW2):
 *        0x066F0D72 (Thumb 0x066F0D73): int32_t s5_fw_gps_apply_16b(const uint8_t *pkt16)
 *        Updates *(u8*)0x08CC1E7E, notifies OSD (0x0683291C), and publishes the
 *        1,424B EXIF GPS IFD block into lockless double buffer @ 0x08D0B800.
 *        Passing NULL clears GPS valid state and EXIF validity flags.
 *
 *   2. Native RTC / TimeZone / DST / EXIF OffsetTime sync:
 *        0x06795AD8 s5_fw_clock_tz_to_area(int16_t tz_offset_min)
 *        0x08CC637E / 0x062B08FE Home area index (RAM + eep_ow mirror)
 *        0x064642EA s5_fw_clock_set_dst(uint8_t dst)
 *        0x06860286 s5_fw_clock_set_utc(const GeoClkDt12 *utc_dt, uint8_t area_idx)
 *        0x0686003C s5_fw_clock_refresh_local(void)
 *        0x06795E7C s5_fw_clock_sync_exif_tz(void)
 *
 * Wire Protocol (all packets <= 20 B -> single BLE 4.0 ATT PDU, zero fragmentation):
 *   Service UUID  : 7C4E0001-5A3B-4D9E-9F1A-6C8D2B4E0001 (placed in ADV_IND for iOS!)
 *   - GPS_FIX_WR  : 7C4E0002-5A3B-4D9E-9F1A-6C8D2B4E0001 (WRITE_NR | WRITE, 16B LE)
 *       [0..3]   u32 gps_epoch_sec  (UTC seconds since 1980-01-06 00:00:00)
 *       [4..7]   i32 lat_1e7        (lat_deg * 1e7, +N / -S)
 *       [8..11]  i32 lon_1e7        (lon_deg * 1e7, +E / -W)
 *       [12..13] i16 alt_m          (altitude in meters)
 *       [14]     u8  status         ('A' = 0x41 valid, 'V' = 0x56 clear fix)
 *       [15]     u8  pad            (0x00)
 *   - TIME_SYNC_WR: 7C4E0003-5A3B-4D9E-9F1A-6C8D2B4E0001 (WRITE | WRITE_NR, 10B LE)
 *       [0..1]   u16 utc_year       (2000..2099)
 *       [2]      u8  utc_month      (1..12)
 *       [3]      u8  utc_day        (1..31)
 *       [4]      u8  utc_hour       (0..23)
 *       [5]      u8  utc_minute     (0..59)
 *       [6]      u8  utc_second     (0..59)
 *       [7..8]   i16 tz_offset_min  (signed minutes from UTC, -720..+840)
 *       [9]      u8  dst            (0 = standard, 1 = DST active)
 *   - CAM_STATUS  : 7C4E0004-5A3B-4D9E-9F1A-6C8D2B4E0001 (READ | NOTIFY, 8B LE)
 *       [0]      u8  proto_ver      (1)
 *       [1]      u8  flags          (bit0=has_fix, bit1=clk_en, bit2=lp_active, bit3=gps_en)
 *       [2]      u8  cmd            (0=INFO, 1=NEED_FIX, 2=NEED_TIME, 3=TIME_ACK)
 *       [3]      u8  age_div2       (fix age / 2s, 0..254; 0xFF if no fix)
 *       [4..5]   u16 gps_rx_count   (LE)
 *       [6..7]   u16 clk_sync_count (LE)
 * ============================================================================ */

#include <stdint.h>
#include "common/s5_common.h"

/* Verified DC-S5 V2.90 firmware addresses (also registered in registry/s5_v29.json) */
#define GEO_VA_GPS_APPLY_16B       0x066F0D72u
#define GEO_VA_GPS_VALID_FLAG      0x08CC1E7Eu
#define GEO_VA_GPS_EXIF_CTRL       0x08AA78B0u
#define GEO_VA_GPS_EXIF_DBUF       0x08D0B800u
#define GEO_GPS_EXIF_SLOT_SIZE     0x00000590u /* 1,424 B per ExifGpsOut slot */

#define GEO_VA_CLK_SET_DST         0x064642EAu
#define GEO_VA_CLK_TZ_TO_AREA      0x06795AD8u
#define GEO_VA_CLK_SYNC_EXIF_TZ    0x06795E7Cu
#define GEO_VA_CLK_REFRESH_LOCAL   0x0686003Cu
#define GEO_VA_CLK_SET_UTC         0x06860286u
#define GEO_VA_CLK_HOME_AREA_RAM   0x08CC637Eu
#define GEO_VA_CLK_HOME_AREA_EEP   0x062B08FEu
#define GEO_VA_RTC_LOCAL           0x08AA047Au /* Live local RTC: u16 y, u8 mo, d, h, mi, s */

/* Validation & timing invariants */
#define GEO_PROTO_VERSION          1u
#define GEO_LAT_MAX_1E7            900000000   /* +/- 90.0000000 deg */
#define GEO_LON_MAX_1E7            1800000000  /* +/- 180.0000000 deg */
#define GEO_EPOCH_MAX              0xFFF9687Fu /* 0xFFFFFFFFu - 432000u (5d offset in 0x066F0C58) */
#define GEO_TZ_MIN_LO              (-720)      /* UTC-12:00 */
#define GEO_TZ_MIN_HI              840         /* UTC+14:00 */

#define GEO_GPS_REFRESH_MS         180000u     /* Send gentle NEED_FIX notify after 3 min without fix (never clears EXIF) */

/* Status characteristic flags & commands */
#define GEO_ST_F_HAS_FIX           (1u << 0)
#define GEO_ST_F_CLK_EN            (1u << 1)
#define GEO_ST_F_LP_ACTIVE         (1u << 2)
#define GEO_ST_F_GPS_EN            (1u << 3)

#define GEO_CMD_INFO               0x00u
#define GEO_CMD_NEED_FIX           0x01u
#define GEO_CMD_NEED_TIME          0x02u
#define GEO_CMD_TIME_ACK           0x03u

#define GEO_OP_NONE                0u
#define GEO_OP_APPLY               1u
#define GEO_OP_CLEAR               2u

typedef struct {
    uint32_t epoch_sec;
    int32_t  lat_1e7;
    int32_t  lon_1e7;
    int16_t  alt_m;
    uint8_t  status;
    uint8_t  pad;
} GeoFix;

typedef struct {
    uint16_t year;   /* 2000..2099 */
    uint8_t  month;  /* 1..12 */
    uint8_t  day;    /* 1..31 */
    uint8_t  hour;   /* 0..23 */
    uint8_t  minute; /* 0..59 */
    uint8_t  second; /* 0..59 */
    uint8_t  pad0;
    uint16_t pad1;
    uint16_t pad2;
} GeoClkDt12;

_Static_assert(sizeof(GeoClkDt12) == 12u, "GeoClkDt12 must match DC-S5 12B RTC struct");

typedef struct {
    volatile uint32_t lock;
    uint8_t           enabled;        /* 0=OFF, 1=ON */
    uint8_t           clk_enabled;    /* 0=OFF, 1=ON (default ON) */
    uint8_t           has_fix;        /* 1 while valid fix is published in DC-S5 EXIF buffer */
    uint8_t           fw_dirty;       /* 1 from pre-apply until post-clear (POWER_OFF guard) */
    uint8_t           has_rx_ts;      /* 1 once last_rx_ms holds a valid monotonic timestamp */
    uint8_t           pending_gps_op; /* GEO_OP_* */
    uint8_t           pending_clk;    /* 1 when UTC+TZ+DST awaits uiTSK apply */
    uint8_t           refresh_sent;   /* 1 after 150 s NEED_FIX notification sent */
    uint8_t           clk_dst;
    uint8_t           pad0[3];

    uint8_t           pending_pkt[16] __attribute__((aligned(4)));
    uint8_t           active_pkt[16]  __attribute__((aligned(4)));
    GeoClkDt12        pending_dt      __attribute__((aligned(4)));

    int16_t           clk_tz_min;
    int16_t           alt_m;
    uint32_t          last_rx_ms;
    uint32_t          epoch_sec;
    int32_t           lat_1e7;
    int32_t           lon_1e7;
    uint16_t          gps_rx_count;
    uint16_t          clk_sync_count;
    uint16_t          drop_count;
    uint8_t           has_clk_ts;
    uint8_t           last_gps_rtc_ok;
    uint8_t           last_gps_h;
    uint8_t           last_gps_m;
    uint8_t           last_gps_s;
    uint8_t           last_clk_rtc_ok;
    uint8_t           last_clk_h;
    uint8_t           last_clk_m;
    uint8_t           last_clk_s;
    uint8_t           pad1;
    uint32_t          last_clk_ms;
    uint32_t          last_sync_ms;
    uint32_t          last_nudge_ms;
    uint8_t           has_any_gps_ts;
    /* Lock-protected snapshot of BLE link state for lock-free UI/HUD readers */
    uint8_t           link_connected;
    uint8_t           link_cp_state;
    uint8_t           link_lease_busy;
    int8_t            link_bt_err;
    uint16_t          link_interval;
    uint16_t          link_latency;
} GeoCoreState;

/* IRQ-disabling spinlock (<2 us hold, zero priority inversion on uITRON) */
static inline uint32_t geo_core_lock(GeoCoreState *s) {
#ifndef S5_HOST_TEST
    uint32_t cpsr = 0u;
    __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr) :: "memory");
    while (__sync_lock_test_and_set(&s->lock, 1u) != 0u)
        __asm__ volatile("yield" ::: "memory");
    s5_dmb_sy();
    return cpsr;
#else
    (void)s;
    return 0u;
#endif
}

static inline void geo_core_unlock(GeoCoreState *s, uint32_t cpsr) {
#ifndef S5_HOST_TEST
    s5_dmb_sy();
    __sync_lock_release(&s->lock);
    if ((cpsr & 0x80u) == 0u)
        __asm__ volatile("cpsie i" ::: "memory");
#else
    (void)s; (void)cpsr;
#endif
}

static inline void geo_core_init(GeoCoreState *s) {
    uint8_t *p = (uint8_t *)s;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*s); ++i) p[i] = 0u;
    s->clk_enabled = 1u;
}

/* ==================== Packet Parsers (byte-by-byte LE) ===================== */

/* Parse 16B GPS fix packet.
 * Returns:
 *   0  : valid 'A' fix (out_pkt16 normalized, pad=0)
 *   1  : explicit clear request (status == 'V' / 0x56)
 *  <0  : invalid / rejected packet */
static inline int geo_parse_gps16(const uint8_t *raw, uint32_t len,
                                  uint8_t out_pkt16[16], GeoFix *out_fix) {
    if (!raw || !out_pkt16 || len < 16u) return -1;

    uint8_t status = raw[14];
    if (status == 0x56u) /* 'V' = explicit clear fix */
        return 1;
    if (status != 0x41u) /* DC-S5 0x066F0C58 requires 'A' (0x41) */
        return -2;

    uint32_t epoch_sec = s5_rd_u32le(raw + 0u);
    uint32_t u_lat     = s5_rd_u32le(raw + 4u);
    uint32_t u_lon     = s5_rd_u32le(raw + 8u);
    uint16_t u_alt     = s5_rd_u16le(raw + 12u);

    int32_t lat_1e7 = (int32_t)u_lat;
    int32_t lon_1e7 = (int32_t)u_lon;
    int16_t alt_m   = (int16_t)u_alt;

    if (epoch_sec > GEO_EPOCH_MAX) return -3;
    if (lat_1e7 < -GEO_LAT_MAX_1E7 || lat_1e7 > GEO_LAT_MAX_1E7) return -4;
    if (lon_1e7 < -GEO_LON_MAX_1E7 || lon_1e7 > GEO_LON_MAX_1E7) return -5;
    if (lat_1e7 == 0 && lon_1e7 == 0) return -6; /* Reject Null Island (0,0) */

    s5_wr_u32le(out_pkt16 + 0u,  epoch_sec);
    s5_wr_u32le(out_pkt16 + 4u,  u_lat);
    s5_wr_u32le(out_pkt16 + 8u,  u_lon);
    s5_wr_u16le(out_pkt16 + 12u, u_alt);
    out_pkt16[14] = 0x41u;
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

static inline int geo_valid_ymdhms(uint32_t y, uint32_t mo, uint32_t d,
                                   uint32_t hh, uint32_t mm, uint32_t ss) {
    if (y < 2000u || y > 2099u) return 0;
    if (mo < 1u || mo > 12u) return 0;
    static const uint8_t k_dim[12] = { 31u, 28u, 31u, 30u, 31u, 30u, 31u, 31u, 30u, 31u, 30u, 31u };
    uint32_t max_d = k_dim[mo - 1u];
    if (mo == 2u && ((y % 4u) == 0u && (((y % 100u) != 0u) || ((y % 400u) == 0u))))
        max_d = 29u;
    if (d < 1u || d > max_d) return 0;
    if (hh > 23u || mm > 59u || ss > 59u) return 0;
    return 1;
}

static inline int geo_parse_time10(const uint8_t *raw, uint32_t len,
                                   GeoClkDt12 *out_dt, int16_t *out_tz_min, uint8_t *out_dst) {
    if (!raw || !out_dt || !out_tz_min || !out_dst || len < 10u) return -1;
    uint16_t y   = s5_rd_u16le(raw + 0u);
    uint8_t  mo  = raw[2];
    uint8_t  d   = raw[3];
    uint8_t  hh  = raw[4];
    uint8_t  mm  = raw[5];
    uint8_t  ss  = raw[6];
    int16_t  tz  = (int16_t)s5_rd_u16le(raw + 7u);
    uint8_t  dst = raw[9];

    if (!geo_valid_ymdhms(y, mo, d, hh, mm, ss)) return -2;
    if (tz < GEO_TZ_MIN_LO || tz > GEO_TZ_MIN_HI) return -3;
    if (dst > 1u) return -4;

    out_dt->year   = y;
    out_dt->month  = mo;
    out_dt->day    = d;
    out_dt->hour   = hh;
    out_dt->minute = mm;
    out_dt->second = ss;
    out_dt->pad0   = 0u;
    out_dt->pad1   = 0u;
    out_dt->pad2   = 0u;
    *out_tz_min    = tz;
    *out_dst       = dst;
    return 0;
}

/* ==================== Staging (BLE / UI Producers) ========================= */

static inline int geo_stage_gps16(GeoCoreState *s, const uint8_t *raw, uint32_t len, uint32_t now_ms) {
    if (!s) return -1;
    uint8_t pkt16[16] __attribute__((aligned(4)));
    GeoFix fix;
    int prc = geo_parse_gps16(raw, len, pkt16, &fix);
    uint32_t fl = geo_core_lock(s);
    if (!s->enabled) {
        geo_core_unlock(s, fl);
        return -7;
    }
    if (prc == 1) {
        if (s->has_fix || s->fw_dirty || s->pending_gps_op == GEO_OP_APPLY)
            s->pending_gps_op = GEO_OP_CLEAR;
        s->refresh_sent = 0u;
        geo_core_unlock(s, fl);
        return 1;
    }
    if (prc != 0) {
        s->drop_count++;
        geo_core_unlock(s, fl);
        return prc;
    }
    for (uint32_t i = 0u; i < 16u; ++i) s->pending_pkt[i] = pkt16[i];
    s->epoch_sec      = fix.epoch_sec;
    s->lat_1e7        = fix.lat_1e7;
    s->lon_1e7        = fix.lon_1e7;
    s->alt_m          = fix.alt_m;
    s->last_rx_ms     = now_ms;
    s->has_rx_ts      = (now_ms != 0u) ? 1u : 0u;
    s->refresh_sent   = 0u;
    s->pending_gps_op = GEO_OP_APPLY;
    s->gps_rx_count++;
    geo_core_unlock(s, fl);
    return 0;
}

static inline int geo_stage_time10(GeoCoreState *s, const uint8_t *raw, uint32_t len) {
    if (!s) return -1;
    GeoClkDt12 dt;
    int16_t tz_min = 0;
    uint8_t dst = 0u;
    int prc = geo_parse_time10(raw, len, &dt, &tz_min, &dst);
    uint32_t fl = geo_core_lock(s);
    if (!s->enabled || !s->clk_enabled) {
        geo_core_unlock(s, fl);
        return -7;
    }
    if (prc != 0) {
        s->drop_count++;
        geo_core_unlock(s, fl);
        return prc;
    }
    s->pending_dt  = dt;
    s->clk_tz_min  = tz_min;
    s->clk_dst     = dst;
    s->pending_clk = 1u;
    geo_core_unlock(s, fl);
    return 0;
}

static inline void geo_stage_clear_fix(GeoCoreState *s) {
    if (!s) return;
    uint32_t fl = geo_core_lock(s);
    if (s->has_fix || s->fw_dirty || s->pending_gps_op == GEO_OP_APPLY) {
        s->pending_gps_op = GEO_OP_CLEAR;
        s->refresh_sent   = 0u;
    }
    geo_core_unlock(s, fl);
}

/* ==================== Firmware Bridge (uiTSK Single Consumer) ============== */

#ifdef S5_HOST_TEST
static uint32_t   s_geo_host_gps_apply_calls = 0u;
static uint32_t   s_geo_host_gps_clear_calls = 0u;
static uint8_t    s_geo_host_gps_valid       = 0u;
static uint8_t    s_geo_host_last_pkt[16];
static uint32_t   s_geo_host_clk_calls       = 0u;
static uint8_t    s_geo_host_clk_area        = 0u;
static uint8_t    s_geo_host_clk_dst         = 0u;
static GeoClkDt12 s_geo_host_clk_dt;

static inline int32_t geo_fw_gps_apply(const uint8_t *pkt16) {
    if (pkt16) {
        s_geo_host_gps_apply_calls++;
        s_geo_host_gps_valid = 1u;
        for (uint32_t i = 0u; i < 16u; ++i) s_geo_host_last_pkt[i] = pkt16[i];
    } else {
        s_geo_host_gps_clear_calls++;
        s_geo_host_gps_valid = 0u;
        for (uint32_t i = 0u; i < 16u; ++i) s_geo_host_last_pkt[i] = 0u;
    }
    return 1;
}

static inline void geo_fw_gps_clear_poweroff(void) {
    s_geo_host_gps_clear_calls++;
    s_geo_host_gps_valid = 0u;
}

static inline void geo_fw_clk_apply_utc(const GeoClkDt12 *dt, int16_t tz_min, uint8_t dst) {
    s_geo_host_clk_calls++;
    s_geo_host_clk_area = (tz_min == 480) ? 13u : ((tz_min == -300) ? 32u : 0u);
    s_geo_host_clk_dst  = dst ? 1u : 0u;
    s_geo_host_clk_dt   = *dt;
}

static inline int geo_read_local_hms(uint8_t *h, uint8_t *m, uint8_t *s) {
    if (h) *h = 12u;
    if (m) *m = 34u;
    if (s) *s = 56u;
    return 1;
}
#else
static inline int geo_read_local_hms(uint8_t *h, uint8_t *m, uint8_t *s) {
    const volatile uint8_t *rtc = (const volatile uint8_t *)(uintptr_t)GEO_VA_RTC_LOCAL;
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        uint8_t a[7], b[7];
        for (uint32_t i = 0u; i < 7u; ++i) a[i] = rtc[i];
        s5_dmb_sy();
        for (uint32_t i = 0u; i < 7u; ++i) b[i] = rtc[i];
        int same = 1;
        for (uint32_t i = 0u; i < 7u; ++i) {
            if (a[i] != b[i]) { same = 0; break; }
        }
        if (!same) continue;
        uint16_t y = (uint16_t)a[0] | ((uint16_t)a[1] << 8);
        if (!geo_valid_ymdhms(y, a[2], a[3], a[4], a[5], a[6])) return 0;
        if (h) *h = a[4];
        if (m) *m = a[5];
        if (s) *s = a[6];
        return 1;
    }
    return 0;
}
static inline int32_t geo_fw_gps_apply(const uint8_t *pkt16) {
    typedef int32_t (*fw_gps_apply_fn)(const uint8_t *);
    return ((fw_gps_apply_fn)(uintptr_t)(GEO_VA_GPS_APPLY_16B | 1u))(pkt16);
}

/* Pure-RAM power-off clear (dram_sleep safe: zero OSD/UI calls, zero SD I/O, zero sleep). */
static inline void geo_fw_gps_clear_poweroff(void) {
    *(volatile uint8_t *)(uintptr_t)GEO_VA_GPS_VALID_FLAG = 0u;
    if (*(const volatile uint8_t *)(uintptr_t)GEO_VA_GPS_EXIF_CTRL != 0u) {
        for (uint32_t slot = 0u; slot < 2u; ++slot) {
            uint32_t slot_va = GEO_VA_GPS_EXIF_DBUF + slot * GEO_GPS_EXIF_SLOT_SIZE;
            *(volatile uint32_t *)(uintptr_t)(slot_va + 0x000u) = 0u;
            *(volatile uint32_t *)(uintptr_t)(slot_va + 0x358u) = 0u;
        }
    }
    s5_dmb_sy();
}

static inline void geo_fw_clk_apply_utc(const GeoClkDt12 *dt, int16_t tz_min, uint8_t dst) {
    typedef uint8_t (*tz_to_area_fn)(int16_t);
    typedef void    (*set_dst_fn)(uint8_t);
    typedef void    (*set_utc_fn)(const GeoClkDt12 *, uint8_t);
    typedef void    (*void_fn)(void);

    uint8_t area = ((tz_to_area_fn)(uintptr_t)(GEO_VA_CLK_TZ_TO_AREA | 1u))(tz_min);
    if (area > 39u) area = 39u;

    *(volatile uint8_t *)(uintptr_t)GEO_VA_CLK_HOME_AREA_RAM = area;
    *(volatile uint8_t *)(uintptr_t)GEO_VA_CLK_HOME_AREA_EEP = area;
    s5_dmb_sy();

    ((set_dst_fn)(uintptr_t)(GEO_VA_CLK_SET_DST | 1u))(dst ? 1u : 0u);
    ((set_utc_fn)(uintptr_t)(GEO_VA_CLK_SET_UTC | 1u))(dt, area);
    ((void_fn)(uintptr_t)(GEO_VA_CLK_REFRESH_LOCAL | 1u))();
    ((void_fn)(uintptr_t)(GEO_VA_CLK_SYNC_EXIF_TZ | 1u))();
}
#endif

/* Service staged GPS + Clock operations on uiTSK (sole writer to 0x066F0D72 & RTC).
 * Returns bitmask: bit0 = GPS changed, bit1 = Clock synced. */
static __attribute__((noinline, unused)) uint32_t geo_service_on_ui(GeoCoreState *s, uint32_t hw_now_ms) {
    if (!s) return 0u;
    uint8_t gps_op = GEO_OP_NONE;
    uint8_t do_clk = 0u;
    uint8_t pkt[16] __attribute__((aligned(4)));
    GeoClkDt12 dt __attribute__((aligned(4)));
    int16_t tz_min = 0;
    uint8_t dst = 0u;

    uint32_t fl = geo_core_lock(s);
    gps_op = s->pending_gps_op;
    if (gps_op != GEO_OP_NONE) {
        s->pending_gps_op = GEO_OP_NONE;
        if (gps_op == GEO_OP_APPLY) {
            s->fw_dirty = 1u; /* Arm POWER_OFF guard before touching firmware GPS RAM */
            for (uint32_t i = 0u; i < 16u; ++i) pkt[i] = s->pending_pkt[i];
        }
    }
    if (s->pending_clk) {
        s->pending_clk = 0u;
        if (s->enabled && s->clk_enabled) {
            do_clk = 1u;
            dt     = s->pending_dt;
            tz_min = s->clk_tz_min;
            dst    = s->clk_dst;
        }
    }
    geo_core_unlock(s, fl);

    uint32_t res = 0u;
    if (gps_op == GEO_OP_APPLY) {
        int32_t rc = geo_fw_gps_apply(pkt);
        uint8_t rh = 0u, rm = 0u, rs = 0u;
        int rtc_ok = (rc != 0) ? geo_read_local_hms(&rh, &rm, &rs) : 0;
        fl = geo_core_lock(s);
        if (rc != 0) {
            for (uint32_t i = 0u; i < 16u; ++i) s->active_pkt[i] = pkt[i];
            if (!s->has_rx_ts && hw_now_ms != 0u) {
                s->last_rx_ms = hw_now_ms;
                s->has_rx_ts  = 1u;
            }
            if (hw_now_ms != 0u) {
                s->last_sync_ms   = hw_now_ms;
                s->has_any_gps_ts = 1u;
            }
            if (rtc_ok) {
                s->last_gps_h      = rh;
                s->last_gps_m      = rm;
                s->last_gps_s      = rs;
                s->last_gps_rtc_ok = 1u;
            }
            if (s->pending_gps_op != GEO_OP_CLEAR)
                s->has_fix = 1u;
            res |= 1u;
        } else if (!s->has_fix && s->pending_gps_op == GEO_OP_NONE) {
            s->fw_dirty = 0u;
        }
        geo_core_unlock(s, fl);
    } else if (gps_op == GEO_OP_CLEAR) {
        (void)geo_fw_gps_apply(0);
        fl = geo_core_lock(s);
        if (s->pending_gps_op != GEO_OP_APPLY) {
            s->has_fix         = 0u;
            s->fw_dirty        = 0u;
            s->has_rx_ts       = 0u;
            s->has_any_gps_ts  = 0u;
            s->last_sync_ms    = 0u;
            s->last_gps_rtc_ok = 0u;
            s->last_nudge_ms   = 0u;
            for (uint32_t i = 0u; i < 16u; ++i) s->active_pkt[i] = 0u;
        }
        geo_core_unlock(s, fl);
        res |= 1u;
    }

    if (do_clk) {
        geo_fw_clk_apply_utc(&dt, tz_min, dst);
        uint8_t ch = 0u, cm = 0u, cs = 0u;
        int crtc_ok = geo_read_local_hms(&ch, &cm, &cs);
        fl = geo_core_lock(s);
        s->clk_sync_count++;
        if (hw_now_ms != 0u) {
            s->last_clk_ms = hw_now_ms;
            s->has_clk_ts  = 1u;
        }
        if (crtc_ok) {
            s->last_clk_h      = ch;
            s->last_clk_m      = cm;
            s->last_clk_s      = cs;
            s->last_clk_rtc_ok = 1u;
        }
        geo_core_unlock(s, fl);
        res |= 2u;
    }
    return res;
}

/* Synchronous full clear for quiesced hot-unload (S5_DEINIT_UNLOAD). */
static inline void geo_clear_now_on_unload(GeoCoreState *s) {
    if (!s) return;
    uint32_t fl = geo_core_lock(s);
    int need_fw = (s->has_fix || s->fw_dirty ||
                   s->pending_gps_op == GEO_OP_APPLY || s->pending_gps_op == GEO_OP_CLEAR);
    s->has_fix         = 0u;
    s->fw_dirty        = 0u;
    s->has_rx_ts       = 0u;
    s->has_any_gps_ts  = 0u;
    s->last_sync_ms    = 0u;
    s->last_gps_rtc_ok = 0u;
    s->last_nudge_ms   = 0u;
    s->pending_gps_op  = GEO_OP_NONE;
    s->pending_clk     = 0u;
    s->refresh_sent    = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        s->pending_pkt[i] = 0u;
        s->active_pkt[i]  = 0u;
    }
    geo_core_unlock(s, fl);
    if (need_fw) (void)geo_fw_gps_apply(0);
}

/* Build 8-byte CAM_STATUS characteristic payload (LE). */
static inline void geo_pack_status8(GeoCoreState *s, uint32_t now_ms,
                                    uint8_t lp_active, uint8_t cmd, uint8_t out8[8]) {
    uint32_t fl = geo_core_lock(s);
    uint8_t  en       = s->enabled;
    uint8_t  clk_en   = s->clk_enabled;
    uint8_t  has_fix  = s->has_fix;
    uint8_t  has_ts   = s->has_rx_ts;
    uint32_t last_ms  = s->last_rx_ms;
    uint16_t gps_cnt  = s->gps_rx_count;
    uint16_t clk_cnt  = s->clk_sync_count;
    geo_core_unlock(s, fl);

    uint8_t flags = 0u;
    if (has_fix)   flags |= GEO_ST_F_HAS_FIX;
    if (clk_en)    flags |= GEO_ST_F_CLK_EN;
    if (lp_active) flags |= GEO_ST_F_LP_ACTIVE;
    if (en)        flags |= GEO_ST_F_GPS_EN;

    uint8_t age_div2 = 0xFFu;
    if (has_fix && has_ts && now_ms != 0u) {
        int32_t delta = (int32_t)(now_ms - last_ms);
        uint32_t age_s = (delta > 0) ? ((uint32_t)delta / 1000u) : 0u;
        uint32_t d2 = age_s >> 1;
        age_div2 = (d2 > 254u) ? 254u : (uint8_t)d2;
    }

    out8[0] = GEO_PROTO_VERSION;
    out8[1] = flags;
    out8[2] = cmd;
    out8[3] = age_div2;
    s5_wr_u16le(out8 + 4u, gps_cnt);
    s5_wr_u16le(out8 + 6u, clk_cnt);
}

/* ==================== Pure Integer UI Formatters =========================== */

static inline void geo_fmt_str(char *dst, uint32_t *p, uint32_t cap, const char *s) {
    while (s && *s && *p + 1u < cap) dst[(*p)++] = *s++;
    if (*p < cap) dst[*p] = '\0';
}

static inline void geo_fmt_u32(char *dst, uint32_t *p, uint32_t cap, uint32_t v) {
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

static inline void geo_fmt_i32(char *dst, uint32_t *p, uint32_t cap, int32_t v) {
    if (v < 0) {
        geo_fmt_str(dst, p, cap, "-");
        geo_fmt_u32(dst, p, cap, (uint32_t)(-(v + 1)) + 1u);
    } else {
        geo_fmt_u32(dst, p, cap, (uint32_t)v);
    }
}

static inline void geo_fmt_u2(char *dst, uint32_t *p, uint32_t cap, uint32_t v) {
    char t[3];
    t[0] = (char)('0' + ((v / 10u) % 10u));
    t[1] = (char)('0' + (v % 10u));
    t[2] = '\0';
    geo_fmt_str(dst, p, cap, t);
}

static inline void geo_fmt_hex2(char *dst, uint32_t *p, uint32_t cap, uint8_t v) {
    static const char k_hx[] = "0123456789ABCDEF";
    char t[3];
    t[0] = k_hx[(v >> 4) & 0xFu];
    t[1] = k_hx[v & 0xFu];
    t[2] = '\0';
    geo_fmt_str(dst, p, cap, t);
}

static inline void geo_fmt_hms(char *dst, uint32_t *p, uint32_t cap, uint8_t h, uint8_t m, uint8_t s) {
    geo_fmt_u2(dst, p, cap, h);
    geo_fmt_str(dst, p, cap, ":");
    geo_fmt_u2(dst, p, cap, m);
    geo_fmt_str(dst, p, cap, ":");
    geo_fmt_u2(dst, p, cap, s);
}

static inline void geo_fmt_age(char *dst, uint32_t *p, uint32_t cap, uint32_t age_s) {
    if (age_s < 60u) {
        geo_fmt_u32(dst, p, cap, age_s);
        geo_fmt_str(dst, p, cap, "s");
    } else if (age_s < 3600u) {
        geo_fmt_u32(dst, p, cap, age_s / 60u);
        geo_fmt_str(dst, p, cap, "m");
        geo_fmt_u2(dst, p, cap, age_s % 60u);
        geo_fmt_str(dst, p, cap, "s");
    } else {
        uint32_t hr = age_s / 3600u;
        if (hr > 99u) hr = 99u;
        geo_fmt_u32(dst, p, cap, hr);
        geo_fmt_str(dst, p, cap, "h");
        geo_fmt_u2(dst, p, cap, (age_s % 3600u) / 60u);
        geo_fmt_str(dst, p, cap, "m");
    }
}

static inline void geo_fmt_deg4(char *dst, uint32_t *p, uint32_t cap,
                                int32_t v_1e7, int32_t max_1e7, char pos_ch, char neg_ch) {
    if (v_1e7 < -max_1e7) v_1e7 = -max_1e7;
    if (v_1e7 >  max_1e7) v_1e7 =  max_1e7;
    char hemi = (v_1e7 < 0) ? neg_ch : pos_ch;
    uint32_t av   = (uint32_t)((v_1e7 < 0) ? -v_1e7 : v_1e7);
    uint32_t deg  = av / 10000000u;
    uint32_t frac = (av % 10000000u) / 1000u; /* 0000..9999 */
    geo_fmt_u32(dst, p, cap, deg);
    if (*p + 1u < cap) { dst[(*p)++] = '.'; dst[*p] = '\0'; }
    char f4[5];
    f4[0] = (char)('0' + ((frac / 1000u) % 10u));
    f4[1] = (char)('0' + ((frac / 100u)  % 10u));
    f4[2] = (char)('0' + ((frac / 10u)   % 10u));
    f4[3] = (char)('0' + (frac % 10u));
    f4[4] = '\0';
    geo_fmt_str(dst, p, cap, f4);
    if (*p + 1u < cap) { dst[(*p)++] = hemi; dst[*p] = '\0'; }
}

#endif /* S5_GEO_CORE_H */
