/* SD Card Driver Fix & Diagnostics Plugin: sd_fix.s5p (strict FAT32 8.3, Native ABI v3)
 *
 * Addresses verified Panasonic Lumix DC-S5 (MC801 V2.90) native RTOS SDD driver bugs
 * (zero NAND writes, 100% hot-unloadable, < 256 B .bss):
 *
 *   1. UHS-I 200 mA Current-Limit Lock Bug (Bug #1):
 *      - Stock Sdd_IocCardInit requests CMD6 Group 4 = 0x40 (UHS-II 2.88W); standard UHS-I
 *        cards return 0x16 (NOT_SUPPORT) and Sdds_SDInit @ 0x064BBE8A omits the 0x40 -> 0x30
 *        fallback branch, forcing almost all UHS-I cards down to 200 mA (0x00).
 *      - Runtime BL hook @ 0x064BBE6A (outside all 49 redlines) tries 0x40 first (keeping
 *        UHS-II 2.88W intact), then falls back 0x30 (800mA) -> 0x20 (600mA) -> 0x10 (400mA)
 *        and updates caller's r5 so [ctx+0xE8] records the exact negotiated current limit.
 *      - Deferred boot/enable hot-upgrade via SDD_Ioctl(handle, 0x33, 3->2->1, 0) safely
 *        upgrades already-mounted Slot 1 / Slot 2 UHS-I cards under SDD's own per-slot lock.
 *   2. Slot 1 UHS-I Mode Cache Bug (Bug #3):
 *      - Stock Slot 1 init @ 0x063CA3F0 caches 0x41 (UHS-II) into [0x08AB0774+0x2C] even
 *        after falling back to UHS-I, wasting ~85+ ms probing UHS-II on re-init.
 *      - Corrects 0x08AB07A0 from 0x41 -> 0x21 when Slot 1 holds a UHS-I card (and hooks
 *        0x063CA3AE to re-apply via deferred job after hot-insert re-init).
 *   3. Playback UHS-I False-Positive UHS-II Remount Bug (Bug #2 / ~600 ms LV->PB hitch):
 *      - Entering Playback (05_postboot1 @ 0x0726D22E) calls 0x065D47D4(1) -> 0x063E5E84(1)
 *        -> 0x06433560 -> 0x06427E60(slot, mode=2) to restore UHS-II mode.
 *      - Stock 0x06427EC4 tests Sdd_IocGetCardType bit 14 (0x4000 = SCR.SD_SPEC4) instead of
 *        real UHS-II status (OCR[29] / +0x34C), falsely power-cycling modern UHS-I V30/A1/A2
 *        cards (~85 ms PowerOff + ~512 ms failed UHS-II PHY retry + UHS-I re-init = ~600 ms).
 *      - Runtime BL hook @ 0x064335AA (only caller of 0x06427E60) skips mode==2 remount on
 *        Slot 2 (UHS-I only hardware) and on Slot 1 when OCR[29]==0 ([ctx+0x31]&0x20==0) &
 *        uhs2_active==0, preserving 100% stock behavior for real UHS-II cards (OCR[29]==1).
 *   4. Wi-Fi / BT Coexistence UHS-II Downgrade Guard (Policy #4, Opt-in Experimental, OFF):
 *      - Optional BL hook @ 0x063E5EF4 skips r1==1 UHS-II -> UHS-I downgrade when enabled.
 *   5. Live Read-Only Diagnostics Panel:
 *      - Displays Slot 1 & Slot 2 protocol/speed, negotiated current limit (mA), clk_div,
 *        TRAN_SPEED, Slot 1 cached mode, playback remount skip count, and Fix hits.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"

#define FOURCC_SDFX             0x58464453u /* "SDFX" */

/* Verified MC801 V2.90 SDD addresses (all hook sites outside 49 protected regions) */
#define VA_SDD_IOCTL            0x063BFE16u /* uint32_t SDD_Ioctl(handle, id, arg1, arg2) */
#define VA_SDDS_SET_CARD_FUNC   0x064BB53Au /* uint32_t Sdds_SetCardFunction(handle, val) */
#define VA_SD_SET_UHS_MODE      0x063E5E1Au /* uint32_t sd_set_uhs_mode(vol_ctx, mode) */
#define VA_FS_SET_BUS_MODE      0x06427E60u /* uint32_t fs_set_bus_mode(slot_idx, mode) */

