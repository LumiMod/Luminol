/* Electronic Shutter Burst Speed Unlocker & Precision Telemetry Plugin: burst.s5p (ABI v3)
 * Strict FAT32 8.3 Filename: burst.s5p | Unified Log Output: A:\S5_DK.LOG (when Debug Log ON)
 *
 * Root Cause & Mechanism (verified on Panasonic Lumix DC-S5 MC801 V2.90 03_program.bin + 14_eep_fix):
 *   - Stock DC-S5 V2.90 computes inter-frame extra wait VDs (`wait_vds`, in 59.94 Hz VD units,
 *     1 VD = 16.683 ms) at 0x064A847C -> BL 0x064A7FFA(shot_mode_info, is_eshut, is_afc_lv, flag_r7),
 *     reading factory table 14_eep_fix @ RAM 0x063188EC..0x06318912:
 *       * Burst-H + AFS/MF + Mechanical/EFC (0x06318900): wait_vds = 1 -> ~6.66-7.5 fps (physically limited)
 *       * Burst-H + AFS/MF + E-Shutter      (0x06318901): wait_vds = 4 -> artificially throttled to 9 VDs = 150.2 ms (~6.67 fps)!
 *       * Burst-H + AFC                     (0x0631890E): wait_vds = 0 -> pipeline-limited by LV + DFD AF
 *   - By chaining BL Hook 0x064A847C (outside all 49 Safe-Updater redlines, 0 bytes modified in NAND),
 *     electronic-shutter Burst-H AFS/MF can override wait_vds (4 -> 0 / 1 / 2 VDs) while strictly
 *     passing through mechanical shutter, EFC, AFC, Burst-M/L, and preserving the 1000-shot thermal
 *     guard at 0x064A8498.
 *   - Hooks 0x064A7428 (BL 0x064A83F2, shot start) and 0x064A64D6 (BL 0x064A6356, shot end / VD reload)
 *     to measure stock vs unlocked per-frame cadence (us/ms/fps, busy vs wait split) into unified A:\S5_DK.LOG.
 *
 * ABI v3 Safety Design:
 *   - Runtime 11-point MC801 V2.90 fingerprint check BEFORE UI/Hook registration (fail-closed -3).
 *   - S5IrqSpinlock (< 5 us pure RAM only; zero locks held across FW/FS/UI calls) + atomic in-flight counter.
 *   - Native Core S5_UI_FLAG_PERSIST for KV (zero SD I/O inside boot replay or set_val).
 *   - Core owns 0x0644F9BE dram_sleep teardown; on_deinit(UNLOAD) removes hooks + drains in-flight hook callers.
 *   - Zero-libc, aligned(64) log DMA buffer, single-function stack <= 1024 B.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "s5_sync.h"
#include "s5_prof.h"
#include "common/s5_common.h"
#include "burst_inc/s5_burst_logic.h"

#define FOURCC_BRST              0x54535242u /* "BRST" */

/* Verified MC801 V2.90 03_program.bin addresses (all outside 49 Safe-Updater redlines) */
#define VA_BURST_WAIT_VD_CALL    0x064A847Cu /* BL 0x064A7FFA: wait_vds lookup */
#define VA_BURST_WAIT_VD_NEXT    0x064A8480u /* str r0, [r6, #0x20]; ldr r0, [pc, #0x38] */
#define VA_SHOT_START_CALL       0x064A7428u /* BL 0x064A83F2: per-frame capture start (State 4) */
#define VA_SHOT_START_NEXT       0x064A742Cu /* movs r0, #5; b #0x064a755e */
#define VA_SHOT_END_CALL         0x064A64D6u /* BL 0x064A6356: per-frame capture end & VD reload */
#define VA_SHOT_END_NEXT         0x064A64DAu /* mov fp, r0; b #0x064a64b8 */

#define FN_BURST_WAIT_VD_TARGET  0x064A7FFAu /* push.w {r4, r5, r6, r7, r8, lr} */
#define FN_SHOT_START_TARGET     0x064A83F2u /* push {r4, r5, r6, lr}; ldr r5, [pc, #0xc8] */
#define FN_SHOT_END_TARGET       0x064A6356u /* ldr r2, [pc, #0x24c]; push {r4, r5, r6, lr} */
#define FN_IS_BURST_H            0x064A8870u /* Thumb |1: uint32_t is_burst_H(void *shot_mode_info) */
#define FN_HW_TIMER_RAW          0x066C19E2u /* Thumb |1: reads 1.6875 MHz SP804 down-counter via 0x067076D4(1) */

