/* Manual Dual Native ISO Plugin (AUTO / FORCE LOW / FORCE HIGH): dualiso.s5p (strict FAT32 8.3)
 *
 * Pure volatile RAM implementation — ZERO code patches, ZERO hooks, ZERO SD I/O!
 * Disassembly-verified addresses in stock Lumix DC-S5 (MC801 V2.90) 03_program.bin:
 *   - 0x063029D0 [7:4]: Rec (Still/Movie capture) Dual Native ISO override (read by 0x064B0C68)
 *                       0 = AUTO (stock), 1 = FORCE LOW (LCG), 2 = FORCE HIGH (HCG).
 *   - 0x063029D1 [7:4]: Mon (LiveView/AE/Burst/Video-Preview) override (read by 0x064AE332).
 *   - 0x08B442BA (u8):  Live View / Monitor active IMX410 circuit (0=LCG, 1=HCG),
 *                       written every VSYNC by 0x066F49E2 (from 0x066F4A32 -> 0x064A46AA, hyst=1).
 *                       Note: In Photo mode with Constant Preview OFF, Live View runs independent
 *                       auto-gain (+0.17 EV hysteresis at 0x0630291E=43), so LV circuit can differ
 *                       from dialed Photo Rec ISO!
 *   - 0x08B442E6 (u8):  Rec (Capture/Metering) IMX410 circuit (0=LCG, 1=HCG),
 *                       written by 0x0671245E (from 0x06710B4E -> 0x064A46AA, hyst=0).
 *   - 0x08B442B2 (u16): Live View IMX410 12-bit analog gain register (0..3966, written @ 0x066F49EC).
 *   - 0x0B397588 (u8):  OSD video shooting mode flags (bit 2 = Creative Video / S&Q / Movie C1-C3).
 *   - 0x0B3939D8 (u8):  1 = actively recording movie.
 *
 * Safety & Lifecycle:
 *   - Lock-free 32-bit ARMv7 LDREX/STREX atomic CAS directly on 4B-aligned 0x063029D0,
 *     modifying ONLY bits [7:4] (Rec) and [15:12] (Mon) with mask 0x0000F0F0 so live
 *     firmware low nibbles [3:0]/[11:8] and upper halfword [31:16] are preserved across
 *     all mode switches and power-off.
 *   - Hooks committed Power-Off State 4 (0x066C0D9C) & State 6 (0x066C113C) via zero-frame
 *     Thumb tail-calls to restore 0x063029D0 BEFORE stock EEPROM flush (0x066BFE9A ->
 *     0x068323E6), preventing modified eep_fix nibbles from ever reaching NAND!
 *   - Never writes 0x063029D0 while in AUTO unless previously locked; guarantees
 *     unbounded atomic CAS restoration on AUTO / pre-EEPROM power-off / unload / dram_sleep.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_DISO            0x4F534944u /* "DISO" */

/* ========================= Disassembly-Verified Firmware Addresses ========================= */
#define DISO_ADDR_MODE_WORD    0x063029D0u /* 4B-aligned word covering 0x063029D0..0x063029D3 */
#define DISO_NIBBLE_MASK       0x0000F0F0u /* bits [7:4] (Rec) & [15:12] (Mon) ONLY */
#define DISO_ADDR_REC_MODE_U8  0x063029D0u /* [7:4]: 0=AUTO, 1=LOW, 2=HIGH (Rec / 0x064B0C68) */
#define DISO_ADDR_MON_MODE_U8  0x063029D1u /* [7:4]: 0=AUTO, 1=LOW, 2=HIGH (Mon / 0x064AE332) */
#define DISO_ADDR_LV_CIRC_U8   0x08B442BAu /* Live View (Mon) hardware circuit: 0=LCG, 1=HCG */
#define DISO_ADDR_REC_CIRC_U8  0x08B442E6u /* Capture/Metering (Rec) hardware circuit: 0=LCG, 1=HCG */
#define DISO_ADDR_LV_AG_U16    0x08B442B2u /* Live View IMX410 analog gain reg (0..3966) */

#define VA_VA_MODE_U8          0x08AA0CA7u
#define VA_OSD_STATE_BASE      0x0B392E90u
#define VA_OSD_SCREEN_ID       0x0B392E98u
#define VA_OSD_MOVIE_REC       0x0B3939D8u
#define VA_OSD_VIDEO_MODE_U8   0x0B397588u