#define VA_HOOK_GRP4_PREV       0x064BBE66u /* mov r1, r5 (0x4629); mov r0, r8 (0x4640) */
#define VA_HOOK_GRP4_BL         0x064BBE6Au /* BL 0x064BB53A */
#define VA_HOOK_S1_PREV         0x063CA3AAu /* movs r1, #6 (0x2106); adds r0, #0x30 (0x3030) */
#define VA_HOOK_S1_BL           0x063CA3AEu /* BL 0x063BFE16 */
#define VA_HOOK_WIFI_PREV       0x063E5EF0u /* ldr r0, [sp] (0x9800); mov r1, r6 (0x4631) */
#define VA_HOOK_WIFI_BL         0x063E5EF4u /* BL 0x063E5E1A */
#define VA_HOOK_PB_PREV         0x064335A6u /* ldrh r0, [r0, r1] (0x5A40); mov r1, r4 (0x4621) */
#define VA_HOOK_PB_BL           0x064335AAu /* BL 0x06427E60 */

#define FP_GRP4_HW0             0x4629u
#define FP_GRP4_HW1             0x4640u
#define FP_S1_HW0               0x2106u
#define FP_S1_HW1               0x3030u
#define FP_WIFI_HW0             0x9800u
#define FP_WIFI_HW1             0x4631u
#define FP_PB_HW0               0x5A40u
#define FP_PB_HW1               0x4621u

/* Verified MC801 V2.90 runtime SDD handle & state RAM addresses */
#define VA_SLOT1_HANDLE         0x08AB07A4u /* { SddCardCtx *ctx (0x08AF57C8); u8 unit=1; } */
#define VA_SLOT2_HANDLE         0x08AB076Cu /* { SddCardCtx *ctx (0x08AF5BF0); u8 unit=2; } */
#define VA_SLOT1_MODE_CACHE     0x08AB07A0u /* [0x08AB0774 + 0x2C]: 0x41=UHS-II, 0x21=UHS-I */

/* SddCardCtx field offsets (verified from 03_program.bin & live DC-S5 dump) */
#define CTX_OFF_SECTORS         0x008u      /* u32 total 512B sectors (0 if unmounted) */
#define CTX_OFF_OCR_HI          0x031u      /* u8 OCR[31:24]: bit5(0x20)=OCR[29] UHS-II Card Status */
#define CTX_OFF_TRAN_SPEED      0x04Eu      /* u8 CSD TRAN_SPEED */
#define CTX_OFF_CLK_DIV         0x0E4u      /* u32 clock divider */
#define CTX_OFF_MODE_E8         0x0E8u      /* u32 [3:0]=speed, [7:4]=current limit */
#define CTX_OFF_UHS2_ACTIVE     0x34Cu      /* u8 1=UHS-II, 0=SD/UHS-I */

#define SDD_IOCTL_CARD_INIT     0x06u
#define SDD_IOCTL_SET_CURR_LIM  0x33u
#define SDD_ERR_NOT_SUPPORT     0x16u

static const S5TrEntry k_sd_tr[] = {
    TRANSLATION("sd.apply_now",       S5_LANG_EN, "Apply & Refresh Now"),
    TRANSLATION("sd.apply_now",       S5_LANG_ZH, "立即热切并刷新状态"),
    TRANSLATION("sd.cache_fix",       S5_LANG_EN, "Slot 1 Cache Fix"),
    TRANSLATION("sd.cache_fix",       S5_LANG_ZH, "槽1 UHS-I缓存修复"),
    TRANSLATION("sd.curr_fix",        S5_LANG_EN, "UHS-I Current Fix"),
    TRANSLATION("sd.curr_fix",        S5_LANG_ZH, "UHS-I电流限制修复"),
    TRANSLATION("sd.diag",            S5_LANG_EN, "Cache & PB Stats"),
    TRANSLATION("sd.diag",            S5_LANG_ZH, "缓存与回放状态"),
    TRANSLATION("sd.no_card",         S5_LANG_EN, "No Card"),
    TRANSLATION("sd.no_card",         S5_LANG_ZH, "无卡"),
    TRANSLATION("sd.not_init",        S5_LANG_EN, "Not Init"),
    TRANSLATION("sd.not_init",        S5_LANG_ZH, "未初始化"),
    TRANSLATION("sd.pb_fix",          S5_LANG_EN, "Playback Remount Fix"),
    TRANSLATION("sd.pb_fix",          S5_LANG_ZH, "回放误重挂修复"),
    TRANSLATION("sd.slot1",           S5_LANG_EN, "Slot 1 Status"),
    TRANSLATION("sd.slot1",           S5_LANG_ZH, "槽1 SD状态"),
    TRANSLATION("sd.slot2",           S5_LANG_EN, "Slot 2 Status"),
    TRANSLATION("sd.slot2",           S5_LANG_ZH, "槽2 SD状态"),
    TRANSLATION("sd.tab",             S5_LANG_EN, "SD Card Fix"),
    TRANSLATION("sd.tab",             S5_LANG_ZH, "SD卡加速"),
    TRANSLATION("sd.toast_refreshed", S5_LANG_EN, "SD status refreshed (already max)"),
    TRANSLATION("sd.toast_refreshed", S5_LANG_ZH, "SD 状态已刷新 (无需重复升级)"),
    TRANSLATION("sd.toast_upgraded",  S5_LANG_EN, "SD current limit upgraded"),
    TRANSLATION("sd.toast_upgraded",  S5_LANG_ZH, "SD 电流档位已热切升级"),
    TRANSLATION("sd.wifi_uhs2",       S5_LANG_EN, "WiFi Keep UHS-II (Exp)"),
    TRANSLATION("sd.wifi_uhs2",       S5_LANG_ZH, "WiFi保持UHS-II(实验)"),
};

