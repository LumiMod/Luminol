#ifndef S5_SSH_HWWP_H
#define S5_SSH_HWWP_H

/* ============================================================================
 * LumiMod DC-S5 (MC801 V2.90) 3-Core SMP CP14 Hardware Data Watchpoint Engine
 *
 * Uses per-core 32B-aligned RWX ARM32 shadow VBAR tables inside netssh.s5p
 * (ZERO writes to redline 0x00000000..0x00021000!). Non-debug Data Aborts
 * (DFSR FS[4:0] != 0b00010) forward transparently to stock 0x00000010.
 *
 * On watchpoint hit (Monitor-Mode Synchronous Watchpoint, MOE=0b1010):
 *   1. Masks IRQ/FIQ and immediately clears DBGWCR0/DBGWCR1 (One-Shot!).
 *   2. Captures fault_pc (LR-8), DFAR, DFSR, SPSR, DBGDSCRint, cpu_id,
 *      tick_ms, old_val (*(u32*)(dfar & ~3)), r0..r3, r12.
 *   3. Mode-hops (with I=1,F=1) to capture writer_sp & writer_lr + 88-word
 *      (352 B) stack snapshot safely within validated DRAM bounds.
 *   4. Returns via SUBS PC, LR, #8 so the faulting STR/LDR commits cleanly
 *      with zero hang, zero watchdog trip, and zero reboot.
 *
 * Commands (exposed via S5Wire v2.0 & tools/s5_ssh_dev.py trace wp*):
 *   hwwp_add <0xADDR> [size=1|2|4] [mode=w|r|rw]
 *   hwwp_status
 *   hwwp_read [--clear] [--rearm]
 *   hwwp_del
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_smp_pool.h"

#define HWWP_MAX_CORES        3u
#define HWWP_SLOT_WORDS       256u  /* 1,024 B per core */
#define HWWP_CODE_WORDS       136u  /* 0x000..0x21F (assembled via arm-none-eabi-as) */
#define HWWP_TICK_VA_WORD     (0x23Cu / 4u)
#define HWWP_HDR_WORD         (0x240u / 4u)
#define HWWP_SNAP_WORD        (0x2A0u / 4u)
#define HWWP_SNAP_MAX_WORDS   88u   /* 352 B stack snapshot */
#define HWWP_STACK_BYTES      4096u /* 2 x 2048 B sibling worker stacks on s5_heap */
#define HWWP_RTOS_TICK_VA     0x08AB6394u

typedef struct {
    volatile uint32_t captured;   /* +0x00: published last after dmb sy */
    volatile uint32_t hits;       /* +0x04 */
    volatile uint32_t fault_pc;   /* +0x08: LR - 8 */
    volatile uint32_t dfar;       /* +0x0C */
    volatile uint32_t dfsr;       /* +0x10 */
    volatile uint32_t spsr;       /* +0x14 */
    volatile uint32_t dscr_int;   /* +0x18 */
    volatile uint32_t cpu_id;     /* +0x1C */
    volatile uint32_t tick_ms;    /* +0x20 */
    volatile uint32_t old_val;    /* +0x24 */
    volatile uint32_t writer_sp;  /* +0x28 */
    volatile uint32_t writer_lr;  /* +0x2C */
    volatile uint32_t r0;         /* +0x30 */
    volatile uint32_t r1;         /* +0x34 */
    volatile uint32_t r2;         /* +0x38 */
    volatile uint32_t r3;         /* +0x3C */
    volatile uint32_t r12;        /* +0x40 */
    volatile uint32_t sp_words;   /* +0x44 */
    volatile uint32_t reserved[6];
} HwwpCaptureHdr;

_Static_assert(sizeof(HwwpCaptureHdr) == 96u, "HwwpCaptureHdr layout must match ARM32 DABT handler");

typedef struct {
    uint8_t  saved;
    uint8_t  armed;
    uint8_t  err;
    uint8_t  pad;
    uint32_t orig_vbar;
    uint32_t orig_dscr;
    uint32_t orig_wvr0;
    uint32_t orig_wcr0;
    uint32_t orig_wvr1;
    uint32_t orig_wcr1;
    uint32_t sctlr;
    uint32_t dbdidr;
    uint32_t oslsr;
} HwwpCoreSaved;

typedef struct {
    uint8_t       active;
    uint8_t       size;       /* 1, 2, or 4 */
    uint8_t       mode;       /* 1=r, 2=w, 3=rw */
    uint8_t       pad;
    uint32_t      addr;
    uint32_t      wvr0;
    uint32_t      wcr0;
    uint32_t      wvr1;
    uint32_t      wcr1;
    uint32_t      armed_mask; /* Bit k = core k successfully armed */
    uint32_t      self_lo;    /* netssh.s5p arena base (low-VA normalized) */
    uint32_t      self_hi;    /* netssh.s5p arena end (low-VA normalized) */
    uint32_t      template_ready;
    uint8_t      *smp_stacks; /* 4 KiB lazily allocated on s5_heap */
    HwwpCoreSaved saved[HWWP_MAX_CORES];
} HwwpCtl;