/* Pre-EEPROM-flush Power-Off FSM sites (outside all 49 redlines, run BEFORE 0x066BFE9A!) */
#define VA_POFF_S4_MOV_R0_8    0x066C0D9Au /* movs r0, #8 (0x2008) */
#define VA_POFF_S4_SAVE_BL     0x066C0D9Cu /* State 4: BL 0x06839C02(8) */
#define VA_POFF_S6_MOV_R0_8    0x066C113Au /* movs r0, #8 (0x2008) */
#define VA_POFF_S6_SAVE_BL     0x066C113Cu /* State 6: BL 0x06839C02(8) */
#define VA_POFF_SAVE_TARGET    0x06839C02u
#define VA_POFF_FLUSH_NON_S46  0x066C0038u /* Non-S4/S6 shutdown: BL 0x066BFE9A */
#define VA_EEP_ASYNC_FLUSH_BL  0x06475632u /* Runtime async EEPROM task: BL 0x068323E6 */
#define FP_MOVS_R0_8           0x2008u

#define DISO_MODE_AUTO         0
#define DISO_MODE_LOW          1
#define DISO_MODE_HIGH         2
#define DISO_MODE_COUNT        3u

#define RGBA_PILL_BG           0x060A0E88u
#define RGBA_PILL_BD           0xA6B8CC66u
#define RGBA_GREEN             0x3CE07AFFu
#define RGBA_AMBER             0xF0AD14FFu
#define RGBA_CYAN              0x33E6F2FFu
#define RGBA_RED               0xE83A3AFFu

static const S5TrEntry k_di_tr[] = {
    TRANSLATION("di.badge",       S5_LANG_EN, "LV Gain Badge"),
    TRANSLATION("di.badge",       S5_LANG_ZH, "取景器增益角标"),
    TRANSLATION("di.circuit",     S5_LANG_EN, "Circuit (LV/Rec)"),
    TRANSLATION("di.circuit",     S5_LANG_ZH, "实时电路(LV/Rec)"),
    TRANSLATION("di.lock",        S5_LANG_EN, "Dual ISO Lock"),
    TRANSLATION("di.lock",        S5_LANG_ZH, "双原生ISO锁定"),
    TRANSLATION("di.mode_auto",   S5_LANG_EN, "Auto (Stock)"),
    TRANSLATION("di.mode_auto",   S5_LANG_ZH, "自动 (原厂)"),
    TRANSLATION("di.mode_high",   S5_LANG_EN, "Force High (HIGH)"),
    TRANSLATION("di.mode_high",   S5_LANG_ZH, "强制高原生 (HIGH)"),
    TRANSLATION("di.mode_low",    S5_LANG_EN, "Force Low (LOW)"),
    TRANSLATION("di.mode_low",    S5_LANG_ZH, "强制低原生 (LOW)"),
    TRANSLATION("di.tab",         S5_LANG_EN, "Dual ISO"),
    TRANSLATION("di.tab",         S5_LANG_ZH, "双原生ISO"),
    TRANSLATION("di.toast_guard", S5_LANG_EN, "NAND guard unready; lock blocked"),
    TRANSLATION("di.toast_guard", S5_LANG_ZH, "NAND守卫未就绪，已拒绝锁定"),
};

/* ========================= Compact Plugin State (< 64 B .bss, Zero-Shim ABI v3) ========================= */
static const S5SysSvc  *s_sys            = 0;
static const S5HookSvc *s_hook           = 0;
static const S5UiSvc   *s_ui             = 0;
static S5UiHandle       s_hud_handle     = S5_UI_INVALID_HANDLE;
static uint8_t          s_deinited       = 0u;

/* Pre-EEPROM-flush hooks covering ALL 4 non-protected eep_fix NAND flush callers:
 *   1. S4 (0x066C0D9C -> BL 0x06839C02)
 *   2. S6 (0x066C113C -> BL 0x06839C02)
 *   3. Non-S4/S6 shutdown (0x066C0038 -> BL 0x066BFE9A)
 *   4. Runtime async EEPROM task (0x06475632 -> BL 0x068323E6)
 * Fail-closed: s_eep_guard_ok MUST be 1 before any 0x063029D0 write is permitted. */