#define ADDR_RTOS_MAX_TID        0x08AA7FD4u /* >0 on real 3-core HW; 0 in single-core HLE QEMU */
#define ADDR_SHUTTER_TYPE_U16    0x08C52848u /* 0=MSHT, 1=ESHUT, 2=EFC */
#define ADDR_SHOT_INDEX_U32      0x08C52AB0u /* Current burst shot index */
#define ADDR_REMAIN_VD_U32       0x08C52AB4u /* Remaining wait VDs loaded by 0x064A6356 */
#define ADDR_RAM_WAIT_VD_U32     0x08AA034Cu /* Stored wait_vds from 0x064A7FFA (1000-shot guard -> 117) */

/* MC801 V2.90 stock Thumb halfword fingerprints */
#define FP_WAIT_NEXT_HW0         0x6230u
#define FP_WAIT_NEXT_HW1         0x480Eu
#define FP_START_NEXT_HW0        0x2005u
#define FP_START_NEXT_HW1        0xE096u
#define FP_END_NEXT_HW0          0x4683u
#define FP_END_NEXT_HW1          0xE7ECu
#define FP_WAIT_FN_HW0           0xE92Du
#define FP_WAIT_FN_HW1           0x41F0u
#define FP_START_FN_HW0          0xB570u
#define FP_START_FN_HW1          0x4D32u
#define FP_END_FN_HW0            0x4A93u
#define FP_END_FN_HW1            0xB570u
#define FP_BURST_H_HW0           0xB510u
#define FP_BURST_H_HW1           0x4604u
#define FP_TIMER_FN_HW0          0x2001u
#define FP_TIMER_FN_HW1          0xF045u

static const S5TrEntry k_br_tr[] = {
    TRANSLATION("br.clear",         S5_LANG_EN, "Clear Burst Log"),
    TRANSLATION("br.clear",         S5_LANG_ZH, "清空测速记录"),
    TRANSLATION("br.eshut",         S5_LANG_EN, "E-Shutter Burst"),
    TRANSLATION("br.eshut",         S5_LANG_ZH, "电子快门连拍"),
    TRANSLATION("br.idle",          S5_LANG_EN, "Idle"),
    TRANSLATION("br.idle",          S5_LANG_ZH, "待机"),
    TRANSLATION("br.latest",        S5_LANG_EN, "Latest Burst"),
    TRANSLATION("br.latest",        S5_LANG_ZH, "最近连拍实测"),
    TRANSLATION("br.mode_0vd",      S5_LANG_EN, "Max Unlock (0VD)"),
    TRANSLATION("br.mode_0vd",      S5_LANG_ZH, "极速解锁 (0VD)"),
    TRANSLATION("br.mode_1vd",      S5_LANG_EN, "Stable (1VD)"),
    TRANSLATION("br.mode_1vd",      S5_LANG_ZH, "高稳模式 (1VD)"),
    TRANSLATION("br.mode_2vd",      S5_LANG_EN, "Safe (2VD)"),
    TRANSLATION("br.mode_2vd",      S5_LANG_ZH, "保守模式 (2VD)"),
    TRANSLATION("br.mode_stock",    S5_LANG_EN, "Stock (4VD)"),
    TRANSLATION("br.mode_stock",    S5_LANG_ZH, "原厂默认 (4VD)"),
    TRANSLATION("br.recorded",      S5_LANG_EN, "Recorded Data"),
    TRANSLATION("br.recorded",      S5_LANG_ZH, "已记录数据"),
    TRANSLATION("br.sets_sp",       S5_LANG_EN, " sets "),
    TRANSLATION("br.sets_sp",       S5_LANG_ZH, "组 "),
    TRANSLATION("br.shots_lp",      S5_LANG_EN, " shots ("),
    TRANSLATION("br.shots_lp",      S5_LANG_ZH, "帧 ("),
    TRANSLATION("br.tab",           S5_LANG_EN, "Burst Speed"),
    TRANSLATION("br.tab",           S5_LANG_ZH, "连拍速度"),
    TRANSLATION("br.toast_cleared", S5_LANG_EN, "Burst log cleared"),
    TRANSLATION("br.toast_cleared", S5_LANG_ZH, "已清空测速记录"),
    TRANSLATION("br.zero_counts",   S5_LANG_EN, "0 sets 0 shots"),
    TRANSLATION("br.zero_counts",   S5_LANG_ZH, "0组 0帧"),
};