/* Assembled with: arm-none-eabi-as -mcpu=cortex-a7 hwwp_vec.S
 * Vectors @ +0x000, stock targets @ +0x020, DABT handler @ +0x040..+0x21B
 * (masks IRQ+FIQ FIRST at 0x040, uses `ldm r5, {r0-r6}`, restores SPSR.F on forward),
 * save_r0..r6 @ +0x220..+0x238, tick_va @ +0x23C, HwwpCaptureHdr @ +0x240..+0x29F,
 * stack_snap[88] @ +0x2A0..+0x3FF. */
static const uint32_t k_hwwp_vec_code[HWWP_CODE_WORDS] = {
    /* 0x000 */ 0xE59FF018u, 0xE59FF018u, 0xE59FF018u, 0xE59FF018u,
    /* 0x010 */ 0xEA00000Au, 0xE59FF018u, 0xE59FF018u, 0xE59FF018u,
    /* 0x020 */ 0x00000000u, 0x00000004u, 0x00000008u, 0x0000000Cu,
    /* 0x030 */ 0x00000010u, 0x00000014u, 0x00000018u, 0x0000001Cu,
    /* 0x040 */ 0xF10C00C0u, 0xE58F01D4u, 0xE58F11D4u, 0xEE150F10u,
    /* 0x050 */ 0xE200100Fu, 0xE3100B01u, 0x13811010u, 0xE3510002u,
    /* 0x060 */ 0x1A000062u, 0xE58F21BCu, 0xE58F31BCu, 0xE58F41BCu,
    /* 0x070 */ 0xE58F51BCu, 0xE58F61BCu, 0xE3A01000u, 0xEE001EF0u,
    /* 0x080 */ 0xEE001EF1u, 0xF57FF06Fu, 0xE28F5E19u, 0xE2856020u,
    /* 0x090 */ 0xE5860010u, 0xEE161F10u, 0xE586100Cu, 0xE24E2008u,
    /* 0x0A0 */ 0xE5862008u, 0xE14F2000u, 0xE5862014u, 0xEE103E11u,
    /* 0x0B0 */ 0xE5863018u, 0xEE103FB0u, 0xE2033003u, 0xE586301Cu,
    /* 0x0C0 */ 0xE595301Cu, 0xE3530000u, 0x15933000u, 0xE5863020u,
    /* 0x0D0 */ 0xE3C11003u, 0xE5911000u, 0xE5861024u, 0xE5950000u,
    /* 0x0E0 */ 0xE5860030u, 0xE5950004u, 0xE5860034u, 0xE5950008u,
    /* 0x0F0 */ 0xE5860038u, 0xE595000Cu, 0xE586003Cu, 0xE586C040u,
    /* 0x100 */ 0xE202001Fu, 0xE3A03000u, 0xE3A04000u, 0xE3500013u,
    /* 0x110 */ 0x0A000007u, 0xE3500012u, 0x0A00000Au, 0xE350001Fu,
    /* 0x120 */ 0x13500010u, 0x0A00000Cu, 0xE3500011u, 0x0A00000Fu,
    /* 0x130 */ 0xEA000012u, 0xF10E00D3u, 0xE1A0300Du, 0xE1A0400Eu,
    /* 0x140 */ 0xF10E00D7u, 0xEA00000Du, 0xF10E00D2u, 0xE1A0300Du,
    /* 0x150 */ 0xE1A0400Eu, 0xF10E00D7u, 0xEA000008u, 0xF10E00DFu,
    /* 0x160 */ 0xE1A0300Du, 0xE1A0400Eu, 0xF10E00D7u, 0xEA000003u,
    /* 0x170 */ 0xF10E00D1u, 0xE1A0300Du, 0xE1A0400Eu, 0xF10E00D7u,
    /* 0x180 */ 0xE5863028u, 0xE586402Cu, 0xE3A00000u, 0xE3130003u,
    /* 0x190 */ 0x1A00000Du, 0xE3C31102u, 0xE59F206Cu, 0xE1510002u,
    /* 0x1A0 */ 0x3A000009u, 0xE59F2064u, 0xE1510002u, 0x8A000006u,
    /* 0x1B0 */ 0xE2861060u, 0xE3A02058u, 0xE4934004u, 0xE4814004u,
    /* 0x1C0 */ 0xE2522001u, 0x1AFFFFFBu, 0xE3A00058u, 0xE5860044u,
    /* 0x1D0 */ 0xE5960004u, 0xE2800001u, 0xE5860004u, 0xF57FF05Fu,
    /* 0x1E0 */ 0xE3A00001u, 0xE5860000u, 0xE895007Fu, 0xE25EF008u,
    /* 0x1F0 */ 0xE14F0000u, 0xE3100040u, 0xE59F1024u, 0xE59F001Cu,
    /* 0x200 */ 0x1A000000u, 0xF1080040u, 0xE51FF1E0u, 0x06280000u,
    /* 0x210 */ 0x0FFFFE00u, 0x00000000u, 0x00000000u, 0x00000000u,
};