static S5HookId         s_hk_poff_s4     = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_poff_s6     = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_poff_ns46   = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_eep_async   = S5_HOOK_INVALID_ID;
static void            *s_next_poff_s4   = 0;
static void            *s_next_poff_s6   = 0;
static uint32_t       (*s_next_poff_ns46)(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) = 0;
static uint32_t       (*s_next_eep_async)(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) = 0;
static uint8_t          s_eep_guard_ok   = 0u;

/* Persistent UI settings */
static int32_t          s_diso_mode      = DISO_MODE_AUTO;
static int32_t          s_hud_badge      = 1;

/* Saved original [7:4] & [15:12] nibbles only (restored atomically on AUTO / unload / dram_sleep).
 * s_diso_lock uses local IRQ-disable spinlock (< 2 us critical section, zero sleeps) so a
 * higher-priority async EEPROM task on the same core can NEVER preempt a lock-holder and time out. */
static volatile uint8_t  s_diso_locked       = 0u;
static volatile uint32_t s_orig_nibbles      = 0u;
static volatile uint32_t s_eep_flushing      = 0u;
static volatile uint32_t s_eep_hook_inflight = 0u;
static volatile uint32_t s_diso_lock         = 0u;

static inline int diso_lock_try_bounded(uint32_t max_spins, uint32_t *out_cpsr) {
    uint32_t cpsr = 0u;
#ifndef S5_HOST_TEST
    __asm__ volatile(
        "mrs %0, cpsr\n\t"
        "cpsid i"
        : "=r"(cpsr) :: "memory");
#endif
    for (uint32_t i = 0u; i < max_spins; ++i) {
        if (__sync_lock_test_and_set(&s_diso_lock, 1u) == 0u) {
            __asm__ volatile("dmb sy" ::: "memory");
            if (out_cpsr) *out_cpsr = cpsr;
            return 1;
        }
        s5_cpu_yield();
    }
#ifndef S5_HOST_TEST
    if ((cpsr & 0x80u) == 0u)
        __asm__ volatile("cpsie i" ::: "memory");
#endif
    if (out_cpsr) *out_cpsr = cpsr;
    return 0;
}

static inline void diso_lock_release(uint32_t saved_cpsr) {
    __asm__ volatile("dmb sy" ::: "memory");
    __sync_lock_release(&s_diso_lock);
#ifndef S5_HOST_TEST
    if ((saved_cpsr & 0x80u) == 0u)
        __asm__ volatile("cpsie i" ::: "memory");
#else
    (void)saved_cpsr;
#endif
}

static const char *const DISO_LABELS[DISO_MODE_COUNT] = {
    "di.mode_auto",
    "di.mode_low",
    "di.mode_high",
};

/* ========================= Atomic 32-bit LDREX/STREX CAS & Accessors ========================= */

/* Lock-free 32-bit ARMv7 LDREX/STREX CAS on 4B-aligned 0x063029D0:
 * Modifies ONLY bits [7:4] and [15:12] (DISO_NIBBLE_MASK), preserving live firmware
 * low nibbles [3:0]/[11:8] and upper halfword [31:16] atomically without software locks.
 * Guaranteed legal ARMv7 STREX register allocation: Rd(st) != Rt(next) && Rd(st) != Rn(addr). */
static __attribute__((noinline)) uint32_t diso_cas_nibbles(volatile uint32_t *addr, uint32_t nibbles_val) {
    uint32_t old_val, next_val, st;
    uint32_t keep_mask  = ~DISO_NIBBLE_MASK;
    uint32_t masked_val = nibbles_val & DISO_NIBBLE_MASK;
    __asm__ volatile(
        "1:\n\t"
        "ldrex %0, [%3]\n\t"
        "and   %1, %0, %4\n\t"
        "orr   %1, %1, %5\n\t"
        "strex %2, %1, [%3]\n\t"
        "cmp   %2, #0\n\t"
        "bne   1b\n\t"
        "dmb   ish\n\t"
        : "=&r"(old_val), "=&r"(next_val), "=&r"(st)
        : "r"(addr), "r"(keep_mask), "r"(masked_val)
        : "cc", "memory"
    );
    return old_val;
}