typedef uint32_t (*burst_wait_vd_fn)(void *shot_mode_info, uint32_t is_eshut, uint32_t is_afc_lv, uint32_t flag_r7);
typedef void     (*shot_start_fn)(uint32_t arg0);
typedef uint32_t (*shot_end_fn)(uint32_t arg0, uint32_t arg1);
typedef uint32_t (*is_burst_h_fn)(void *shot_mode_info);
typedef uint32_t (*hw_timer_raw_fn)(void);

static const S5SysSvc  *s_sys  = NULL;
static const S5HookSvc *s_hook = NULL;
static const S5UiSvc   *s_ui   = NULL;

static S5HookId         s_id_wait_vd    = S5_HOOK_INVALID_ID;
static S5HookId         s_id_shot_start = S5_HOOK_INVALID_ID;
static S5HookId         s_id_shot_end   = S5_HOOK_INVALID_ID;

static burst_wait_vd_fn s_next_wait_vd    = NULL;
static shot_start_fn    s_next_shot_start = NULL;
static shot_end_fn      s_next_shot_end   = NULL;

static volatile int32_t  s_mode     = BURST_MODE_0VD;
static volatile uint8_t  s_deinited = 0u;
static volatile uint32_t s_in_hook  = 0u;

static S5IrqSpinlock     s_lock = S5_IRQ_SPINLOCK_INIT;

/* Telemetry state in static .bss (all logs unified via S5_SYS_LOG into A:\S5_DK.LOG) */
static BurstState s_state;

static const char *const MODE_LABELS[BURST_MODE_COUNT] = {
    "br.mode_stock",
    "br.mode_0vd",
    "br.mode_1vd",
    "br.mode_2vd",
};