/* 3 KiB per-core shadow vector tables + scratch + telemetry + stack snapshot */
static uint32_t          s_hwwp_cores[HWWP_MAX_CORES][HWWP_SLOT_WORDS] __attribute__((aligned(32)));
static HwwpCtl           s_hwwp_ctl;
static S5SmpPool         s_hwwp_pool;
static volatile uint32_t s_hwwp_lock = 0u; /* Lock order: s_ctrl_lock -> s_srv_lock -> s_hwwp_lock */

static void hwwp_lock(const S5CoreApi *api) {
    uint32_t spins = 0u;
    while (__sync_lock_test_and_set(&s_hwwp_lock, 1u) != 0u) {
        if (++spins >= 256u && api && api->yield_ms) {
            api->yield_ms(1u);
            spins = 0u;
        }
    }
}

static void hwwp_unlock(void) {
    __sync_lock_release(&s_hwwp_lock);
}

static inline HwwpCaptureHdr *hwwp_hdr(uint32_t core) {
    return (HwwpCaptureHdr *)(uintptr_t)&s_hwwp_cores[core][HWWP_HDR_WORD];
}

static inline uint32_t hwwp_norm_low(uint32_t va) {
    return (va >= 0x80000000u && va < 0xC0000000u) ? (va - 0x80000000u) : va;
}

static inline int hwwp_ranges_overlap(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) {
    return (a0 < b1 && b0 < a1) ? 1 : 0;
}

static void hwwp_find_self_bounds(const S5CoreApi *api) {
    s_hwwp_ctl.self_lo = 0u;
    s_hwwp_ctl.self_hi = 0u;
    if (!api || !api->plugin_get_ledger) return;
    const S5PluginLedger *lg = api->plugin_get_ledger();
    if (!lg) return;
    uint32_t my_pc = hwwp_norm_low((uint32_t)(uintptr_t)&s_hwwp_cores[0][0]);
    for (uint32_t i = 0u; i < S5_PLUGIN_MAX_COUNT; ++i) {
        const S5PluginRecord *rec = &lg->records[i];
        if (rec->load_base == 0u) continue;
        uint32_t lo = hwwp_norm_low(rec->load_base);
        if (rec->payload_size > 0xFFFFFFFFu - rec->bss_size) continue;
        uint32_t sz = rec->payload_size + rec->bss_size;
        if (sz == 0u || lo > 0xFFFFFFFFu - sz) continue;
        uint32_t hi = lo + sz;
        if (my_pc >= lo && my_pc < hi) {
            s_hwwp_ctl.self_lo = lo;
            s_hwwp_ctl.self_hi = hi;
            return;
        }
    }
}

static int hwwp_addr_allowed(const S5CoreApi *api, uint32_t addr, uint32_t size, const char **out_err) {
    if (size != 1u && size != 2u && size != 4u) {
        *out_err = "size must be 1, 2, or 4";
        return 0;
    }
    if ((addr & (size - 1u)) != 0u) {
        *out_err = "address must be aligned to size";
        return 0;
    }
    if (addr > 0xFFFFFFFFu - size) {
        *out_err = "address range wraps 32-bit boundary";
        return 0;
    }
    uint32_t end = addr + size;
    /* Bank-0 Low-VA (0x0628..0x3FFF), Bank-0 High-VA (0x8628..0xBFFF), Bank-1 (0xC000..0xFFFD).
     * By Design: allows read-only watchpoint monitoring across Bank-0 DRAM (incl. 20_osdover/redlines)
     * while strictly blocking low vectors (<0x00021000), MMIO, and netssh.s5p own RAM/BSS. */
    int in_low   = (addr >= 0x06280000u && end <= 0x40000000u);
    int in_high  = (addr >= 0x86280000u && end <= 0xC0000000u);
    int in_bank1 = (addr >= 0xC0000000u && end <= 0xFFFE0000u);
    if (!in_low && !in_high && !in_bank1) {
        *out_err = "address outside watchable DRAM (0x0628..0x3FFF / 0x8628..0xBFFF / 0xC000..0xFFFD)";
        return 0;
    }
    uint32_t lo     = hwwp_norm_low(addr);
    uint32_t lo_end = lo + size;

    /* Never touch low vectors / ThreadX SMP redline or MMIO */
    if (lo < 0x00021000u || (addr >= 0x70000000u && addr < 0x80000000u)) {
        *out_err = "address overlaps protected vectors/MMIO";
        return 0;
    }

    /* Never watch our own shadow vector tables or control state (recursive DABT hazard) */
    uint32_t vec_lo = hwwp_norm_low((uint32_t)(uintptr_t)&s_hwwp_cores[0][0]);
    uint32_t vec_hi = vec_lo + (uint32_t)sizeof(s_hwwp_cores);
    uint32_t ctl_lo = hwwp_norm_low((uint32_t)(uintptr_t)&s_hwwp_ctl);
    uint32_t ctl_hi = ctl_lo + (uint32_t)sizeof(s_hwwp_ctl);
    if (hwwp_ranges_overlap(lo, lo_end, vec_lo, vec_hi) ||
        hwwp_ranges_overlap(lo, lo_end, ctl_lo, ctl_hi)) {
        *out_err = "cannot watch hwwp shadow vectors or control block";
        return 0;
    }

    hwwp_find_self_bounds(api);
    if (s_hwwp_ctl.self_hi > s_hwwp_ctl.self_lo &&
        hwwp_ranges_overlap(lo, lo_end, s_hwwp_ctl.self_lo, s_hwwp_ctl.self_hi)) {
        *out_err = "cannot watch netssh.s5p own RAM/BSS (recursive DABT risk)";
        return 0;
    }
    return 1;
}