typedef struct {
    uint32_t ctx_va;
    uint8_t  unit;
    uint8_t  pad[3];
} SddHandle;

typedef uint32_t (*sdd_ioctl_fn)(void *handle, uint32_t id, uint32_t arg1, uint32_t arg2);
typedef uint32_t (*sdds_set_func_fn)(void *handle, uint32_t val);
typedef uint32_t (*sd_set_uhs_fn)(void *vol_ctx, uint32_t mode);
typedef uint32_t (*fs_set_bus_mode_fn)(uint32_t slot_idx, uint32_t mode);

/* ========================= Compact Plugin State (< 128 B .bss) ========================= */
static const S5SysSvc   *s_sys             = 0;
static const S5HookSvc  *s_hook            = 0;
static const S5SchedSvc *s_sched           = 0;
static const S5UiSvc    *s_ui              = 0;

static S5HookId          s_hk_grp4         = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_s1           = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_wifi         = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_pb           = S5_HOOK_INVALID_ID;
static void             *s_next_grp4       = 0;
static void             *s_next_s1         = 0;
static void             *s_next_wifi       = 0;
static void             *s_next_pb         = 0;

/* Persistent user settings */
static int32_t           s_fix_curr        = 1; /* Fix #1: UHS-I 200mA -> 800/600/400mA (default ON) */
static int32_t           s_fix_cache       = 1; /* Fix #3: Slot 1 UHS-I cache 0x41->0x21 (default ON) */
static int32_t           s_fix_pb_remount  = 1; /* Fix #2: Playback UHS-I false UHS-II remount (default ON) */
static int32_t           s_keep_uhs2       = 0; /* Policy #4: Wi-Fi keep UHS-II (experimental, default OFF) */

/* Runtime lifecycle & tracking state */
static volatile uint8_t  s_boot_ready      = 0u;
static volatile uint8_t  s_deinited        = 0u;
static volatile uint32_t s_upgrade_busy    = 0u;
static uint8_t           s_upgraded_mask   = 0u; /* bit0=Slot1, bit1=Slot2 hot-upgraded from 200mA */
static uint8_t           s_cache_patched   = 0u;
static uint32_t          s_orig_s1_cache   = 0u;
static uint32_t          s_grp4_fix_hits   = 0u;
static uint32_t          s_wifi_skip_hits  = 0u;
static uint32_t          s_pb_skip_hits    = 0u;

/* ========================= Safe RAM / String Helpers ========================= */

static inline uint16_t rd_u16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static inline uint32_t rd_u32(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

static inline uint8_t rd_u8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static void str_app(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos + 1u < cap)
        dst[(*pos)++] = *s++;
    if (*pos < cap) dst[*pos] = '\0';
}

static void str_app_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        str_app(dst, pos, cap, "0");
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = tmp[--n];
    if (*pos < cap) dst[*pos] = '\0';
}

static void str_app_hex2(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    static const char HEX[] = "0123456789ABCDEF";
    if (*pos + 2u < cap) {
        dst[(*pos)++] = HEX[(v >> 4) & 0xFu];
        dst[(*pos)++] = HEX[v & 0xFu];
        dst[*pos] = '\0';
    }
}