static inline uint16_t rd_u16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static inline uint32_t rd_u32(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

/* ============================================================================
 * Runtime Firmware Fingerprints & Timing Sampling
 * ============================================================================ */

static int is_thumb_bl_at(uint32_t va) {
    uint16_t hw0 = rd_u16(va);
    uint16_t hw1 = rd_u16(va + 2u);
    return (((hw0 & 0xF800u) == 0xF000u) && ((hw1 & 0xD000u) == 0xD000u)) ? 1 : 0;
}

static int burst_verify_stock_fingerprints(void) {
    if (!is_thumb_bl_at(VA_BURST_WAIT_VD_CALL) ||
        !is_thumb_bl_at(VA_SHOT_START_CALL) ||
        !is_thumb_bl_at(VA_SHOT_END_CALL))
        return 0;
    if (rd_u16(VA_BURST_WAIT_VD_NEXT) != FP_WAIT_NEXT_HW0 ||
        rd_u16(VA_BURST_WAIT_VD_NEXT + 2u) != FP_WAIT_NEXT_HW1)
        return 0;
    if (rd_u16(VA_SHOT_START_NEXT) != FP_START_NEXT_HW0 ||
        rd_u16(VA_SHOT_START_NEXT + 2u) != FP_START_NEXT_HW1)
        return 0;
    if (rd_u16(VA_SHOT_END_NEXT) != FP_END_NEXT_HW0 ||
        rd_u16(VA_SHOT_END_NEXT + 2u) != FP_END_NEXT_HW1)
        return 0;
    if (rd_u16(FN_BURST_WAIT_VD_TARGET) != FP_WAIT_FN_HW0 ||
        rd_u16(FN_BURST_WAIT_VD_TARGET + 2u) != FP_WAIT_FN_HW1)
        return 0;
    if (rd_u16(FN_SHOT_START_TARGET) != FP_START_FN_HW0 ||
        rd_u16(FN_SHOT_START_TARGET + 2u) != FP_START_FN_HW1)
        return 0;
    if (rd_u16(FN_SHOT_END_TARGET) != FP_END_FN_HW0 ||
        rd_u16(FN_SHOT_END_TARGET + 2u) != FP_END_FN_HW1)
        return 0;
    if (rd_u16(FN_IS_BURST_H) != FP_BURST_H_HW0 ||
        rd_u16(FN_IS_BURST_H + 2u) != FP_BURST_H_HW1)
        return 0;
    if (rd_u16(FN_HW_TIMER_RAW) != FP_TIMER_FN_HW0 ||
        rd_u16(FN_HW_TIMER_RAW + 2u) != FP_TIMER_FN_HW1)
        return 0;
    return 1;
}

static void burst_now(uint32_t *out_ms, uint32_t *out_raw, uint8_t *out_has_hw) {
    *out_ms = s5_prof_tick_ms();
    if (rd_u32(ADDR_RTOS_MAX_TID) != 0u) {
        hw_timer_raw_fn fn = (hw_timer_raw_fn)(uintptr_t)(FN_HW_TIMER_RAW | 1u);
        *out_raw = fn();
        *out_has_hw = 1u;
    } else {
        *out_raw = 0u;
        *out_has_hw = 0u;
    }
}

/* ============================================================================
 * Firmware Hooks (Zero blocking / Zero SD I/O inside capture path)
 * ============================================================================ */

static uint32_t hook_burst_wait_vd(void *shot_mode_info, uint32_t is_eshut,
                                   uint32_t is_afc_lv, uint32_t flag_r7) {
    (void)__sync_add_and_fetch(&s_in_hook, 1u);
    uint32_t orig_vd = 0u;
    burst_wait_vd_fn next = s_next_wait_vd;
    if (next)
        orig_vd = next(shot_mode_info, is_eshut, is_afc_lv, flag_r7);

    uint8_t deinited = __atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE);
    if (deinited != 0u) {
        (void)__sync_sub_and_fetch(&s_in_hook, 1u);
        return orig_vd;
    }

    uint32_t burst_h = 0u;
    if (shot_mode_info) {
        is_burst_h_fn fn_h = (is_burst_h_fn)(uintptr_t)(FN_IS_BURST_H | 1u);
        burst_h = fn_h(shot_mode_info);
    }

    int32_t mode = __atomic_load_n(&s_mode, __ATOMIC_RELAXED);
    uint32_t used_vd = burst_compute_used_vd(orig_vd, mode, is_eshut, is_afc_lv, burst_h, 0u);
    uint16_t st = rd_u16(ADDR_SHUTTER_TYPE_U16);
    uint32_t now_ms = s5_prof_tick_ms();
    uint32_t shot_idx = rd_u32(ADDR_SHOT_INDEX_U32);

    uint32_t cpsr = s5_irq_lock_acquire(&s_lock);
    (void)burst_on_wait_vd(&s_state,
                           now_ms,
                           shot_idx,
                           (uint8_t)mode,
                           (uint8_t)(is_eshut ? 1u : 0u),
                           (uint8_t)(is_afc_lv ? 1u : 0u),
                           (uint8_t)(burst_h ? 1u : 0u),
                           (uint8_t)(st & 0xFFu),
                           (uint8_t)(orig_vd & 0xFFu),
                           (uint8_t)(used_vd & 0xFFu));
    s5_irq_lock_release(&s_lock, cpsr);

    (void)__sync_sub_and_fetch(&s_in_hook, 1u);
    return used_vd;
}

static void hook_shot_start(uint32_t arg0) {
    (void)__sync_add_and_fetch(&s_in_hook, 1u);
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t now_ms, now_raw;
        uint8_t now_hw;
        burst_now(&now_ms, &now_raw, &now_hw);

        uint32_t shot_idx = rd_u32(ADDR_SHOT_INDEX_U32);
        uint8_t st8       = (uint8_t)(rd_u16(ADDR_SHUTTER_TYPE_U16) & 0xFFu);
        uint8_t ram_vd    = (uint8_t)(rd_u32(ADDR_RAM_WAIT_VD_U32) & 0xFFu);
        uint8_t mode      = (uint8_t)__atomic_load_n(&s_mode, __ATOMIC_RELAXED);

        uint32_t cpsr = s5_irq_lock_acquire(&s_lock);
        burst_record_shot_start(&s_state, now_ms, now_raw, now_hw,
                                shot_idx, st8, ram_vd, mode);
        s5_irq_lock_release(&s_lock, cpsr);
    }

    shot_start_fn next = s_next_shot_start;
    if (next)
        next(arg0);

    (void)__sync_sub_and_fetch(&s_in_hook, 1u);
}