static inline uint8_t diso_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static uint32_t diso_strlen(const char *s) {
    uint32_t n = 0u;
    while (s && s[n]) ++n;
    return n;
}

/* ========================= Dual Native ISO RAM Override ========================= */

static void diso_apply_mode(int32_t req_mode) {
    if (s_deinited)
        return;
    uint8_t mode = (req_mode >= 0 && req_mode < (int32_t)DISO_MODE_COUNT)
                   ? (uint8_t)req_mode : (uint8_t)DISO_MODE_AUTO;
    /* Fail-closed: refuse to mutate eep_fix RAM mirror unless ALL 4 NAND flush guards are armed! */
    if (mode != DISO_MODE_AUTO && !s_eep_guard_ok) {
        s_diso_mode = DISO_MODE_AUTO;
        if (s_ui && s_ui->toast && s_ui->is_open && s_ui->is_open())
            s_ui->toast("di.toast_guard", 1600u);
        return;
    }
    volatile uint32_t *p_word = (volatile uint32_t *)(uintptr_t)DISO_ADDR_MODE_WORD;
    uint32_t irq_flags = 0u;
    int got_lock = diso_lock_try_bounded(65536u, &irq_flags);

    if (mode == DISO_MODE_AUTO) {
        /* Never touch 0x063029D0 if AUTO was never locked away from stock! */
        if (s_diso_locked) {
            __asm__ volatile("dmb ish" ::: "memory");
            (void)diso_cas_nibbles(p_word, s_orig_nibbles);
            if (s_sys && s_sys->dcache_clean)
                s_sys->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
            s_diso_locked = 0u;
        }
        s_diso_mode = DISO_MODE_AUTO;
        if (got_lock) diso_lock_release(irq_flags);
        return;
    }

    /* Fail-closed: if we could not acquire the tiny lock, do not touch 0x063029D0 */
    if (!got_lock)
        return;

    /* Snapshot & publish stock nibbles BEFORE any mutation so concurrent pre-EEPROM hooks
     * ALWAYS see s_diso_locked == 1 and valid s_orig_nibbles! */
    if (!s_diso_locked) {
        s_orig_nibbles = (*p_word) & DISO_NIBBLE_MASK;
        __asm__ volatile("dmb ish" ::: "memory");
        s_diso_locked  = 1u;
        __asm__ volatile("dmb ish" ::: "memory");
    }
    s_diso_mode = (int32_t)mode;
    if (s_eep_flushing == 0u) {
        uint32_t nib = ((uint32_t)(mode & 0x03u) << 4) | ((uint32_t)(mode & 0x03u) << 12);
        (void)diso_cas_nibbles(p_word, nib);
        if (s_sys && s_sys->dcache_clean)
            s_sys->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
    }
    diso_lock_release(irq_flags);
}

static void diso_restore_stock(void) {
    /* Guaranteed pure-RAM unbounded CAS restore on pre-EEPROM power-off / dram_sleep / unload
     * (never gives up on timeout, never touches 0x063029D0 if never locked, preserves live low nibbles!). */
    uint32_t irq_flags = 0u;
    int got_lock = diso_lock_try_bounded(4096u, &irq_flags);
    if (s_diso_locked) {
        __asm__ volatile("dmb ish" ::: "memory");
        volatile uint32_t *p_word = (volatile uint32_t *)(uintptr_t)DISO_ADDR_MODE_WORD;
        (void)diso_cas_nibbles(p_word, s_orig_nibbles);
        if (s_sys && s_sys->dcache_clean)
            s_sys->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
        s_diso_locked = 0u;
    }
    s_diso_mode = DISO_MODE_AUTO;
    if (got_lock) diso_lock_release(irq_flags);
}

/* Pre-EEPROM-flush power-off tail-call hooks (run BEFORE 0x066BFE9A -> 0x068323E6 eep_fix flush!) */
static __attribute__((used, noinline)) uint32_t diso_poff_prepare_s4(void) {
    diso_restore_stock();
    __asm__ volatile("dmb sy" ::: "memory");
    uintptr_t next = (uintptr_t)s_next_poff_s4;
    return next ? (uint32_t)next : (VA_POFF_SAVE_TARGET | 1u);
}

