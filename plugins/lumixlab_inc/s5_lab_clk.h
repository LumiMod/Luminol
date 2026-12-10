#ifndef S5_LAB_CLK_H
#define S5_LAB_CLK_H

/* ============================================================================
 * s5_lab_clk.h — LUMIX Lab v3.1.0 Auto Clock Sync (BLE 10B & USB-C PTP 0x940B)
 *                -> DC-S5 V2.90 Native RTC / TimeZone / DST / EXIF Offset Bridge
 *
 * Protocol (verified against LUMIX Lab v3.1.0 APK C2538k2.l / C1410v.J0 / A6/r.java):
 *   - BLE GATT:
 *       TIME_INFORMATION        (39a02c41-...): 10B binary LE (NOT BCD!)
 *         [0..1] u16 year          (UTC, 2000..2099)
 *         [2]    u8  month         (UTC, 1..12)
 *         [3]    u8  day           (UTC, 1..31)
 *         [4]    u8  hour          (UTC, 0..23)
 *         [5]    u8  minute        (UTC, 0..59)
 *         [6]    u8  second        (UTC, 0..59)
 *         [7..8] i16 tz_offset_min (signed minutes from UTC, e.g. +480, -300)
 *         [9]    u8  dst           (0=standard, 1=DST active)
 *       TIME_ACTION_NOTIFICATION(289270d6-...): Camera -> Phone {0x01} ack
 *   - USB-C PTP (0x940B LumixSetSetupInfo):
 *       0x08000011 TimeSetting: 20B LE = u32 tag, u32 12, 6 x u16 local Y/M/D/H/M/S
 *       0x08000014 HomeSetting: 12B LE = u32 tag, u32 4,  u16 area(0..38), u16 dst(0..1)
 *
 * DC-S5 V2.90 Native Clock Sequence (verified against stock BLE handler @ 0x06778E92):
 *   - 0x06795AD8: uint8_t s5_fw_clock_tz_to_area(int16_t tz_offset_min)
 *   - 0x08CC637E / 0x062B08FE: Home area index (RAM + eep_ow RAM mirror)
 *   - 0x064642EA: void s5_fw_clock_set_dst(uint8_t dst)
 *   - 0x06860286: void s5_fw_clock_set_utc(const LabClkDt12 *utc_dt, uint8_t area_idx)
 *   - 0x0685FF0E: void s5_fw_clock_set_local(const LabClkDt12 *local_dt)
 *   - 0x0686003C: void s5_fw_clock_refresh_local(void)
 *   - 0x06795E7C: void s5_fw_clock_sync_exif_tz(void)
 *
 * Concurrency:
 *   - All producers (BLE, USB-C PTP, UI) stage validated payloads under a <2 us
 *     IRQ-disabling spinlock (matches S5IrqSpinlock; zero priority-inversion livelock).
 *   - Single consumer on uiTSK (lab_timer_cb, OUTSIDE s_lab_state_lock so RTC bus I/O
 *     never stalls usbTSK) applies updates sequentially.
 * ============================================================================ */

#include <stdint.h>
#include "common/s5_common.h"

#define LAB_CLK_VA_SET_DST         0x064642EAu
#define LAB_CLK_VA_TZ_TO_AREA      0x06795AD8u
#define LAB_CLK_VA_SYNC_EXIF_TZ    0x06795E7Cu
#define LAB_CLK_VA_SET_LOCAL       0x0685FF0Eu
#define LAB_CLK_VA_REFRESH_LOCAL   0x0686003Cu
#define LAB_CLK_VA_SET_UTC         0x06860286u
#define LAB_CLK_VA_HOME_AREA_RAM   0x08CC637Eu
#define LAB_CLK_VA_HOME_AREA_EEP   0x062B08FEu

#define LAB_CLK_PTP_PROP_TIME      0x08000011u /* w.TimeSetting */
#define LAB_CLK_PTP_PROP_HOME      0x08000014u /* w.HomeSetting */
#define LAB_CLK_PTP_CAP_GROUP      0x08000010u /* w.All */

