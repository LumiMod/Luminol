#ifndef S5_LAB_SLEEP_H
#define S5_LAB_SLEEP_H

/* ============================================================================
 * s5_lab_sleep.h — LUMIX Lab BLE Auto-Sleep / Wake Persistence (Warm-DRAM Only)
 *
 * Keeps user-enabled BLE ("BLE自动配对广播") active across Panasonic DC-S5
 * Auto-Sleep (dram_sleep @ 0x0644F9BE with reason 0x0008/0x0002/0x0402 and
 * physical Power Switch still ON) until the user explicitly toggles BLE OFF
 * or turns the physical Power Switch OFF (or pulls the battery).
 *
 * Storage:
 *   - S5_MM_LAB_SLEEP_BASE = 0x07200040 (64B-aligned slot inside 8 KiB
 *     S5_MM_APP_STATE_BASE; strictly disjoint from +0x0000 S5HP and +0x1000 SVPT).
 *   - Protected by magic ("S5LB") + IEEE CRC32; one-shot consumed & zeroed on boot
 *     so crashes, hot-unloads, or unexpected resets can never resurrect stale BLE.
 *   - Pure-RAM + CP15 dcache_clean only (zero SD/NAND I/O, zero locks/sleeps in
 *     S5_DEINIT_POWER_OFF dram_sleep).
 * ============================================================================ */

#include <stdint.h>
#include "s5_memmap.h"
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define LAB_BLE_SLEEP_MAGIC          0x424C3553u /* "S5LB" */
#define LAB_BLE_SLEEP_F_ON           0x00000001u /* User had BLE enabled before Auto-Sleep */
#define LAB_BLE_SLEEP_F_SD2          0x00000002u /* Cached SD slot 2 presence (avoids VFS probe on uiTSK) */

/* Disassembly-verified DC-S5 V2.90 addresses (identical to shutoff.c & 0x066BFE16) */
#define LAB_VA_POFF_REASON_U32       0x08AA1130u /* 0x08AA10FC + 0x34 */
#define LAB_VA_PHYS_PWR_SW_U32       0x08CA96ACu /* 0x08CA967C + 0x30: bit 0 == 1 -> Switch ON */
#define LAB_VA_STOCK_BT_MENU_U32     0x08CC5F00u /* bit 1 (0x02) == stock Bluetooth ON */
#define LAB_VA_STOCK_NETMW_REF_U32   0x0C11BC5Cu /* non-zero == stock Wi-Fi/BT active */

#define LAB_POFF_REASON_SWITCH       0x00000001u
#define LAB_POFF_REASON_AUTO_OFF     0x00000002u
#define LAB_POFF_REASON_ECO_TIMER    0x00000008u /* Economy Auto-Sleep timer @ 0x06844A44 (live-verified r=0008 s=1) */
#define LAB_POFF_REASON_SOFT_SLEEP   0x00000400u /* Soft/Auto sleep modifier paired with 0x0002 (0x0402) */
#define LAB_POFF_REASON_SLEEP_REQ    (LAB_POFF_REASON_AUTO_OFF | LAB_POFF_REASON_ECO_TIMER)
#define LAB_POFF_REASON_SLEEP_MASK   (LAB_POFF_REASON_SWITCH | LAB_POFF_REASON_AUTO_OFF | \
                                      LAB_POFF_REASON_ECO_TIMER | LAB_POFF_REASON_SOFT_SLEEP)
#define LAB_PHYS_PWR_SW_ON_BIT       0x00000001u

/* Deferred wake-restore pacing on uiTSK (never opens /dev/stpbt synchronously in init) */
#define LAB_BLE_WAKE_INIT_DELAY_MS   2000u
#define LAB_BLE_WAKE_RETRY_MS        1500u
#define LAB_BLE_WAKE_MAX_TRIES       6u

typedef struct {
    uint32_t magic;
    uint32_t flags;
    uint32_t reserved;
    uint32_t crc32;
} LabBleSleepRec;

_Static_assert(sizeof(LabBleSleepRec) == 16u, "LabBleSleepRec must be 16 B");
_Static_assert(sizeof(LabBleSleepRec) <= S5_MM_LAB_SLEEP_SIZE, "LabBleSleepRec exceeds SSOT slot");

typedef struct {
    volatile uint8_t pending;     /* 1 while awaiting deferred post-sleep BLE restore */
    uint8_t          attempts;    /* Failed restore attempts so far */
    uint8_t          has_arm_ts;  /* 1 once arm_ms is captured from a non-zero clock */
    uint8_t          pad;
    uint32_t         arm_ms;      /* SYSTIM when wake restore was armed */
    uint32_t         last_try_ms; /* SYSTIM of last failed attempt */
} LabBleWakeState;