static void hwwp_prepare_templates(const S5CoreApi *api) {
    for (uint32_t c = 0u; c < HWWP_MAX_CORES; ++c) {
        for (uint32_t i = 0u; i < HWWP_CODE_WORDS; ++i)
            s_hwwp_cores[c][i] = k_hwwp_vec_code[i];
        for (uint32_t i = HWWP_CODE_WORDS; i < HWWP_SLOT_WORDS; ++i)
            s_hwwp_cores[c][i] = 0u;
#ifdef S5_HOST_TEST
        s_hwwp_cores[c][HWWP_TICK_VA_WORD] = 0u;
#else
        s_hwwp_cores[c][HWWP_TICK_VA_WORD] = HWWP_RTOS_TICK_VA;
#endif
    }
    s_hwwp_ctl.template_ready = 1u;
    if (api && api->dcache_clean)
        api->dcache_clean((uint32_t)(uintptr_t)&s_hwwp_cores[0][0], (uint32_t)sizeof(s_hwwp_cores));
    if (api && api->icache_sync_smp)
        api->icache_sync_smp((uint32_t)(uintptr_t)&s_hwwp_cores[0][0], (uint32_t)sizeof(s_hwwp_cores));
}

static void hwwp_clear_captures(void) {
    for (uint32_t c = 0u; c < HWWP_MAX_CORES; ++c) {
        HwwpCaptureHdr *h = hwwp_hdr(c);
        h->captured = 0u;
        h->hits     = 0u;
        h->sp_words = 0u;
    }
#ifndef S5_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
}