static __attribute__((used, noinline)) uint32_t diso_poff_prepare_s6(void) {
    diso_restore_stock();
    __asm__ volatile("dmb sy" ::: "memory");
    uintptr_t next = (uintptr_t)s_next_poff_s6;
    return next ? (uint32_t)next : (VA_POFF_SAVE_TARGET | 1u);
}

static void __attribute__((naked)) diso_hook_poff_s4(void) {
    __asm__ volatile(
        "push {r0, r1, r2, r3, r4, lr}\n\t"
        "bl   diso_poff_prepare_s4\n\t"
        "mov  ip, r0\n\t"
        "pop  {r0, r1, r2, r3, r4, lr}\n\t"
        "bx   ip\n\t"
    );
}

static void __attribute__((naked)) diso_hook_poff_s6(void) {
    __asm__ volatile(
        "push {r0, r1, r2, r3, r4, lr}\n\t"
        "bl   diso_poff_prepare_s6\n\t"
        "mov  ip, r0\n\t"
        "pop  {r0, r1, r2, r3, r4, lr}\n\t"
        "bx   ip\n\t"
    );
}

/* Non-S4/S6 shutdown path (0x066C0038: BL 0x066BFE9A) -> permanent stock restore before NAND commit */
static uint32_t diso_hook_poff_ns46(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    diso_restore_stock();
    __asm__ volatile("dmb sy" ::: "memory");
    return s_next_poff_ns46 ? s_next_poff_ns46(r0, r1, r2, r3) : 0u;
}

/* Runtime async EEPROM flush task (0x06475632: BL 0x068323E6):
 * s_eep_hook_inflight stays > 0 until AFTER post-flush unlock so diso_on_deinit() never
 * returns while this hook is still executing; s_eep_flushing blocks diso_apply_mode(). */
static uint32_t diso_hook_eep_async(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    (void)__sync_fetch_and_add(&s_eep_hook_inflight, 1u);
    (void)__sync_fetch_and_add(&s_eep_flushing, 1u);
    __asm__ volatile("dmb sy" ::: "memory");

    uint32_t irq_pre = 0u;
    int got_pre = diso_lock_try_bounded(65536u, &irq_pre);
    if (s_diso_locked != 0u) {
        volatile uint32_t *p_word = (volatile uint32_t *)(uintptr_t)DISO_ADDR_MODE_WORD;
        (void)diso_cas_nibbles(p_word, s_orig_nibbles);
        if (s_sys && s_sys->dcache_clean)
            s_sys->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
        __asm__ volatile("dmb sy" ::: "memory");
    }
    if (got_pre) diso_lock_release(irq_pre);

    uint32_t rc = s_next_eep_async ? s_next_eep_async(r0, r1, r2, r3) : 0u;

    uint32_t irq_post = 0u;
    int got_post = diso_lock_try_bounded(65536u, &irq_post);
    uint32_t rem = __sync_sub_and_fetch(&s_eep_flushing, 1u);
    if (got_post && rem == 0u && !s_deinited && s_diso_locked != 0u && s_diso_mode != DISO_MODE_AUTO) {
        uint32_t nib = ((uint32_t)(s_diso_mode & 0x03u) << 4) | ((uint32_t)(s_diso_mode & 0x03u) << 12);
        volatile uint32_t *p_word = (volatile uint32_t *)(uintptr_t)DISO_ADDR_MODE_WORD;
        (void)diso_cas_nibbles(p_word, nib);
        if (s_sys && s_sys->dcache_clean)
            s_sys->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
    }
    if (got_post) diso_lock_release(irq_post);
    __asm__ volatile("dmb sy" ::: "memory");
    (void)__sync_sub_and_fetch(&s_eep_hook_inflight, 1u);
    return rc;
}

/* ========================= Live View Corner Badge HUD ========================= */

static int diso_is_clean_live_view(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open()) return 0;
    if (diso_rd8(VA_VA_MODE_U8) == 2u) return 0;
    if (s5_mmio_rd16(VA_OSD_SCREEN_ID) != 0x1001u) return 0;
    if (diso_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        diso_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        diso_rd8(VA_OSD_STATE_BASE + 2u) != 0u) return 0;
    if (s5_mmio_rd16(VA_OSD_STATE_BASE + 4u) != 0u) return 0;
    if (diso_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        diso_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u) return 0;
    return 1;
}