#define LAB_CLK_TZ_MIN_LO          (-720)      /* UTC-12:00 */
#define LAB_CLK_TZ_MIN_HI          840         /* UTC+14:00 */
#define LAB_CLK_HOME_REAPPLY_MS    5000u       /* Re-apply local time if HomeSetting follows TimeSetting */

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
} LabClkDt12;

_Static_assert(sizeof(LabClkDt12) == 12u, "LabClkDt12 must match DC-S5 12B RTC struct");

typedef struct {
    volatile uint32_t lock;
    uint8_t           enabled;         /* 1=ON (default), 0=OFF */
    uint8_t           pend_ble_utc;    /* 1 when BLE 10B UTC+TZ+DST awaits uiTSK apply */
    uint8_t           pend_ptp_local;  /* 1 when USB-C 0x08000011 local time awaits apply */
    uint8_t           pend_ptp_home;   /* 1 when USB-C 0x08000014 HomeSetting awaits apply */
    uint8_t           notify_pending;  /* 1 to emit BLE TIME_ACTION_NOTIFICATION {0x01} */
    uint8_t           has_ptp_local;   /* 1 when last_ptp_local_dt is valid for HomeSetting follow-up */
    uint8_t           ble_dst;
    uint8_t           ptp_home_area;
    uint8_t           ptp_home_dst;
    uint8_t           pad0[3];

    int16_t           ble_tz_min;
    uint16_t          sync_count;
    uint16_t          drop_count;
    uint16_t          pad1;

    LabClkDt12        ble_utc_dt      __attribute__((aligned(4)));
    LabClkDt12        ptp_local_dt    __attribute__((aligned(4)));
    LabClkDt12        last_ptp_local  __attribute__((aligned(4)));
    uint32_t          last_ptp_ms;
} LabClkState;

static inline uint32_t lab_clk_lock(LabClkState *c) {
#ifndef S5_HOST_TEST
    uint32_t cpsr = 0u;
    __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr) :: "memory");
    while (__sync_lock_test_and_set(&c->lock, 1u) != 0u)
        __asm__ volatile("yield" ::: "memory");
    s5_dmb_sy();
    return cpsr;
#else
    (void)c;
    return 0u;
#endif
}

static inline void lab_clk_unlock(LabClkState *c, uint32_t cpsr) {
#ifndef S5_HOST_TEST
    s5_dmb_sy();
    __sync_lock_release(&c->lock);
    if ((cpsr & 0x80u) == 0u)
        __asm__ volatile("cpsie i" ::: "memory");
#else
    (void)c; (void)cpsr;
#endif
}

static inline void lab_clk_init(LabClkState *c) {
    uint8_t *p = (uint8_t *)c;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*c); ++i) p[i] = 0u;
    c->enabled = 1u; /* Enabled by default so LUMIX Lab Auto Clock Sync works out of the box */
}