static uint32_t hook_shot_end(uint32_t arg0, uint32_t arg1) {
    (void)__sync_add_and_fetch(&s_in_hook, 1u);
    uint32_t rc = 0u;
    shot_end_fn next = s_next_shot_end;
    if (next)
        rc = next(arg0, arg1);

    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t end_ms, end_raw;
        uint8_t end_hw;
        burst_now(&end_ms, &end_raw, &end_hw);

        uint8_t ram_vd    = (uint8_t)(rd_u32(ADDR_RAM_WAIT_VD_U32) & 0xFFu);
        uint8_t loaded_vd = (uint8_t)(rd_u32(ADDR_REMAIN_VD_U32) & 0xFFu);

        BurstSession snap;
        int log_sess = 0;
        int dbg_on = S5_SYS_LOG_ENABLED(s_sys);

        uint32_t cpsr = s5_irq_lock_acquire(&s_lock);
        uint8_t had_pending = s_state.pending_frame;
        burst_record_shot_end(&s_state, end_ms, end_raw, end_hw, ram_vd, loaded_vd);
        if (had_pending && dbg_on && s_state.has_active_sess && s_state.cur_sess_slot < BURST_MAX_SESSIONS) {
            const BurstSession *cur = &s_state.sessions[s_state.cur_sess_slot];
            uint32_t ic = cur->interval_cnt;
            /* Log current session at power-of-two milestones (1,2,4,8,16,...) to bound 4 KiB ring usage */
            if (cur->valid && ic > 0u && (ic & (ic - 1u)) == 0u) {
                s5_memcpy(&snap, cur, (uint32_t)sizeof(snap));
                log_sess = 1;
            }
        }
        s5_irq_lock_release(&s_lock, cpsr);

        if (log_sess) {
            S5_SYS_LOG_BLOCK(s_sys, {
                char line[96];
                uint32_t lp = 0u;
                uint32_t avg_us = snap.sum_dt_us / snap.interval_cnt;
                line[0] = '\0';
                s5_str_append(line, &lp, sizeof(line), "[burst] S");
                s5_str_append_u32(line, &lp, sizeof(line), snap.session_id);
                s5_str_append(line, &lp, sizeof(line), " vd=");
                s5_str_append_u32(line, &lp, sizeof(line), snap.orig_vd);
                s5_str_append(line, &lp, sizeof(line), "->");
                s5_str_append_u32(line, &lp, sizeof(line), snap.used_vd);
                s5_str_append(line, &lp, sizeof(line), " avg=");
                burst_append_ms_1dec(line, &lp, sizeof(line), avg_us);
                s5_str_append(line, &lp, sizeof(line), "ms ");
                burst_append_fps_2dec(line, &lp, sizeof(line), avg_us);
                s5_str_append(line, &lp, sizeof(line), "fps\n");
                s_sys->log_str(line);
            });
        }
    }

    (void)__sync_sub_and_fetch(&s_in_hook, 1u);
    return rc;
}

/* ============================================================================
 * Hook Rollback & ABI v3 Teardown
 * ============================================================================ */

/* Rollback ONLY during partial burst_on_register() failure (before plugin is active).
 * Never call hook_remove() inside on_deinit(): Core's s5_hook_remove_owner() ALREADY
 * detached our hook slots before S5_DEINIT_UNLOAD (and s5_hook_remove_all() runs on
 * S5_DEINIT_POWER_OFF); calling hook_remove() on stale IDs could remove another plugin's
 * newly allocated hook slot! */