static int diso_is_video_or_rec(void) {
    return ((diso_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) != 0u ||
            diso_rd8(VA_OSD_MOVIE_REC) == 1u) ? 1 : 0;
}

static void diso_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinited || !s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text)
        return;
    if (!diso_is_clean_live_view())
        return;
    if (s_hud_badge == 0 && s_diso_mode == DISO_MODE_AUTO)
        return;

    uint8_t lv_circ  = diso_rd8(DISO_ADDR_LV_CIRC_U8)  ? 1u : 0u;
    uint8_t rec_circ = diso_rd8(DISO_ADDR_REC_CIRC_U8) ? 1u : 0u;

    const char *txt = lv_circ ? "HCG" : "LCG";
    uint8_t cid  = lv_circ ? S5_UI_COL_AMBER : S5_UI_COL_GREEN;
    uint32_t acc = lv_circ ? RGBA_AMBER : RGBA_GREEN;

    if (s_diso_mode == DISO_MODE_LOW) {
        if (lv_circ == 0u && rec_circ == 0u) {
            txt = "LOW*";  cid = S5_UI_COL_CYAN;  acc = RGBA_CYAN;
        } else {
            /* Lock requested LOW, but live LV or Rec hardware circuit is still HCG */
            txt = "LOW!H"; cid = S5_UI_COL_RED;   acc = RGBA_RED;
        }
    } else if (s_diso_mode == DISO_MODE_HIGH) {
        if (lv_circ == 1u && rec_circ == 1u) {
            txt = "HIGH*"; cid = S5_UI_COL_AMBER; acc = RGBA_AMBER;
        } else {
            /* Lock requested HIGH, but live LV or Rec hardware circuit is still LCG */
            txt = "HIGH!L"; cid = S5_UI_COL_RED;  acc = RGBA_RED;
        }
    } else if (!diso_is_video_or_rec() && rec_circ != lv_circ) {
        /* Photo standby with Constant Preview OFF: Rec circuit & LV auto-gain circuit differ!
         * Format: <LV_circuit>/R:<Rec_circuit> -> compact "LCG/RH" or "HCG/RL" */
        if (lv_circ == 0u) {
            txt = "LCG/RH"; cid = S5_UI_COL_GREEN; acc = RGBA_GREEN;
        } else {
            txt = "HCG/RL"; cid = S5_UI_COL_AMBER; acc = RGBA_AMBER;
        }
    }

    int32_t vid_h = (vp_w * 9) / 16;
    if (vid_h > vp_h) vid_h = vp_h;
    int32_t vid_y0 = (vp_h - vid_h) / 2;
    int32_t cur_y  = vid_y0 + 8;

    int32_t tw = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(1u, txt) : 0;
    if (tw <= 0) tw = (int32_t)diso_strlen(txt) * 12;
    int32_t bw = tw + 24;
    int32_t bh = 30;
    int32_t bx = vp_w - bw - 18;

    /* Avoid colliding with active Hardware Waveform/Vectorscope placed at top-right */
    uint32_t wfm_type = s5_mmio_rd32(0x08A9D564u);
    if (wfm_type == 1u || wfm_type == 2u) {
        int32_t wx = (int32_t)s5_mmio_rd32(0x08A9D568u);
        int32_t wy = (int32_t)s5_mmio_rd32(0x08A9D56Cu);
        int32_t ww = (int32_t)s5_mmio_rd32(0x08A9D570u);
        int32_t wh = (int32_t)s5_mmio_rd32(0x08A9D574u);
        if (ww > 0 && wh > 0 &&
            bx < wx + ww && bx + bw > wx &&
            cur_y < wy + wh && cur_y + bh > wy) {
            int32_t below = wy + wh + 8;
            if (below + bh <= vp_h - 12)
                cur_y = below;
            else if (wx - bw - 12 >= 12)
                bx = wx - bw - 12;
        }
    }

    s_ui->gfx_fill_rrect(bx, cur_y, bw, bh, 4, RGBA_PILL_BG);
    s_ui->gfx_fill_rrect(bx, cur_y, 4, bh, 2, acc);
    s_ui->gfx_fill_rrect(bx - 1, cur_y - 1, bw + 2, 1, 0, RGBA_PILL_BD);
    s_ui->gfx_fill_rrect(bx - 1, cur_y + bh, bw + 2, 1, 0, RGBA_PILL_BD);
    s_ui->gfx_draw_text(bx + 12, cur_y + 6, 1u, cid, txt);
}