static void hwwp_arm_local_core(void *ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    (void)ctx; (void)u0; (void)u1; (void)worker_idx;
#ifdef S5_HOST_TEST
    s_hwwp_ctl.saved[0].saved = 1u;
    s_hwwp_ctl.saved[0].armed = 1u;
    s_hwwp_ctl.saved[0].err   = 0u;
    __sync_fetch_and_or(&s_hwwp_ctl.armed_mask, 1u);
#else
    uint32_t mpidr = 0u;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
    uint32_t core = mpidr & 3u;
    if (core >= HWWP_MAX_CORES) return;

    HwwpCoreSaved *sv = &s_hwwp_ctl.saved[core];
    uint32_t sctlr = 0u, dbdidr = 0u, oslsr = 0u, cpsr = 0u;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
    __asm__ volatile("mrc p14, 0, %0, c0, c0, 0" : "=r"(dbdidr));
    __asm__ volatile("mrc p14, 0, %0, c1, c1, 4" : "=r"(oslsr));
    sv->sctlr  = sctlr;
    sv->dbdidr = dbdidr;
    sv->oslsr  = oslsr;

    /* Require V=0 (VBAR active) and TE=0 (ARM32 exception entry) */
    if ((sctlr & ((1u << 13) | (1u << 30))) != 0u) {
        sv->err = 1u;
        return;
    }

    uint32_t wrp_cnt = ((dbdidr >> 28) & 0xFu) + 1u;
    if (s_hwwp_ctl.wcr1 != 0u && wrp_cnt < 2u) {
        sv->err = 2u;
        return;
    }

    uint32_t vec_va = (uint32_t)(uintptr_t)&s_hwwp_cores[core][0];
    if ((vec_va & 31u) != 0u) {
        sv->err = 3u;
        return;
    }

    __asm__ volatile("mrs %0, cpsr\n\tcpsid if" : "=r"(cpsr) :: "memory");
    if (oslsr & 2u) {
        uint32_t zero = 0u;
        __asm__ volatile("mcr p14, 0, %0, c1, c0, 4\n\tisb" :: "r"(zero) : "memory");
    }
    if (!sv->saved) {
        __asm__ volatile("mrc p15, 0, %0, c12, c0, 0" : "=r"(sv->orig_vbar));
        __asm__ volatile("mrc p14, 0, %0, c0, c2, 2"  : "=r"(sv->orig_dscr));
        __asm__ volatile("mrc p14, 0, %0, c0, c0, 6"  : "=r"(sv->orig_wvr0));
        __asm__ volatile("mrc p14, 0, %0, c0, c0, 7"  : "=r"(sv->orig_wcr0));
        __asm__ volatile("mrc p14, 0, %0, c0, c1, 6"  : "=r"(sv->orig_wvr1));
        __asm__ volatile("mrc p14, 0, %0, c0, c1, 7"  : "=r"(sv->orig_wcr1));
        sv->saved = 1u;
    }

    uint32_t zero = 0u;
    uint32_t want_dscr = sv->orig_dscr | (1u << 15); /* MDBGen = 1 */
    __asm__ volatile("mcr p14, 0, %0, c0, c0, 7\n\tmcr p14, 0, %0, c0, c1, 7\n\tisb" :: "r"(zero) : "memory");
    __asm__ volatile("mcr p15, 0, %0, c12, c0, 0\n\tisb" :: "r"(vec_va) : "memory");
    __asm__ volatile("mcr p14, 0, %0, c0, c2, 2\n\tisb" :: "r"(want_dscr) : "memory");
    __asm__ volatile("mcr p14, 0, %0, c0, c0, 6" :: "r"(s_hwwp_ctl.wvr0) : "memory");
    __asm__ volatile("mcr p14, 0, %0, c0, c1, 6" :: "r"(s_hwwp_ctl.wvr1) : "memory");
    __asm__ volatile("mcr p14, 0, %0, c0, c0, 7" :: "r"(s_hwwp_ctl.wcr0) : "memory");
    __asm__ volatile("mcr p14, 0, %0, c0, c1, 7\n\tisb" :: "r"(s_hwwp_ctl.wcr1) : "memory");
    __asm__ volatile("msr cpsr_c, %0\n\tisb" :: "r"(cpsr) : "memory");

    sv->armed = 1u;
    sv->err   = 0u;
    __sync_fetch_and_or(&s_hwwp_ctl.armed_mask, (1u << core));
#endif
}

static void hwwp_disarm_local_core(void *ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    (void)ctx; (void)u0; (void)u1; (void)worker_idx;
#ifdef S5_HOST_TEST
    s_hwwp_ctl.saved[0].armed = 0u;
    __sync_fetch_and_and(&s_hwwp_ctl.armed_mask, ~1u);
#else
    uint32_t mpidr = 0u;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
    uint32_t core = mpidr & 3u;
    if (core >= HWWP_MAX_CORES) return;

    HwwpCoreSaved *sv = &s_hwwp_ctl.saved[core];
    uint32_t cpsr = 0u, zero = 0u;
    __asm__ volatile("mrs %0, cpsr\n\tcpsid if" : "=r"(cpsr) :: "memory");
    __asm__ volatile("mcr p14, 0, %0, c0, c0, 7\n\tmcr p14, 0, %0, c0, c1, 7\n\tisb" :: "r"(zero) : "memory");
    if (sv->saved) {
        __asm__ volatile("mcr p14, 0, %0, c0, c0, 6" :: "r"(sv->orig_wvr0) : "memory");
        __asm__ volatile("mcr p14, 0, %0, c0, c1, 6" :: "r"(sv->orig_wvr1) : "memory");
        __asm__ volatile("mcr p14, 0, %0, c0, c2, 2\n\tisb" :: "r"(sv->orig_dscr) : "memory");
        __asm__ volatile("mcr p15, 0, %0, c12, c0, 0\n\tisb" :: "r"(sv->orig_vbar) : "memory");
    } else {
        __asm__ volatile("mcr p15, 0, %0, c12, c0, 0\n\tisb" :: "r"(zero) : "memory");
    }
    __asm__ volatile("msr cpsr_c, %0\n\tisb" :: "r"(cpsr) : "memory");

    sv->armed = 0u;
    __sync_fetch_and_and(&s_hwwp_ctl.armed_mask, ~(1u << core));
#endif
}