static uint32_t sdfix_get_slot_ctx(uint32_t slot_idx, void **out_hdl) {
    uint32_t h_va = (slot_idx == 0u) ? VA_SLOT1_HANDLE : VA_SLOT2_HANDLE;
    uint8_t exp_unit = (slot_idx == 0u) ? 1u : 2u;
    if (out_hdl) *out_hdl = (void *)(uintptr_t)h_va;
    const volatile SddHandle *h = (const volatile SddHandle *)(uintptr_t)h_va;
    uint32_t ctx = h->ctx_va;
    if (h->unit != exp_unit)
        return 0u;
    /* SddCardCtx lives in RTOS .bss (0x08A67000..0x0C000000), 4-byte aligned */
    if (ctx < 0x06000000u || ctx >= 0x10000000u || (ctx & 3u) != 0u)
        return 0u;
    return ctx;
}

static int sdfix_verify_fingerprints(void) {
    if (rd_u16(VA_HOOK_GRP4_PREV) != FP_GRP4_HW0 || rd_u16(VA_HOOK_GRP4_PREV + 2u) != FP_GRP4_HW1)
        return 0;
    if (rd_u16(VA_HOOK_S1_PREV) != FP_S1_HW0 || rd_u16(VA_HOOK_S1_PREV + 2u) != FP_S1_HW1)
        return 0;
    if (rd_u16(VA_HOOK_WIFI_PREV) != FP_WIFI_HW0 || rd_u16(VA_HOOK_WIFI_PREV + 2u) != FP_WIFI_HW1)
        return 0;
    if (rd_u16(VA_HOOK_PB_PREV) != FP_PB_HW0 || rd_u16(VA_HOOK_PB_PREV + 2u) != FP_PB_HW1)
        return 0;
    return 1;
}

/* ========================= Fix #1 & #3: Hot-Upgrade & Cache Normalization ========================= */

static void sdfix_sync_slot1_cache(void) {
    if (s_deinited) return;
    if (!s_fix_cache) {
        if (s_cache_patched) {
            *(volatile uint32_t *)(uintptr_t)VA_SLOT1_MODE_CACHE = s_orig_s1_cache;
            if (s_sys && s_sys->dcache_clean)
                s_sys->dcache_clean(VA_SLOT1_MODE_CACHE, 4u);
            s_cache_patched = 0u;
        }
        return;
    }
    uint32_t ctx = sdfix_get_slot_ctx(0u, 0);
    if (ctx == 0u) return;
    uint32_t sectors = rd_u32(ctx + CTX_OFF_SECTORS);
    uint8_t  uhs2    = rd_u8(ctx + CTX_OFF_UHS2_ACTIVE);
    uint32_t cached  = rd_u32(VA_SLOT1_MODE_CACHE);
    if (sectors > 0u && uhs2 == 0u && cached == 0x41u) {
        if (!s_cache_patched)
            s_orig_s1_cache = cached;
        *(volatile uint32_t *)(uintptr_t)VA_SLOT1_MODE_CACHE = 0x21u;
        if (s_sys && s_sys->dcache_clean)
            s_sys->dcache_clean(VA_SLOT1_MODE_CACHE, 4u);
        s_cache_patched = 1u;
    }
}

/* Hot-upgrade already-mounted UHS-I slots stuck at 200 mA via SDD_Ioctl(handle, 0x33, level, 0).
 * SDD_Ioctl acquires SDD's own per-slot RTOS mutex (0x064BC5B2), making this safe during live use. */
static uint32_t sdfix_hot_upgrade_slots(void) {
    if (s_deinited || !s_fix_curr) return 0u;
    if (__sync_lock_test_and_set(&s_upgrade_busy, 1u) != 0u)
        return 0u;

    uint32_t upgraded = 0u;
    sdd_ioctl_fn ioctl = (sdd_ioctl_fn)(uintptr_t)(VA_SDD_IOCTL | 1u);

    for (uint32_t slot = 0u; slot < 2u; ++slot) {
        if (s_deinited) break;
        void *hdl = 0;
        uint32_t ctx = sdfix_get_slot_ctx(slot, &hdl);
        if (ctx == 0u) continue;
        uint32_t sectors = rd_u32(ctx + CTX_OFF_SECTORS);
        uint8_t  uhs2    = rd_u8(ctx + CTX_OFF_UHS2_ACTIVE);
        uint32_t mode_e8 = rd_u32(ctx + CTX_OFF_MODE_E8);
        uint32_t spd     = mode_e8 & 0x0Fu;
        uint32_t cur     = (mode_e8 >> 4) & 0x0Fu;
        /* Only touch mounted UHS-I cards (SDR12/25/50 -> spd >= 2, uhs2 == 0) stuck at 200 mA (cur == 0) */
        if (sectors == 0u || uhs2 != 0u || spd < 2u || cur != 0u)
            continue;
        for (uint32_t lvl = 3u; lvl >= 1u; --lvl) {
            uint32_t rc = ioctl(hdl, SDD_IOCTL_SET_CURR_LIM, lvl, 0u);
            if (rc == 0u) {
                s_upgraded_mask |= (uint8_t)(1u << slot);
                upgraded++;
                break;
            }
            if (rc != SDD_ERR_NOT_SUPPORT)
                break; /* Stop immediately on any non-NOT_SUPPORT bus error */
        }
    }

    __sync_lock_release(&s_upgrade_busy);
    return upgraded;
}