static inline int lab_clk_valid_ymdhms(uint32_t y, uint32_t mo, uint32_t d,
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

static inline int lab_clk_parse_ble10(const uint8_t *raw, uint32_t len,
                                      LabClkDt12 *out_dt, int16_t *out_tz_min, uint8_t *out_dst) {
    if (!raw || !out_dt || !out_tz_min || !out_dst || len < 10u) return -1;
    uint16_t y   = s5_rd_u16le(raw + 0u);
    uint8_t  mo  = raw[2];
    uint8_t  d   = raw[3];
    uint8_t  hh  = raw[4];
    uint8_t  mm  = raw[5];
    uint8_t  ss  = raw[6];
    int16_t  tz  = (int16_t)s5_rd_u16le(raw + 7u);
    uint8_t  dst = raw[9];

    if (!lab_clk_valid_ymdhms(y, mo, d, hh, mm, ss)) return -2;
    if (tz < LAB_CLK_TZ_MIN_LO || tz > LAB_CLK_TZ_MIN_HI) return -3;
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

static inline int lab_clk_parse_ptp_time20(const uint8_t *raw, uint32_t len, LabClkDt12 *out_dt) {
    if (!raw || !out_dt || len < 20u) return -1;
    uint32_t tag  = s5_rd_u32le(raw + 0u);
    uint32_t vlen = s5_rd_u32le(raw + 4u);
    if (tag != LAB_CLK_PTP_PROP_TIME || vlen < 12u || vlen > len - 8u) return -2;

    uint16_t y  = s5_rd_u16le(raw + 8u);
    uint16_t mo = s5_rd_u16le(raw + 10u);
    uint16_t d  = s5_rd_u16le(raw + 12u);
    uint16_t hh = s5_rd_u16le(raw + 14u);
    uint16_t mm = s5_rd_u16le(raw + 16u);
    uint16_t ss = s5_rd_u16le(raw + 18u);
    if (!lab_clk_valid_ymdhms(y, mo, d, hh, mm, ss)) return -3;

    out_dt->year   = y;
    out_dt->month  = (uint8_t)mo;
    out_dt->day    = (uint8_t)d;
    out_dt->hour   = (uint8_t)hh;
    out_dt->minute = (uint8_t)mm;
    out_dt->second = (uint8_t)ss;
    out_dt->pad0   = 0u;
    out_dt->pad1   = 0u;
    out_dt->pad2   = 0u;
    return 0;
}

static inline int lab_clk_parse_ptp_home12(const uint8_t *raw, uint32_t len,
                                           uint8_t *out_area, uint8_t *out_dst) {
    if (!raw || !out_area || !out_dst || len < 12u) return -1;
    uint32_t tag  = s5_rd_u32le(raw + 0u);
    uint32_t vlen = s5_rd_u32le(raw + 4u);
    if (tag != LAB_CLK_PTP_PROP_HOME || vlen < 4u || vlen > len - 8u) return -2;

    uint16_t area = s5_rd_u16le(raw + 8u);
    uint16_t dst  = s5_rd_u16le(raw + 10u);
    if (area > 38u || dst > 1u) return -3;

    *out_area = (uint8_t)area;
    *out_dst  = (uint8_t)dst;
    return 0;
}

static inline int lab_clk_stage_ble10(LabClkState *c, const uint8_t *raw, uint32_t len) {
    if (!c) return -1;
    LabClkDt12 dt;
    int16_t tz_min = 0;
    uint8_t dst = 0u;
    int rc = lab_clk_parse_ble10(raw, len, &dt, &tz_min, &dst);
    uint32_t fl = lab_clk_lock(c);
    if (!c->enabled) {
        lab_clk_unlock(c, fl);
        return -5;
    }
    if (rc != 0) {
        c->drop_count++;
        lab_clk_unlock(c, fl);
        return rc;
    }
    c->ble_utc_dt    = dt;
    c->ble_tz_min    = tz_min;
    c->ble_dst       = dst;
    c->pend_ble_utc  = 1u;
    c->has_ptp_local = 0u; /* Supersede any earlier USB-C TimeSetting so standalone HomeSetting won't replay it */
    lab_clk_unlock(c, fl);
    return 0;
}

static inline int lab_clk_stage_ptp_time20(LabClkState *c, const uint8_t *raw, uint32_t len, uint32_t now_ms) {
    if (!c) return -1;
    LabClkDt12 dt;
    int rc = lab_clk_parse_ptp_time20(raw, len, &dt);
    uint32_t fl = lab_clk_lock(c);
    if (!c->enabled) {
        lab_clk_unlock(c, fl);
        return -5;
    }
    if (rc != 0) {
        c->drop_count++;
        lab_clk_unlock(c, fl);
        return rc;
    }
    c->ptp_local_dt   = dt;
    c->last_ptp_local = dt;
    c->last_ptp_ms    = now_ms;
    c->has_ptp_local  = 1u;
    c->pend_ptp_local = 1u;
    lab_clk_unlock(c, fl);
    return 0;
}

static inline int lab_clk_stage_ptp_home12(LabClkState *c, const uint8_t *raw, uint32_t len) {
    if (!c) return -1;
    uint8_t area = 0u, dst = 0u;
    int rc = lab_clk_parse_ptp_home12(raw, len, &area, &dst);
    uint32_t fl = lab_clk_lock(c);
    if (!c->enabled) {
        lab_clk_unlock(c, fl);
        return -5;
    }
    if (rc != 0) {
        c->drop_count++;
        lab_clk_unlock(c, fl);
        return rc;
    }
    c->ptp_home_area = area;
    c->ptp_home_dst  = dst;
    c->pend_ptp_home = 1u;
    lab_clk_unlock(c, fl);
    return 0;
}

static inline int lab_clk_has_work(const LabClkState *c) {
    if (!c) return 0;
    return (c->pend_ble_utc || c->pend_ptp_local || c->pend_ptp_home || c->notify_pending) ? 1 : 0;
}

static inline void lab_clk_clear_pending(LabClkState *c) {
    if (!c) return;
    uint32_t fl = lab_clk_lock(c);
    c->pend_ble_utc   = 0u;
    c->pend_ptp_local = 0u;
    c->pend_ptp_home  = 0u;
    c->notify_pending = 0u;
    c->has_ptp_local  = 0u;
    lab_clk_unlock(c, fl);
}

static inline void lab_clk_clear_ptp(LabClkState *c, int clear_pending) {
    if (!c) return;
    uint32_t fl = lab_clk_lock(c);
    c->has_ptp_local = 0u;
    if (clear_pending) {
        c->pend_ptp_local = 0u;
        c->pend_ptp_home  = 0u;
    }
    lab_clk_unlock(c, fl);
}

/* Pure-RAM lockless teardown for S5_DEINIT_POWER_OFF (dram_sleep: zero unbounded spinlocks) */
static inline void lab_clk_clear_poweroff(LabClkState *c) {
    if (!c) return;
    c->pend_ble_utc   = 0u;
    c->pend_ptp_local = 0u;
    c->pend_ptp_home  = 0u;
    c->notify_pending = 0u;
    c->has_ptp_local  = 0u;
}

#ifdef S5_HOST_TEST
static uint32_t   s_lab_clk_host_utc_calls   = 0u;
static uint32_t   s_lab_clk_host_local_calls = 0u;
static uint32_t   s_lab_clk_host_home_calls  = 0u;
static uint8_t    s_lab_clk_host_area        = 0u;
static uint8_t    s_lab_clk_host_dst         = 0u;
static LabClkDt12 s_lab_clk_host_last_dt;

static inline uint8_t lab_clk_fw_tz_to_area(int16_t tz_min) {
    if (tz_min == 480) return 13u;
    if (tz_min == -300) return 32u;
    if (tz_min == 0) return 0u;
    return 39u;
}
static inline void lab_clk_fw_apply_home(uint8_t area, uint8_t dst) {
    s_lab_clk_host_home_calls++;
    s_lab_clk_host_area = area;
    s_lab_clk_host_dst  = dst;
}
static inline void lab_clk_fw_apply_utc(const LabClkDt12 *dt, uint8_t area) {
    s_lab_clk_host_utc_calls++;
    s_lab_clk_host_area    = area;
    s_lab_clk_host_last_dt = *dt;
}
static inline void lab_clk_fw_apply_local(const LabClkDt12 *dt) {
    s_lab_clk_host_local_calls++;
    s_lab_clk_host_last_dt = *dt;
}
static inline void lab_clk_fw_finish_sync(void) {}
#else
static inline uint8_t lab_clk_fw_tz_to_area(int16_t tz_min) {
    typedef uint8_t (*tz_to_area_fn)(int16_t);
    uint8_t area = ((tz_to_area_fn)(uintptr_t)(LAB_CLK_VA_TZ_TO_AREA | 1u))(tz_min);
    return (area <= 39u) ? area : 39u;
}

static inline void lab_clk_fw_apply_home(uint8_t area, uint8_t dst) {
    typedef void (*set_dst_fn)(uint8_t);
    *(volatile uint8_t *)(uintptr_t)LAB_CLK_VA_HOME_AREA_RAM = area;
    *(volatile uint8_t *)(uintptr_t)LAB_CLK_VA_HOME_AREA_EEP = area;
    s5_dmb_sy();
    ((set_dst_fn)(uintptr_t)(LAB_CLK_VA_SET_DST | 1u))(dst ? 1u : 0u);
}

static inline void lab_clk_fw_apply_utc(const LabClkDt12 *dt, uint8_t area) {
    typedef void (*set_utc_fn)(const LabClkDt12 *, uint8_t);
    ((set_utc_fn)(uintptr_t)(LAB_CLK_VA_SET_UTC | 1u))(dt, area);
}

static inline void lab_clk_fw_apply_local(const LabClkDt12 *dt) {
    typedef void (*set_local_fn)(const LabClkDt12 *);
    ((set_local_fn)(uintptr_t)(LAB_CLK_VA_SET_LOCAL | 1u))(dt);
}

static inline void lab_clk_fw_finish_sync(void) {
    typedef void (*void_fn)(void);
    ((void_fn)(uintptr_t)(LAB_CLK_VA_REFRESH_LOCAL | 1u))();
    ((void_fn)(uintptr_t)(LAB_CLK_VA_SYNC_EXIF_TZ | 1u))();
}
#endif

/* Sole uiTSK consumer (MUST be called OUTSIDE s_lab_state_lock because RTC bus write
 * acquires inter-core hw spinlock #17). Returns bitmask: bit0=BLE synced, bit1=PTP synced. */
static __attribute__((noinline, unused)) uint32_t lab_clk_service_pending_on_ui(LabClkState *c, uint32_t hw_now_ms) {
    if (!c) return 0u;
    uint8_t do_ble = 0u, do_local = 0u, do_home = 0u;
    uint8_t ble_dst = 0u, home_area = 0u, home_dst = 0u, has_prev_local = 0u;
    int16_t ble_tz = 0;
    uint32_t prev_local_ms = 0u;
    LabClkDt12 ble_dt __attribute__((aligned(4)));
    LabClkDt12 local_dt __attribute__((aligned(4)));
    LabClkDt12 prev_local_dt __attribute__((aligned(4)));

    uint32_t fl = lab_clk_lock(c);
    if (!c->enabled) {
        c->pend_ble_utc   = 0u;
        c->pend_ptp_local = 0u;
        c->pend_ptp_home  = 0u;
        lab_clk_unlock(c, fl);
        return 0u;
    }
    if (c->pend_ble_utc) {
        do_ble          = 1u;
        c->pend_ble_utc = 0u;
        ble_dt          = c->ble_utc_dt;
        ble_tz          = c->ble_tz_min;
        ble_dst         = c->ble_dst;
    }
    if (c->pend_ptp_home) {
        do_home          = 1u;
        c->pend_ptp_home = 0u;
        home_area        = c->ptp_home_area;
        home_dst         = c->ptp_home_dst;
        has_prev_local   = c->has_ptp_local;
        prev_local_dt    = c->last_ptp_local;
        prev_local_ms    = c->last_ptp_ms;
        c->has_ptp_local = 0u; /* Consume once so a later standalone HomeSetting does not replay stale time */
    }
    if (c->pend_ptp_local) {
        do_local          = 1u;
        c->pend_ptp_local = 0u;
        local_dt          = c->ptp_local_dt;
    }
    lab_clk_unlock(c, fl);

    uint32_t did = 0u;
    if (do_ble) {
        uint8_t area = lab_clk_fw_tz_to_area(ble_tz);
        lab_clk_fw_apply_home(area, ble_dst);
        lab_clk_fw_apply_utc(&ble_dt, area);
        lab_clk_fw_finish_sync();
        fl = lab_clk_lock(c);
        c->sync_count++;
        if (c->enabled)
            c->notify_pending = 1u;
        lab_clk_unlock(c, fl);
        did |= 1u;
    }
    if (do_home || do_local) {
        if (do_home) {
            lab_clk_fw_apply_home(home_area, home_dst);
        }
        if (do_local) {
            lab_clk_fw_apply_local(&local_dt);
        } else if (do_home && has_prev_local) {
            /* HomeSetting arrived right after TimeSetting: re-apply local time under the new
             * timezone so changing home_area/DST does not shift the freshly synced local clock! */
            int32_t delta = (int32_t)(hw_now_ms - prev_local_ms);
            if (delta >= 0 && delta <= (int32_t)LAB_CLK_HOME_REAPPLY_MS)
                lab_clk_fw_apply_local(&prev_local_dt);
        }
        lab_clk_fw_finish_sync();
        fl = lab_clk_lock(c);
        c->sync_count++;
        lab_clk_unlock(c, fl);
        did |= 2u;
    }
    return did;
}

#endif /* S5_LAB_CLK_H */