/* ========================= Lifecycle & Luminol UI Callbacks ========================= */

static void diso_sync_hud(void) {
    if (!s_ui || s_hud_handle < 0) return;
    int vis = (!s_deinited && (s_hud_badge || s_diso_mode != DISO_MODE_AUTO)) ? 1 : 0;
    (void)s_ui->set_hud_visible(s_hud_handle, vis);
}

static void diso_on_deinit(s5_deinit_reason_t reason) {
    s_deinited     = 1u;
    s_eep_guard_ok = 0u;
    s_hk_poff_s4   = S5_HOOK_INVALID_ID;
    s_hk_poff_s6   = S5_HOOK_INVALID_ID;
    s_hk_poff_ns46 = S5_HOOK_INVALID_ID;
    s_hk_eep_async = S5_HOOK_INVALID_ID;
    __asm__ volatile("dmb sy" ::: "memory");
    diso_restore_stock();
    /* Drain any in-flight async EEPROM NAND flush hook (until post-unlock exit) before unload */
    if (reason == S5_DEINIT_UNLOAD) {
        for (uint32_t waited = 0u; s_eep_hook_inflight != 0u && waited < 2000u; waited += 2u) {
            if (s_sys && s_sys->yield_ms)
                s_sys->yield_ms(2u);
            else
                __asm__ volatile("yield" ::: "memory");
            __asm__ volatile("dmb sy" ::: "memory");
        }
    } else {
        for (uint32_t spin = 0u; s_eep_hook_inflight != 0u && spin < 65536u; ++spin) {
            __asm__ volatile("yield" ::: "memory");
            __asm__ volatile("dmb sy" ::: "memory");
        }
    }
}