static void sdfix_restore_slots_200ma(void) {
    if (s_upgraded_mask == 0u) return;
    if (__sync_lock_test_and_set(&s_upgrade_busy, 1u) != 0u)
        return;

    sdd_ioctl_fn ioctl = (sdd_ioctl_fn)(uintptr_t)(VA_SDD_IOCTL | 1u);
    for (uint32_t slot = 0u; slot < 2u; ++slot) {
        if ((s_upgraded_mask & (1u << slot)) == 0u)
            continue;
        void *hdl = 0;
        uint32_t ctx = sdfix_get_slot_ctx(slot, &hdl);
        if (ctx != 0u && rd_u32(ctx + CTX_OFF_SECTORS) > 0u && rd_u8(ctx + CTX_OFF_UHS2_ACTIVE) == 0u) {
            (void)ioctl(hdl, SDD_IOCTL_SET_CURR_LIM, 0u, 0u);
        }
    }
    s_upgraded_mask = 0u;
    __sync_lock_release(&s_upgrade_busy);
}

static void sdfix_deferred_apply_job(void *arg) {
    (void)arg;
    if (s_deinited) return;
    if (s_fix_curr)
        (void)sdfix_hot_upgrade_slots();
    sdfix_sync_slot1_cache();
    if (s_ui && s_ui->is_open())
        s_ui->invalidate();
}

static void sdfix_deferred_cache_job(void *arg) {
    (void)arg;
    if (s_deinited) return;
    sdfix_sync_slot1_cache();
    if (s_ui && s_ui->is_open())
        s_ui->invalidate();
}

/* ========================= Runtime Chained BL Hooks ========================= */

/* Returns ((uint64_t)effective_r5 << 32) | rc so caller @ 0x064BBE7E writes the exact
 * negotiated Group 4 current limit (0x30/0x20/0x10) into [r4+0xE8] instead of stale 0x40. */
static __attribute__((used, noinline))
uint64_t sdfix_grp4_c(void *handle, uint32_t req_level) {
    sdds_set_func_fn orig = s_next_grp4
        ? (sdds_set_func_fn)(uintptr_t)s_next_grp4
        : (sdds_set_func_fn)(uintptr_t)(VA_SDDS_SET_CARD_FUNC | 1u);

    uint32_t rc = orig(handle, req_level);
    if (s_deinited || !s_fix_curr || req_level != 0x40u || rc != SDD_ERR_NOT_SUPPORT)
        return ((uint64_t)req_level << 32) | (uint64_t)rc;

    static const uint32_t FALLBACKS[3] = { 0x30u, 0x20u, 0x10u };
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint32_t lvl = FALLBACKS[i];
        uint32_t frc = orig(handle, lvl);
        if (frc == 0u) {
            s_grp4_fix_hits++;
            return ((uint64_t)lvl << 32);
        }
        if (frc != SDD_ERR_NOT_SUPPORT)
            return ((uint64_t)req_level << 32) | (uint64_t)frc;
    }
    /* All fallbacks unsupported -> return r5=0x10 so caller @ 0x064BBE8A zeroes [r4+0xE8] to 200 mA */
    return ((uint64_t)0x10u << 32) | (uint64_t)SDD_ERR_NOT_SUPPORT;
}

static void __attribute__((naked)) sdfix_hook_grp4(void) {
    __asm__ volatile(
        "push {r4, lr}\n\t"
        "bl   sdfix_grp4_c\n\t"
        "mov  r5, r1\n\t"
        "pop  {r4, pc}\n\t"
    );
}