static int hwwp_disarm_all_locked(const S5CoreApi *api, int shutdown_pool) {
    int all_clear = 1;
    if (s_hwwp_ctl.active || s_hwwp_ctl.armed_mask != 0u) {
        uint32_t ran_mask = s5_smp_pool_run_per_core(&s_hwwp_pool, hwwp_disarm_local_core, 0);
        for (uint32_t c = 0u; c < HWWP_MAX_CORES; ++c) {
            if ((ran_mask & (1u << c)) != 0u)
                s_hwwp_ctl.saved[c].armed = 0u;
        }
        /* Only clear active/shutdown pool when EVERY armed core actually executed disarm! */
        if (__atomic_load_n(&s_hwwp_ctl.armed_mask, __ATOMIC_ACQUIRE) == 0u) {
            s_hwwp_ctl.active = 0u;
        } else {
            all_clear = 0;
        }
    }
    if (all_clear && shutdown_pool && s_hwwp_ctl.smp_stacks) {
        if (s5_smp_pool_shutdown(&s_hwwp_pool, api) == 0 && api && api->heap_free) {
            api->heap_free(s_hwwp_ctl.smp_stacks);
            s_hwwp_ctl.smp_stacks = 0;
        }
    }
    return all_clear;
}

static int s5_ssh_hwwp_disarm_all(const S5CoreApi *api, int shutdown_pool) {
    hwwp_lock(api);
    int ok = hwwp_disarm_all_locked(api, shutdown_pool);
    hwwp_unlock();
    return ok;
}

/* Pure-RAM dram_sleep teardown (By Design: never sleeps or dispatches SMP during dram_sleep;
 * relies on 20 ms 0x08AA1130 pre-disarm + keeping s_hwwp_cores vectors unzeroed in .bss). */
static void s5_ssh_hwwp_poweroff(void) {
    if (!s_hwwp_ctl.active && __atomic_load_n(&s_hwwp_ctl.armed_mask, __ATOMIC_ACQUIRE) == 0u)
        return;
    hwwp_disarm_local_core(0, 0u, 1u, 0u);
    if (__atomic_load_n(&s_hwwp_ctl.armed_mask, __ATOMIC_ACQUIRE) == 0u)
        s_hwwp_ctl.active = 0u;
}

static uint32_t hwwp_encode_wcr(uint32_t off, uint32_t size, uint32_t mode) {
    uint32_t bas = 0u;
    if (size == 4u)      bas = 0x0Fu;
    else if (size == 2u) bas = (off == 0u) ? 0x03u : 0x0Cu;
    else                 bas = (1u << (off & 3u));
    /* BAS[12:5] | LSC[4:3] | PAC[2:1]=0b11 (PL0+PL1) | E[0]=1 (S+NS: SSC=0, HMC=0) */
    return (bas << 5) | ((mode & 3u) << 3) | (3u << 1) | 1u;
}

static int hwwp_ensure_pool(const S5CoreApi *api) {
#ifdef S5_HOST_TEST
    (void)api;
    return 0;
#else
    if (!s_hwwp_ctl.smp_stacks) {
        if (!api || !api->heap_alloc) return -1;
        uint8_t *stk = (uint8_t *)api->heap_alloc(HWWP_STACK_BYTES, 8u);
        if (!stk) return -1;
        s_hwwp_ctl.smp_stacks = stk;
        s5_smp_pool_init(&s_hwwp_pool, stk, HWWP_STACK_BYTES / 2u, S5_SMP_BG_WORKER_PRI);
    }
    return 0;
#endif
}

static void hwwp_rearm_if_configured_locked(const S5CoreApi *api) {
    if (!s_hwwp_ctl.template_ready || s_hwwp_ctl.wcr0 == 0u) return;
    if (hwwp_ensure_pool(api) != 0) return;
    if (s_hwwp_ctl.armed_mask != 0u && !hwwp_disarm_all_locked(api, 0))
        return;
    s_hwwp_ctl.armed_mask = 0u;
    s_hwwp_ctl.active     = 1u;
    (void)s5_smp_pool_run_per_core(&s_hwwp_pool, hwwp_arm_local_core, 0);
    if (__atomic_load_n(&s_hwwp_ctl.armed_mask, __ATOMIC_ACQUIRE) == 0u)
        s_hwwp_ctl.active = 0u;
}

static uint8_t hwwp_unwind_snap(const HwwpCaptureHdr *h, const uint32_t *snap, uint32_t *out_bt) {
#ifdef S5_HOST_TEST
    (void)h; (void)snap; (void)out_bt;
    return 0u;
#else
    uint32_t n = h->sp_words;
    if (n > HWWP_SNAP_MAX_WORDS) n = HWWP_SNAP_MAX_WORDS;
    uint32_t lr = h->writer_lr;
    uint8_t depth = 0u;
    int skipped_lr = 0;
    for (uint32_t i = 0u; i < n && depth < SSH_TRACE_MAX_BT; ++i) {
        uint32_t w = snap[i];
        if (!skipped_lr && lr != 0u && w == lr) {
            skipped_lr = 1;
            continue;
        }
        if (ssh_is_thumb_callsite(w))
            out_bt[depth++] = (w & ~1u);
    }
    return depth;
#endif
}