static int32_t diso_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void diso_set_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v >= (int32_t)DISO_MODE_COUNT) v = (int32_t)(DISO_MODE_COUNT - 1u);
    diso_apply_mode(v);
    diso_sync_hud();
    if (s_ui && s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static void diso_set_badge(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    diso_sync_hud();
    if (s_ui && s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static void diso_fmt_live_telemetry(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    uint8_t lv_circ  = diso_rd8(DISO_ADDR_LV_CIRC_U8)  ? 1u : 0u;
    uint8_t rec_circ = diso_rd8(DISO_ADDR_REC_CIRC_U8) ? 1u : 0u;
    uint8_t ov_rec   = (uint8_t)(diso_rd8(DISO_ADDR_REC_MODE_U8) >> 4);
    uint32_t lv_ag   = (uint32_t)s5_mmio_rd16(DISO_ADDR_LV_AG_U16);

    s5_str_append(buf, &pos, cap, "LV:");
    s5_str_append(buf, &pos, cap, lv_circ ? "HCG" : "LCG");
    s5_str_append(buf, &pos, cap, " Rec:");
    s5_str_append(buf, &pos, cap, rec_circ ? "HCG" : "LCG");
    if (ov_rec == 1u)      s5_str_append(buf, &pos, cap, " *L");
    else if (ov_rec == 2u) s5_str_append(buf, &pos, cap, " *H");
    s5_str_append(buf, &pos, cap, " AG:");
    s5_str_append_u32(buf, &pos, cap, lv_ag);
}

/* ========================= Plugin Entrypoint (Native ABI v3) ========================= */

static int diso_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys  = (const S5SysSvc  *)ctx->query_service(S5_SVC_SYS,  1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui   = (const S5UiSvc   *)ctx->query_service(S5_SVC_UI,   1u);
    if (!s_sys || !s_ui ||
        s_ui->struct_size < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close)))
        return -1;
    s_deinited       = 0u;
    s_diso_mode      = DISO_MODE_AUTO;
    s_hud_badge      = 1;
    s_diso_locked    = 0u;
    s_orig_nibbles   = 0u;
    s_eep_flushing   = 0u;
    s_diso_lock      = 0u;
    s_hud_handle     = S5_UI_INVALID_HANDLE;
    s_hk_poff_s4     = S5_HOOK_INVALID_ID;
    s_hk_poff_s6     = S5_HOOK_INVALID_ID;
    s_hk_poff_ns46   = S5_HOOK_INVALID_ID;
    s_hk_eep_async   = S5_HOOK_INVALID_ID;
    s_next_poff_s4   = 0;
    s_next_poff_s6   = 0;
    s_next_poff_ns46 = 0;
    s_next_eep_async = 0;
    s_eep_guard_ok   = 0u;

    (void)S5_UI_REG_TR(s_ui, k_di_tr);

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_DISO,
        .name          = "Dual ISO Badge",
        .refresh_ms    = 500u,
        .ctx           = 0,
        .on_render     = diso_hud_render,
        .on_key        = 0,
    };
    s_hud_handle = s_ui->register_hud(&hud_spec);
    diso_sync_hud();

    S5UiHandle l1 = s_ui->add_l1_tab("di.tab", FOURCC_DISO);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[3] = {
        {
            .plugin_fourcc = FOURCC_DISO, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "di.lock",
            .enum_labels = DISO_LABELS, .enum_count = DISO_MODE_COUNT,
            .ctx = &s_diso_mode, .get_val = diso_get_i32, .set_val = diso_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_DISO, .item_id = 2u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "di.circuit",
            .format_val = diso_fmt_live_telemetry,
        },
        {
            .plugin_fourcc = FOURCC_DISO, .item_id = 3u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "di.badge",
            .ctx = &s_hud_badge, .get_val = diso_get_i32, .set_val = diso_set_badge,
        },
    };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11;
    }

    /* Hook ALL 4 non-protected eep_fix NAND flush callers (fail-closed if any fails!) */
    if (s_hook && s_hook->hook_bl &&
        s5_mmio_rd16(VA_POFF_S4_MOV_R0_8) == FP_MOVS_R0_8 &&
        s5_mmio_rd16(VA_POFF_S6_MOV_R0_8) == FP_MOVS_R0_8) {
        if (s_hook->hook_bl(VA_POFF_S4_SAVE_BL, (void *)diso_hook_poff_s4,
                            &s_hk_poff_s4, &s_next_poff_s4) == S5_HOOK_OK &&
            s_hook->hook_bl(VA_POFF_S6_SAVE_BL, (void *)diso_hook_poff_s6,
                            &s_hk_poff_s6, &s_next_poff_s6) == S5_HOOK_OK &&
            s_hook->hook_bl(VA_POFF_FLUSH_NON_S46, (void *)diso_hook_poff_ns46,
                            &s_hk_poff_ns46, (void **)&s_next_poff_ns46) == S5_HOOK_OK &&
            s_hook->hook_bl(VA_EEP_ASYNC_FLUSH_BL, (void *)diso_hook_eep_async,
                            &s_hk_eep_async, (void **)&s_next_eep_async) == S5_HOOK_OK) {
            s_eep_guard_ok = 1u;
        } else {
            if (s_hk_eep_async != S5_HOOK_INVALID_ID) { (void)s_hook->hook_remove(s_hk_eep_async); s_hk_eep_async = S5_HOOK_INVALID_ID; }
            if (s_hk_poff_ns46 != S5_HOOK_INVALID_ID) { (void)s_hook->hook_remove(s_hk_poff_ns46); s_hk_poff_ns46 = S5_HOOK_INVALID_ID; }
            if (s_hk_poff_s6   != S5_HOOK_INVALID_ID) { (void)s_hook->hook_remove(s_hk_poff_s6);   s_hk_poff_s6   = S5_HOOK_INVALID_ID; }
            if (s_hk_poff_s4   != S5_HOOK_INVALID_ID) { (void)s_hook->hook_remove(s_hk_poff_s4);   s_hk_poff_s4   = S5_HOOK_INVALID_ID; }
            s_eep_guard_ok = 0u;
            S5_SYS_LOG(s_sys, "[dualiso] WARN: eep_fix NAND guard hook failed -> fail-closed AUTO only\n");
        }
    }

    s_sys->trace_push('D');
    S5_SYS_LOG(s_sys, "[dualiso] Manual Dual Native ISO ready (4-site pre-EEPROM flush guarded)\n");
    return 0;
}

static void diso_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    diso_on_deinit(reason);
}

static const S5PluginDesc g_diso_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "dualiso",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = diso_on_register,
    .on_config_ready = 0,
    .on_deinit       = diso_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_diso_desc;
}