static uint32_t sdfix_hook_s1_ioctl(void *handle, uint32_t ioctl_id, uint32_t arg1, uint32_t arg2) {
    sdd_ioctl_fn orig = s_next_s1
        ? (sdd_ioctl_fn)(uintptr_t)s_next_s1
        : (sdd_ioctl_fn)(uintptr_t)(VA_SDD_IOCTL | 1u);

    uint32_t rc = orig(handle, ioctl_id, arg1, arg2);
    /* Caller @ 0x063CA3F0 writes 0x41 AFTER this BL returns, so schedule a 0-ms uiTSK
     * deferred job to normalize [0x08AB07A0] -> 0x21 cleanly after the loop exits. */
    if (!s_deinited && s_fix_cache && ioctl_id == SDD_IOCTL_CARD_INIT && arg1 == 0x41u &&
        (rc == 0u || rc == 0x0Cu || rc == 0x0Du)) {
        uint32_t ctx = sdfix_get_slot_ctx(0u, 0);
        if (ctx != 0u && rd_u8(ctx + CTX_OFF_UHS2_ACTIVE) == 0u && s_sched && s_sched->post_deferred) {
            (void)s_sched->post_deferred(0u, 1u, sdfix_deferred_cache_job, 0);
        }
    }
    return rc;
}

static uint32_t sdfix_hook_wifi_uhs(void *vol_ctx, uint32_t mode) {
    if (!s_deinited && s_keep_uhs2 && mode == 1u) {
        s_wifi_skip_hits++;
        return 0u;
    }
    sd_set_uhs_fn orig = s_next_wifi
        ? (sd_set_uhs_fn)(uintptr_t)s_next_wifi
        : (sd_set_uhs_fn)(uintptr_t)(VA_SD_SET_UHS_MODE | 1u);
    return orig(vol_ctx, mode);
}

static uint32_t sdfix_hook_pb_uhs2(uint32_t slot_idx, uint32_t mode) {
    if (!s_deinited && s_fix_pb_remount && mode == 2u) {
        uint32_t slot = slot_idx & 0xFFu;
        if (slot == 1u) {
            /* DC-S5 Slot 2 is physically UHS-I only (no UHS-II differential pins). */
            s_pb_skip_hits++;
            return 0u;
        }
        if (slot == 0u) {
            uint32_t ctx = sdfix_get_slot_ctx(0u, 0);
            if (ctx != 0u && rd_u32(ctx + CTX_OFF_SECTORS) > 0u) {
                uint8_t ocr_hi = rd_u8(ctx + CTX_OFF_OCR_HI);
                uint8_t uhs2   = rd_u8(ctx + CTX_OFF_UHS2_ACTIVE);
                /* Only skip when ACMD41 OCR is valid (bit7=Ready=1) AND UHS-II Status (bit5=OCR[29]) == 0. */
                if ((ocr_hi & 0xA0u) == 0x80u && uhs2 == 0u) {
                    s_pb_skip_hits++;
                    return 0u;
                }
            }
        }
    }
    fs_set_bus_mode_fn orig = s_next_pb
        ? (fs_set_bus_mode_fn)(uintptr_t)s_next_pb
        : (fs_set_bus_mode_fn)(uintptr_t)(VA_FS_SET_BUS_MODE | 1u);
    return orig(slot_idx, mode);
}

/* ========================= Declarative UI Callbacks ========================= */

static int32_t ui_get_fix_curr(void *ctx)       { (void)ctx; return s_fix_curr; }
static int32_t ui_get_fix_cache(void *ctx)      { (void)ctx; return s_fix_cache; }
static int32_t ui_get_fix_pb_remount(void *ctx) { (void)ctx; return s_fix_pb_remount; }
static int32_t ui_get_keep_uhs2(void *ctx)      { (void)ctx; return s_keep_uhs2; }

static void ui_set_fix_curr(void *ctx, int32_t v) {
    (void)ctx;
    s_fix_curr = v ? 1 : 0;
    if (!s_boot_ready || s_deinited) return;
    if (s_fix_curr) {
        if (s_sched && s_sched->post_deferred)
            (void)s_sched->post_deferred(0u, 1u, sdfix_deferred_apply_job, 0);
    } else {
        sdfix_restore_slots_200ma();
        if (s_ui && s_ui->is_open()) s_ui->invalidate();
    }
}

static void ui_set_fix_cache(void *ctx, int32_t v) {
    (void)ctx;
    s_fix_cache = v ? 1 : 0;
    if (!s_boot_ready || s_deinited) return;
    sdfix_sync_slot1_cache();
    if (s_ui && s_ui->is_open()) s_ui->invalidate();
}

static void ui_set_fix_pb_remount(void *ctx, int32_t v) {
    (void)ctx;
    s_fix_pb_remount = v ? 1 : 0;
}

static void ui_set_keep_uhs2(void *ctx, int32_t v) {
    (void)ctx;
    s_keep_uhs2 = v ? 1 : 0;
}