static void burst_rollback_init_hooks(void) {
    __atomic_store_n(&s_deinited, 1u, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy" ::: "memory");
    if (s_hook && s_hook->hook_remove) {
        if (s_id_wait_vd != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_id_wait_vd);
            s_id_wait_vd = S5_HOOK_INVALID_ID;
        }
        if (s_id_shot_start != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_id_shot_start);
            s_id_shot_start = S5_HOOK_INVALID_ID;
        }
        if (s_id_shot_end != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_id_shot_end);
            s_id_shot_end = S5_HOOK_INVALID_ID;
        }
    }
    if (s_sys && s_sys->yield_ms) {
        for (uint32_t w = 0u;
             __atomic_load_n(&s_in_hook, __ATOMIC_ACQUIRE) != 0u && w < 200u;
             ++w) {
            s_sys->yield_ms(1u);
        }
        s_sys->yield_ms(2u);
    }
}

static void burst_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    __atomic_store_n(&s_deinited, 1u, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy" ::: "memory");

    s_id_wait_vd    = S5_HOOK_INVALID_ID;
    s_id_shot_start = S5_HOOK_INVALID_ID;
    s_id_shot_end   = S5_HOOK_INVALID_ID;

    if (reason == S5_DEINIT_UNLOAD && s_sys && s_sys->yield_ms) {
        for (uint32_t w = 0u;
             __atomic_load_n(&s_in_hook, __ATOMIC_ACQUIRE) != 0u && w < 200u;
             ++w) {
            s_sys->yield_ms(1u);
        }
        s_sys->yield_ms(2u);
    }
}

/* ============================================================================
 * Luminol UI Callbacks (Zero SD I/O during boot KV replay)
 * ============================================================================ */

static int32_t burst_get_mode(void *ctx) {
    (void)ctx;
    return __atomic_load_n(&s_mode, __ATOMIC_RELAXED);
}

static void burst_set_mode(void *ctx, int32_t val) {
    (void)ctx;
    if (val < 0) val = 0;
    if (val >= BURST_MODE_COUNT) val = BURST_MODE_COUNT - 1;
    __atomic_store_n(&s_mode, val, __ATOMIC_RELEASE);
}

static void burst_fmt_latest(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    if (!buf || max_len == 0u) return;

    BurstSession snap;
    int found = 0;
    uint32_t cpsr = s5_irq_lock_acquire(&s_lock);
    const BurstSession *s = burst_find_latest_measured_session(&s_state);
    if (s) {
        s5_memcpy(&snap, s, (uint32_t)sizeof(snap));
        found = 1;
    }
    s5_irq_lock_release(&s_lock, cpsr);

    burst_format_session_summary_lang(found ? &snap : NULL, buf, max_len, s5_ui_svc_lang(s_ui));
}

static void burst_fmt_counts(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    if (!buf || max_len == 0u) return;

    uint32_t scount, tframes;
    uint8_t has_active, st = 0u, afc = 0u;

    uint32_t cpsr = s5_irq_lock_acquire(&s_lock);
    scount = (s_state.sess_head < BURST_MAX_SESSIONS) ? s_state.sess_head : BURST_MAX_SESSIONS;
    tframes = s_state.total_frames;
    has_active = s_state.has_active_sess;
    if (has_active) {
        const BurstSession *cur = &s_state.sessions[s_state.cur_sess_slot];
        st  = cur->shutter_type;
        afc = cur->is_afc;
    }
    s5_irq_lock_release(&s_lock, cpsr);

    if (scount == 0u && tframes == 0u) {
        (void)s5_strcpy_lim(buf, S5_UI_TR(s_ui, "br.zero_counts"), max_len);
        return;
    }
    uint32_t pos = 0u;
    s5_str_append_u32(buf, &pos, max_len, scount);
    s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, "br.sets_sp"));
    s5_str_append_u32(buf, &pos, max_len, tframes);
    s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, "br.shots_lp"));
    s5_str_append(buf, &pos, max_len, has_active ? burst_shutter_tag(st, afc) : S5_UI_TR(s_ui, "br.idle"));
    s5_str_append_ch(buf, &pos, max_len, ')');
}