#ifdef S5_HOST_TEST
static LabBleSleepRec s_lab_host_sleep_rec;
static uint32_t       s_lab_host_poff_reason  = 0u;
static uint32_t       s_lab_host_phys_pwr_sw  = LAB_PHYS_PWR_SW_ON_BIT;
static uint32_t       s_lab_host_stock_bt     = 0u;
static uint32_t       s_lab_host_stock_netmw  = 0u;
#endif

static inline uint32_t lab_ble_sleep_crc32(const LabBleSleepRec *r) {
    const uint8_t *p = (const uint8_t *)r;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < 12u; ++i) {
        crc ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b)
            crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static inline volatile LabBleSleepRec *lab_ble_sleep_slot(void) {
#ifdef S5_HOST_TEST
    return &s_lab_host_sleep_rec;
#else
    return (volatile LabBleSleepRec *)(uintptr_t)S5_MM_LAB_SLEEP_BASE;
#endif
}

static inline uint32_t lab_read_poff_reason(void) {
#ifdef S5_HOST_TEST
    return s_lab_host_poff_reason;
#else
    return *(const volatile uint32_t *)(uintptr_t)LAB_VA_POFF_REASON_U32;
#endif
}

static inline uint32_t lab_read_phys_pwr_sw(void) {
#ifdef S5_HOST_TEST
    return s_lab_host_phys_pwr_sw;
#else
    return *(const volatile uint32_t *)(uintptr_t)LAB_VA_PHYS_PWR_SW_U32;
#endif
}

static inline int lab_stock_radio_busy(void) {
#ifdef S5_HOST_TEST
    return ((s_lab_host_stock_bt & 0x02u) != 0u || s_lab_host_stock_netmw != 0u) ? 1 : 0;
#else
    uint32_t bt_menu = *(const volatile uint32_t *)(uintptr_t)LAB_VA_STOCK_BT_MENU_U32;
    uint32_t netmw   = *(const volatile uint32_t *)(uintptr_t)LAB_VA_STOCK_NETMW_REF_U32;
    return ((bt_menu & 0x02u) != 0u || netmw != 0u) ? 1 : 0;
#endif
}

/* Strict allowlist verified across ALL callers of 0x066C1486 in MC801 V2.90 03_program.bin
 * AND live DC-S5 hardware ([lab] poff r=0008 s=1):
 *   - Economy Auto-Sleep (休眠模式 1/2/5/10m timer state machine @ 0x068449A6 -> 0x06844A44,
 *     sole caller with r0=8 in entire firmware) sets 0x0008 while physical Power Switch
 *     remains ON (0x08CA96AC bit 0 == 1).
 *   - Software/Auto Power-Off sets 0x0002, 0x0402, or 0x0003 while physical Power Switch is ON.
 *   - Physical Power Switch OFF sets 0x0001 (0x0664204E) with 0x08CA96AC bit 0 == 0.
 *   - Low battery (0x04), emergency (0x10), forced S6 (0x40), fault/overheat (0x80),
 *     event #27 reset (0x100), pure 0x0400, or zero/unknown reasons all return 0 (BLE resets OFF). */
static inline int lab_is_auto_sleep_poweroff(uint32_t poff_reason, uint32_t phys_pwr_sw) {
    return ((poff_reason & LAB_POFF_REASON_SLEEP_REQ) != 0u &&
            (poff_reason & ~LAB_POFF_REASON_SLEEP_MASK) == 0u &&
            (phys_pwr_sw & LAB_PHYS_PWR_SW_ON_BIT) != 0u) ? 1 : 0;
}

static inline void lab_ble_sleep_flush_cache(const S5CoreApi *api) {
    s5_dmb_sy();
#ifndef S5_HOST_TEST
    if (api && api->dcache_clean)
        api->dcache_clean(S5_MM_LAB_SLEEP_BASE, S5_MM_LAB_SLEEP_SIZE);
#else
    (void)api;
#endif
}

static inline void lab_ble_sleep_clear(const S5CoreApi *api) {
    volatile LabBleSleepRec *dst = lab_ble_sleep_slot();
    dst->magic    = 0u;
    dst->flags    = 0u;
    dst->reserved = 0u;
    dst->crc32    = 0u;
    lab_ble_sleep_flush_cache(api);
}