static void ui_act_apply_now(void *ctx) {
    (void)ctx;
    if (s_deinited) return;
    uint32_t n = sdfix_hot_upgrade_slots();
    sdfix_sync_slot1_cache();
    if (s_ui) {
        s_ui->invalidate();
        if (n > 0u)
            s_ui->toast("sd.toast_upgraded", 1500u);
        else
            s_ui->toast("sd.toast_refreshed", 1500u);
    }
}

static void fmt_slot_info(uint32_t slot, char *buf, uint32_t cap) {
    uint32_t p = 0u;
    if (cap < 8u) return;
    buf[0] = '\0';
    uint32_t ctx = sdfix_get_slot_ctx(slot, 0);
    if (ctx == 0u) {
        str_app(buf, &p, cap, S5_UI_TR(s_ui, "sd.not_init"));
        return;
    }
    uint32_t sectors = rd_u32(ctx + CTX_OFF_SECTORS);
    if (sectors == 0u) {
        str_app(buf, &p, cap, S5_UI_TR(s_ui, "sd.no_card"));
        return;
    }
    uint8_t  uhs2    = rd_u8(ctx + CTX_OFF_UHS2_ACTIVE);
    uint32_t mode_e8 = rd_u32(ctx + CTX_OFF_MODE_E8);
    uint32_t clk_div = rd_u32(ctx + CTX_OFF_CLK_DIV);
    uint8_t  tran    = rd_u8(ctx + CTX_OFF_TRAN_SPEED);
    uint32_t spd     = mode_e8 & 0x0Fu;
    uint32_t cur     = (mode_e8 >> 4) & 0x0Fu;

    const char *spd_s = "DS";
    if (uhs2) {
        spd_s = (spd == 7u) ? "UHS2-B" : "UHS2-A";
    } else if (spd == 4u) spd_s = "SDR50";
    else if (spd == 3u)   spd_s = "SDR25";
    else if (spd == 2u)   spd_s = "SDR12";
    else if (spd == 1u)   spd_s = "HS";

    const char *cur_s = "200mA";
    if (cur == 1u)      cur_s = "400mA";
    else if (cur == 2u) cur_s = "600mA";
    else if (cur == 3u) cur_s = "800mA";
    else if (cur >= 4u) cur_s = "2.88W";

    str_app(buf, &p, cap, spd_s);
    str_app(buf, &p, cap, " ");
    str_app(buf, &p, cap, cur_s);
    str_app(buf, &p, cap, " d=");
    str_app_u32(buf, &p, cap, clk_div);
    str_app(buf, &p, cap, " t=");
    str_app_hex2(buf, &p, cap, tran);
}

static void ui_fmt_slot1(void *ctx, char *buf, uint32_t cap) { (void)ctx; fmt_slot_info(0u, buf, cap); }
static void ui_fmt_slot2(void *ctx, char *buf, uint32_t cap) { (void)ctx; fmt_slot_info(1u, buf, cap); }

static void ui_fmt_diag(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (cap < 8u) return;
    buf[0] = '\0';
    uint32_t cached = rd_u32(VA_SLOT1_MODE_CACHE);
    str_app(buf, &p, cap, "C1=0x");
    str_app_hex2(buf, &p, cap, cached);
    str_app(buf, &p, cap, " PB=");
    str_app_u32(buf, &p, cap, s_pb_skip_hits);
    str_app(buf, &p, cap, " Fix=");
    str_app_u32(buf, &p, cap, s_grp4_fix_hits);
}

/* ========================= ABI v3 3-Phase Lifecycle ========================= */

static void sdfix_rollback_hooks(void) {
    if (!s_hook || !s_hook->hook_remove) return;
    if (s_hk_pb != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_pb);
        s_hk_pb = S5_HOOK_INVALID_ID;
    }
    if (s_hk_wifi != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_wifi);
        s_hk_wifi = S5_HOOK_INVALID_ID;
    }
    if (s_hk_s1 != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_s1);
        s_hk_s1 = S5_HOOK_INVALID_ID;
    }
    if (s_hk_grp4 != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_grp4);
        s_hk_grp4 = S5_HOOK_INVALID_ID;
    }
}