__attribute__((noinline))
static void dbg_handle_hwwp_add(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char tok[32];
    const char *ap = arg;
    uint32_t addr = 0u, size = 4u, mode = 2u; /* default: 4B write */
    if (!cmd_next_tok(&ap, tok, sizeof(tok)) || !cmd_parse_u32(tok, &addr)) {
        ssh_send_chan_str(srv, "ERR usage: hwwp_add <0xADDR> [size=1|2|4] [mode=w|r|rw]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (cmd_next_tok(&ap, tok, sizeof(tok))) {
        if (!cmd_parse_u32(tok, &size)) {
            ssh_send_chan_str(srv, "ERR invalid size (use 1, 2, or 4)\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    if (cmd_next_tok(&ap, tok, sizeof(tok))) {
        if (cmd_streq(tok, "r"))       mode = 1u;
        else if (cmd_streq(tok, "w"))  mode = 2u;
        else if (cmd_streq(tok, "rw")) mode = 3u;
        else {
            ssh_send_chan_str(srv, "ERR invalid mode (use w, r, or rw)\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }

    const char *err = 0;
    if (!hwwp_addr_allowed(api, addr, size, &err)) {
        uint32_t p = 0u;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ERR hwwp blocked: ");
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), err ? err : "invalid");
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    hwwp_lock(api);
    if (hwwp_ensure_pool(api) != 0) {
        hwwp_unlock();
        ssh_send_chan_str(srv, "ERR hwwp heap_alloc failed for SMP stacks\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    /* Disarm any prior watchpoint before updating registers & templates */
    if (s_hwwp_ctl.active || s_hwwp_ctl.armed_mask != 0u) {
        if (!hwwp_disarm_all_locked(api, 0)) {
            uint32_t rem = s_hwwp_ctl.armed_mask;
            hwwp_unlock();
            uint32_t p = 0u;
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ERR hwwp prior disarm incomplete (armed=0x");
            sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), rem);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\n");
            ssh_send_chan_str(srv, s_cmd_out, 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }

    if (!s_hwwp_ctl.template_ready)
        hwwp_prepare_templates(api);
    hwwp_clear_captures();

    uint32_t off = addr & 3u;
    uint32_t wcr = hwwp_encode_wcr(off, size, mode);
    s_hwwp_ctl.addr = addr;
    s_hwwp_ctl.size = (uint8_t)size;
    s_hwwp_ctl.mode = (uint8_t)mode;
    if (addr < 0xC0000000u) {
        /* Dual Low-VA + High-VA Bank-0 alias coverage (0x0628..0x3FFF / 0x8628..0xBFFF) */
        uint32_t low_aligned = (addr & 0x7FFFFFFFu) & ~3u;
        s_hwwp_ctl.wvr0 = low_aligned;
        s_hwwp_ctl.wcr0 = wcr;
        s_hwwp_ctl.wvr1 = low_aligned | 0x80000000u;
        s_hwwp_ctl.wcr1 = wcr;
    } else {
        s_hwwp_ctl.wvr0 = addr & ~3u;
        s_hwwp_ctl.wcr0 = wcr;
        s_hwwp_ctl.wvr1 = 0u;
        s_hwwp_ctl.wcr1 = 0u;
    }

    s_hwwp_ctl.armed_mask = 0u;
    s_hwwp_ctl.active     = 1u;
    uint32_t ran_mask = s5_smp_pool_run_per_core(&s_hwwp_pool, hwwp_arm_local_core, 0);
    uint32_t armed_mask = s_hwwp_ctl.armed_mask;
    uint32_t wvr0 = s_hwwp_ctl.wvr0, wvr1 = s_hwwp_ctl.wvr1, wcr1 = s_hwwp_ctl.wcr1;
    uint32_t errs[3] = { s_hwwp_ctl.saved[0].err, s_hwwp_ctl.saved[1].err, s_hwwp_ctl.saved[2].err };
    if (armed_mask == 0u)
        s_hwwp_ctl.active = 0u;
    hwwp_unlock();

    uint32_t p = 0u;
    if (armed_mask == 0u) {
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ERR hwwp arm failed (mask=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ran_mask);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " err0=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), errs[0]);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\n");
        ssh_send_chan_str(srv, s_cmd_out, 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK hwwp armed addr=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " size=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), size);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " mode=");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), (mode == 1u) ? "r" : (mode == 2u) ? "w" : "rw");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " wcr=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), wcr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " cores=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), armed_mask);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " wvr0=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), wvr0);
    if (wcr1 != 0u) {
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " wvr1=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), wvr1);
    }
    if (armed_mask != ran_mask) {
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " partial(ran=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ran_mask);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ",err=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), errs[0]);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '/');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), errs[1]);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '/');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), errs[2]);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ')');
    }
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_hwwp_status(SshServer *srv, int from_shell) {
    uint32_t p = 0u;
    if (!s_hwwp_ctl.active) {
        uint32_t total_hits = 0u;
        for (uint32_t c = 0u; c < HWWP_MAX_CORES; ++c)
            total_hits += hwwp_hdr(c)->hits;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "hwwp: disarmed hits=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), total_hits);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "hwwp: armed addr=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), s_hwwp_ctl.addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " size=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), s_hwwp_ctl.size);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " mode=");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), (s_hwwp_ctl.mode == 1u) ? "r" : (s_hwwp_ctl.mode == 2u) ? "w" : "rw");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " cores=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), s_hwwp_ctl.armed_mask);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " wcr=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), s_hwwp_ctl.wcr0);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    for (uint32_t c = 0u; c < HWWP_MAX_CORES; ++c) {
        const HwwpCoreSaved *sv = &s_hwwp_ctl.saved[c];
        const HwwpCaptureHdr *h = hwwp_hdr(c);
        if (!sv->saved && !sv->err && !h->captured) continue;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "  cpu");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), c);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ": armed=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sv->armed);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " hit=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), h->captured);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " hits=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), h->hits);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " err=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sv->err);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    }
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_hwwp_read(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    int do_clear = 0, do_rearm = 0;
    char tok[16];
    const char *ap = arg;
    while (cmd_next_tok(&ap, tok, sizeof(tok))) {
        if (cmd_streq(tok, "--clear")) do_clear = 1;
        if (cmd_streq(tok, "--rearm")) { do_rearm = 1; do_clear = 1; }
    }

    int any = 0;
    for (uint32_t c = 0u; c < HWWP_MAX_CORES; ++c) {
        const HwwpCaptureHdr *h = hwwp_hdr(c);
        if (__atomic_load_n(&h->captured, __ATOMIC_ACQUIRE) == 0u) continue;
        any = 1;
        uint32_t dfar_aligned = h->dfar & ~3u;
        uint32_t cur_val = 0u;
        int has_cur = 0;
#ifndef S5_HOST_TEST
        if (cmd_mem_is_readable(dfar_aligned, 4u)) {
            cur_val = *(const volatile uint32_t *)(uintptr_t)dfar_aligned;
            has_cur = 1;
        }
#endif
        uint32_t p = 0u;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "#cpu");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), h->cpu_id);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " t=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), h->tick_ms);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ms hits=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), h->hits);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " pc=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->fault_pc);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " lr=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->writer_lr & ~1u);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " sp=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->writer_sp);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\n  dfar=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->dfar);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " dfsr=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->dfsr);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " spsr=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->spsr);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " dscr=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->dscr_int);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " val=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->old_val);
        if (has_cur) {
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "->0x");
            sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), cur_val);
        }
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\n  r0=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->r0);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " r1=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->r1);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " r2=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->r2);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " r3=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->r3);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " r12=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), h->r12);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');

        uint32_t bt[SSH_TRACE_MAX_BT];
        uint8_t depth = hwwp_unwind_snap(h, (const uint32_t *)(uintptr_t)&s_hwwp_cores[c][HWWP_SNAP_WORD], bt);
        if (depth > 0u) {
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "  bt[");
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), depth);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "]:");
            for (uint8_t bi = 0u; bi < depth; ++bi) {
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " 0x");
                sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), bt[bi]);
            }
            sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        }
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }

    if (!any)
        ssh_send_chan_str(srv, "(no hwwp hits captured yet)\n", 0);
    if (do_clear && any)
        hwwp_clear_captures();
    if (do_rearm && any) {
        hwwp_lock(api);
        hwwp_rearm_if_configured_locked(api);
        hwwp_unlock();
    }
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_hwwp_del(const S5CoreApi *api, SshServer *srv, int from_shell) {
    hwwp_lock(api);
    int ok = hwwp_disarm_all_locked(api, 0);
    if (ok) {
        s_hwwp_ctl.wcr0 = 0u;
        s_hwwp_ctl.wcr1 = 0u;
        s_hwwp_ctl.addr = 0u;
    }
    uint32_t rem = s_hwwp_ctl.armed_mask;
    hwwp_unlock();
    if (!ok) {
        uint32_t p = 0u;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ERR hwwp partial disarm (armed=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), rem);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "); retry hwwp_del\n");
        ssh_send_chan_str(srv, s_cmd_out, 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    ssh_send_chan_str(srv, "OK hwwp disarmed & VBAR restored on all cores\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

static int s5_ssh_exec_hwwp(const S5CoreApi *api, SshServer *srv,
                            const char *verb, const char *arg, int from_shell) {
    if (cmd_streq(verb, "hwwp_add"))    { dbg_handle_hwwp_add(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "hwwp_status")) { dbg_handle_hwwp_status(srv, from_shell); return 1; }
    if (cmd_streq(verb, "hwwp_read"))   { dbg_handle_hwwp_read(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "hwwp_del"))    { dbg_handle_hwwp_del(api, srv, from_shell); return 1; }
    return 0;
}

#endif /* S5_SSH_HWWP_H */