static inline void lab_ble_sleep_save_on(const S5CoreApi *api, uint8_t sd2_present) {
    LabBleSleepRec tmp;
    tmp.magic    = LAB_BLE_SLEEP_MAGIC;
    tmp.flags    = LAB_BLE_SLEEP_F_ON | (sd2_present ? LAB_BLE_SLEEP_F_SD2 : 0u);
    tmp.reserved = 0u;
    tmp.crc32    = lab_ble_sleep_crc32(&tmp);

    volatile LabBleSleepRec *dst = lab_ble_sleep_slot();
    dst->flags    = tmp.flags;
    dst->reserved = tmp.reserved;
    dst->crc32    = tmp.crc32;
    s5_dmb_sy();
    dst->magic    = tmp.magic; /* Publish magic LAST */
    lab_ble_sleep_flush_cache(api);
}

/* Called on S5_DEINIT_POWER_OFF (dram_sleep): strictly pure-RAM + CP15 dcache_clean. */
static inline int lab_ble_sleep_on_poweroff(const S5CoreApi *api, uint8_t keep_ble, uint8_t sd2_present,
                                            uint32_t poff_reason, uint32_t phys_pwr_sw) {
    if (keep_ble && lab_is_auto_sleep_poweroff(poff_reason, phys_pwr_sw)) {
        lab_ble_sleep_save_on(api, sd2_present);
        return 1;
    }
    lab_ble_sleep_clear(api);
    return 0;
}

/* One-shot consume on plugin init: ALWAYS clears slot so stale state can never survive
 * a subsequent crash or hard reset. Returns 1 only if a valid Auto-Sleep record was
 * present AND physical Power Switch is currently ON. */
static inline int lab_ble_sleep_consume_on_boot(const S5CoreApi *api, uint32_t phys_pwr_sw,
                                                uint8_t *out_sd2_present) {
    if (out_sd2_present) *out_sd2_present = 0u;
    volatile LabBleSleepRec *src = lab_ble_sleep_slot();
    LabBleSleepRec snap;
    snap.magic    = src->magic;
    snap.flags    = src->flags;
    snap.reserved = src->reserved;
    snap.crc32    = src->crc32;
    int valid = (snap.magic == LAB_BLE_SLEEP_MAGIC &&
                 snap.reserved == 0u &&
                 (snap.flags & ~(LAB_BLE_SLEEP_F_ON | LAB_BLE_SLEEP_F_SD2)) == 0u &&
                 (snap.flags & LAB_BLE_SLEEP_F_ON) != 0u &&
                 snap.crc32 == lab_ble_sleep_crc32(&snap)) ? 1 : 0;
    lab_ble_sleep_clear(api);
    if (!valid || (phys_pwr_sw & LAB_PHYS_PWR_SW_ON_BIT) == 0u)
        return 0;
    if (out_sd2_present)
        *out_sd2_present = (snap.flags & LAB_BLE_SLEEP_F_SD2) ? 1u : 0u;
    return 1;
}

static inline void lab_ble_wake_reset(LabBleWakeState *w) {
    if (!w) return;
    w->pending     = 0u;
    w->attempts    = 0u;
    w->has_arm_ts  = 0u;
    w->pad         = 0u;
    w->arm_ms      = 0u;
    w->last_try_ms = 0u;
}

static inline void lab_ble_wake_arm(LabBleWakeState *w, uint32_t now_ms) {
    if (!w) return;
    w->pending     = 1u;
    w->attempts    = 0u;
    w->has_arm_ts  = (now_ms != 0u) ? 1u : 0u;
    w->pad         = 0u;
    w->arm_ms      = now_ms;
    w->last_try_ms = 0u;
}

/* Returns 1 when deferred post-sleep BLE restore is due to execute on uiTSK. */
static inline int lab_ble_wake_due(LabBleWakeState *w, uint32_t hw_now_ms) {
    if (!w || !w->pending) return 0;
    if (hw_now_ms == 0u) return 0;
    if (!w->has_arm_ts) {
        w->arm_ms     = hw_now_ms;
        w->has_arm_ts = 1u;
        return 0;
    }
    if (w->attempts == 0u) {
        return ((int32_t)(hw_now_ms - w->arm_ms) >= (int32_t)LAB_BLE_WAKE_INIT_DELAY_MS) ? 1 : 0;
    }
    return ((int32_t)(hw_now_ms - w->last_try_ms) >= (int32_t)LAB_BLE_WAKE_RETRY_MS) ? 1 : 0;
}

/* Records a transient failure; returns 1 if retries exhausted (gave up). */
static inline int lab_ble_wake_on_fail(LabBleWakeState *w, uint32_t hw_now_ms) {
    if (!w) return 1;
    w->attempts++;
    w->last_try_ms = hw_now_ms;
    if (w->attempts >= LAB_BLE_WAKE_MAX_TRIES) {
        w->pending = 0u;
        return 1;
    }
    return 0;
}

#endif /* S5_LAB_SLEEP_H */