static int sdfix_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    if (!s_sys || !s_hook || !s_sched || !s_ui ||
        s_ui->struct_size < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close)))
        return -1;

    if (!sdfix_verify_fingerprints())
        return -3;

    s_boot_ready     = 0u;
    s_deinited       = 0u;
    s_upgrade_busy   = 0u;
    s_upgraded_mask  = 0u;
    s_cache_patched  = 0u;
    s_orig_s1_cache  = 0u;
    s_grp4_fix_hits  = 0u;
    s_wifi_skip_hits = 0u;
    s_pb_skip_hits   = 0u;
    s_hk_grp4        = S5_HOOK_INVALID_ID;
    s_hk_s1          = S5_HOOK_INVALID_ID;
    s_hk_wifi        = S5_HOOK_INVALID_ID;
    s_hk_pb          = S5_HOOK_INVALID_ID;
    s_next_grp4      = 0;
    s_next_s1        = 0;
    s_next_wifi      = 0;
    s_next_pb        = 0;

    (void)S5_UI_REG_TR(s_ui, k_sd_tr);

    S5UiHandle page = s_ui->add_l1_tab("sd.tab", FOURCC_SDFX);
    if (page < 0)
        return -10;

    static const S5UiItemSpec ITEMS[] = {
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sd.curr_fix", .get_val = ui_get_fix_curr, .set_val = ui_set_fix_curr,
        },
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 2u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sd.cache_fix", .get_val = ui_get_fix_cache, .set_val = ui_set_fix_cache,
        },
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 8u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sd.pb_fix", .get_val = ui_get_fix_pb_remount, .set_val = ui_set_fix_pb_remount,
        },
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 3u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sd.wifi_uhs2", .get_val = ui_get_keep_uhs2, .set_val = ui_set_keep_uhs2,
        },
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 4u, .kind = S5_UI_ACTION,
            .flags = 0u, .label = "sd.apply_now", .on_action = ui_act_apply_now,
        },
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "sd.slot1", .format_val = ui_fmt_slot1,
        },
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 6u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "sd.slot2", .format_val = ui_fmt_slot2,
        },
        {
            .plugin_fourcc = FOURCC_SDFX, .item_id = 7u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "sd.diag", .format_val = ui_fmt_diag,
        },
    };

    for (uint32_t i = 0u; i < (uint32_t)(sizeof(ITEMS) / sizeof(ITEMS[0])); ++i) {
        if (s_ui->register_item(page, &ITEMS[i]) < 0)
            return -11;
    }

    if (s_hook->hook_bl(VA_HOOK_GRP4_BL, (void *)sdfix_hook_grp4, &s_hk_grp4, &s_next_grp4) != S5_HOOK_OK ||
        s_hook->hook_bl(VA_HOOK_S1_BL,   (void *)sdfix_hook_s1_ioctl, &s_hk_s1, &s_next_s1) != S5_HOOK_OK ||
        s_hook->hook_bl(VA_HOOK_WIFI_BL, (void *)sdfix_hook_wifi_uhs, &s_hk_wifi, &s_next_wifi) != S5_HOOK_OK ||
        s_hook->hook_bl(VA_HOOK_PB_BL,   (void *)sdfix_hook_pb_uhs2, &s_hk_pb, &s_next_pb) != S5_HOOK_OK) {
        sdfix_rollback_hooks();
        return -12;
    }

    s_sys->trace_push('K');
    S5_SYS_LOG(s_sys, "[sd_fix] SD UHS-I current/cache/playback-remount fix ready\n");
    return 0;
}

static void sdfix_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (s_deinited) return;
    s_boot_ready = 1u;
    if ((s_fix_curr || s_fix_cache) && s_sched && s_sched->post_deferred) {
        (void)s_sched->post_deferred(50u, 1u, sdfix_deferred_apply_job, 0);
    }
}

static void sdfix_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinited = 1u;
    __asm__ volatile("dmb sy" ::: "memory");
    s_hk_grp4 = S5_HOOK_INVALID_ID;
    s_hk_s1   = S5_HOOK_INVALID_ID;
    s_hk_wifi = S5_HOOK_INVALID_ID;
    s_hk_pb   = S5_HOOK_INVALID_ID;

    if (s_cache_patched) {
        *(volatile uint32_t *)(uintptr_t)VA_SLOT1_MODE_CACHE = s_orig_s1_cache;
        if (s_sys && s_sys->dcache_clean)
            s_sys->dcache_clean(VA_SLOT1_MODE_CACHE, 4u);
        s_cache_patched = 0u;
    }
    /* On hot-unload only (never dram_sleep power-off), restore hot-upgraded slots to stock 200 mA */
    if (reason == S5_DEINIT_UNLOAD) {
        sdfix_restore_slots_200ma();
    }
}

static const S5PluginDesc g_sdfix_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "sd_fix",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = sdfix_on_register,
    .on_config_ready = sdfix_on_config_ready,
    .on_deinit       = sdfix_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry"), used))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_sdfix_desc;
}