static void burst_act_clear(void *ctx) {
    (void)ctx;
    if (__atomic_load_n(&s_deinited, __ATOMIC_ACQUIRE) != 0u) return;
    uint32_t cpsr = s5_irq_lock_acquire(&s_lock);
    burst_state_reset(&s_state);
    s5_irq_lock_release(&s_lock, cpsr);

    if (s_ui) {
        if (s_ui->is_open && s_ui->is_open())
            s_ui->invalidate();
        s_ui->toast("br.toast_cleared", 1200u);
    }
}

/* ============================================================================
 * ABI v3 Entrypoint & Service Registration
 * ============================================================================ */

static int burst_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys  = (const S5SysSvc  *)ctx->query_service(S5_SVC_SYS,  1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui   = (const S5UiSvc   *)ctx->query_service(S5_SVC_UI,   1u);
    if (!s_sys  || s_sys->struct_size  < (uint32_t)(offsetof(S5SysSvc, hw_cold_reboot) + sizeof(s_sys->hw_cold_reboot)) ||
        !s_hook || s_hook->struct_size < (uint32_t)sizeof(S5HookSvc) ||
        !s_ui   || s_ui->struct_size   < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close))) {
        return -2;
    }

    if (!burst_verify_stock_fingerprints())
        return -3;

    s_id_wait_vd    = S5_HOOK_INVALID_ID;
    s_id_shot_start = S5_HOOK_INVALID_ID;
    s_id_shot_end   = S5_HOOK_INVALID_ID;
    s_next_wait_vd    = NULL;
    s_next_shot_start = NULL;
    s_next_shot_end   = NULL;

    __atomic_store_n(&s_deinited, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_in_hook,  0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_mode,     BURST_MODE_0VD, __ATOMIC_RELEASE);
    s5_irq_lock_init(&s_lock);
    burst_state_reset(&s_state);

    /* Register Luminol UI BEFORE hooks so UI failure never publishes live firmware hooks */
    (void)S5_UI_REG_TR(s_ui, k_br_tr);

    S5UiHandle l1 = s_ui->add_l1_tab("br.tab", FOURCC_BRST);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[4] = {
        {
            .plugin_fourcc = FOURCC_BRST, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "br.eshut",
            .enum_labels = MODE_LABELS, .enum_count = BURST_MODE_COUNT,
            .get_val = burst_get_mode, .set_val = burst_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_BRST, .item_id = 2u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "br.latest",
            .format_val = burst_fmt_latest,
        },
        {
            .plugin_fourcc = FOURCC_BRST, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "br.recorded",
            .format_val = burst_fmt_counts,
        },
        {
            .plugin_fourcc = FOURCC_BRST, .item_id = 5u, .kind = S5_UI_ACTION,
            .label = "br.clear",
            .on_action = burst_act_clear,
        },
    };

    for (uint32_t i = 0u; i < 4u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11 - (int)i;
    }

    if (s_hook->hook_bl(VA_BURST_WAIT_VD_CALL, (void *)hook_burst_wait_vd,
                        &s_id_wait_vd, (void **)&s_next_wait_vd) != S5_HOOK_OK) {
        S5_SYS_LOG(s_sys, "[burst] FAIL: hook 0x064A847C\n");
        return -4;
    }
    if (s_hook->hook_bl(VA_SHOT_START_CALL, (void *)hook_shot_start,
                        &s_id_shot_start, (void **)&s_next_shot_start) != S5_HOOK_OK) {
        burst_rollback_init_hooks();
        S5_SYS_LOG(s_sys, "[burst] FAIL: hook 0x064A7428\n");
        return -5;
    }
    if (s_hook->hook_bl(VA_SHOT_END_CALL, (void *)hook_shot_end,
                        &s_id_shot_end, (void **)&s_next_shot_end) != S5_HOOK_OK) {
        burst_rollback_init_hooks();
        S5_SYS_LOG(s_sys, "[burst] FAIL: hook 0x064A64D6\n");
        return -6;
    }

    s_sys->trace_push('B');
    S5_SYS_LOG(s_sys, "[burst] E-Shutter burst unlock + telemetry ready (0x064A847C/7428/64D6)\n");
    return 0;
}

static const S5PluginDesc g_burst_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "burst",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = burst_on_register,
    .on_config_ready = 0,
    .on_deinit       = burst_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_burst_desc;
}
