#ifndef S5_PROF_H
#define S5_PROF_H

/* ============================================================================
 * lumix-s5-devkit Hardware Micro-Profiler & SMP Telemetry Toolkit (s5_prof.h)
 *
 * Reusable, header-only, zero-dependency bare-metal toolkit for Panasonic
 * Lumix DC-S5 (MC801 V2.9, 3-Core ARMv7-A Cortex-A7 MPCore):
 *   1. Verified 1ms monotonic RTOS wall-clock tick (0x08AB6394, via 0x0646F3B8)
 *   2. Cortex-A7 PMU 1:1 cycle counter (PMCCNTR) with wrap-free 64-bit laps
 *   3. Hardware MMU cacheability inspector (ATS1CPR -> PAR decoder + SCTLR/MPIDR)
 *   4. Multi-phase profiler session (up to 8 phases, pure 32-bit math: ZERO
 *      __aeabi_uldivmod / ZERO libc dependencies!)
 *   5. ARMv7-A LDREX/STREX SMP atomics for lock-free multi-core work-stealing
 *
 * Safe in BOTH real 3-core DC-S5 hardware (SVC PL1) and single-core QEMU.
 * ============================================================================ */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified Panasonic DC-S5 (MC801 V2.9) 03_program.bin hardware/RTOS symbols:
 *   0x068E8060 (Core-0 1ms timer tick ISR): increments *(uint32_t *)0x08AB6394
 *   0x0646F3B8 (RTOS get_sys_tick_ms):      returns    *(uint32_t *)0x08AB6394
 *   (Note: 0x08AB6398 is ThreadX _tx_thread_preempt_disable; real per-core IRQ
 *    nesting depth _tx_thread_system_state lives at *(uint32_t *)0x000209C0[0..2].)
 */
#define S5_PROF_ADDR_RTOS_TICK_MS   0x08AB6394u
#define S5_PROF_MAX_PHASES          8u
#define S5_PROF_MAX_CORES           3u

/* ============================================================================
 * 1. Hardware Timers, PMU Cycle Counter & MMU Cacheability Inspector
 * ============================================================================ */

static inline uint32_t s5_prof_tick_ms(void) {
    return *(const volatile uint32_t *)(uintptr_t)S5_PROF_ADDR_RTOS_TICK_MS;
}

static inline void s5_prof_pmu_enable(void) {
    uint32_t pmcr = 0u;
    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
    /* E=1 (enable), D=0 (1:1 cycle precision) without disturbing existing counters */
    pmcr = (pmcr & ~0x08u) | 0x01u;
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" :: "r"(pmcr));
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 1" :: "r"(0x80000000u));
    __asm__ volatile("isb");
}

static inline uint32_t s5_prof_cyc(void) {
    uint32_t c;
    __asm__ volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(c));
    return c;
}

static inline uint32_t s5_prof_core_id(void) {
    uint32_t v;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(v));
    return v & 3u;
}

static inline uint32_t s5_prof_sctlr(void) {
    uint32_t v;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(v));
    return v;
}

static inline uint32_t s5_prof_mmu_par(uint32_t va) {
    uint32_t par = 0u;
    __asm__ volatile(
        "mcr p15, 0, %1, c7, c8, 0\n\t"
        "isb\n\t"
        "mrc p15, 0, %0, c7, c4, 0"
        : "=r"(par) : "r"(va) : "memory");
    return par;
}

/* Decode ARMv7 short-descriptor PAR[7:0] into a compact human-readable cache tag */
static inline const char *s5_prof_par_cache_tag(uint32_t par) {
    if (par & 1u)
        return "FAULT";
    uint32_t inner = (par >> 4) & 7u;
    uint32_t sh    = (par >> 7) & 1u;
    if (inner == 5u) return sh ? "WB-WA,SH"   : "WB-WA";
    if (inner == 7u) return sh ? "WB-nWA,SH"  : "WB-nWA";
    if (inner == 6u) return sh ? "WT,SH"      : "WT";
    if (inner == 0u) return sh ? "NC,SH"      : "NC";
    if (inner == 1u) return "SO";
    if (inner == 3u) return "DEV";
    return "OTH";
}

/* ============================================================================
 * 2. ARMv7-A SMP Atomics (LDREX / STREX — Works on Real SMP & QEMU Cortex-A7)
 * ============================================================================ */

#ifndef S5_ATOMICS_DEFINED
#define S5_ATOMICS_DEFINED 1
static inline uint32_t s5_atomic_fetch_add_u32(volatile uint32_t *ptr, uint32_t val) {
    uint32_t old, tmp, st;
    __asm__ volatile(
        "dmb   ish\n\t"
        "1:\n\t"
        "ldrex %0, [%3]\n\t"
        "add   %1, %0, %4\n\t"
        "strex %2, %1, [%3]\n\t"
        "cmp   %2, #0\n\t"
        "bne   1b\n\t"
        "dmb   ish\n\t"
        : "=&r"(old), "=&r"(tmp), "=&r"(st)
        : "r"(ptr), "r"(val)
        : "cc", "memory");
    return old;
}

static inline void s5_atomic_or_u32(volatile uint32_t *ptr, uint32_t mask) {
    uint32_t tmp, st;
    __asm__ volatile(
        "dmb   ish\n\t"
        "1:\n\t"
        "ldrex %0, [%2]\n\t"
        "orr   %0, %0, %3\n\t"
        "strex %1, %0, [%2]\n\t"
        "cmp   %1, #0\n\t"
        "bne   1b\n\t"
        "dmb   ish\n\t"
        : "=&r"(tmp), "=&r"(st)
        : "r"(ptr), "r"(mask)
        : "cc", "memory");
}

static inline void s5_atomic_and_not_u32(volatile uint32_t *ptr, uint32_t mask) {
    uint32_t tmp, st;
    __asm__ volatile(
        "dmb   ish\n\t"
        "1:\n\t"
        "ldrex %0, [%2]\n\t"
        "bic   %0, %0, %3\n\t"
        "strex %1, %0, [%2]\n\t"
        "cmp   %1, #0\n\t"
        "bne   1b\n\t"
        "dmb   ish\n\t"
        : "=&r"(tmp), "=&r"(st)
        : "r"(ptr), "r"(mask)
        : "cc", "memory");
}
#endif /* S5_ATOMICS_DEFINED */

/* ============================================================================
 * 3. Zero-Dependency Buffer Formatters (for Log Output Without libc/snprintf)
 * ============================================================================ */

static inline void s5_prof_append_str(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    if (!dst || !pos || !s || cap == 0u) return;
    while (*s && *pos < cap - 1u)
        dst[(*pos)++] = *s++;
    if (*pos < cap) dst[*pos] = '\0';
}

static inline void s5_prof_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    if (!dst || !pos || cap == 0u) return;
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos < cap - 1u) dst[(*pos)++] = '0';
        if (*pos < cap) dst[*pos] = '\0';
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos < cap - 1u)
        dst[(*pos)++] = tmp[--n];
    if (*pos < cap) dst[*pos] = '\0';
}

static inline void s5_prof_append_i32(char *dst, uint32_t *pos, uint32_t cap, int32_t v) {
    if (!dst || !pos || cap == 0u) return;
    if (v < 0) {
        if (*pos < cap - 1u) dst[(*pos)++] = '-';
        if (*pos < cap) dst[*pos] = '\0';
        s5_prof_append_u32(dst, pos, cap, (uint32_t)(-(v + 1)) + 1u);
    } else {
        s5_prof_append_u32(dst, pos, cap, (uint32_t)v);
    }
}

static inline void s5_prof_append_hex32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    if (!dst || !pos || cap == 0u) return;
    static const char HEX[] = "0123456789ABCDEF";
    for (int sh = 28; sh >= 0; sh -= 4) {
        if (*pos < cap - 1u)
            dst[(*pos)++] = HEX[(v >> sh) & 0xFu];
    }
    if (*pos < cap) dst[*pos] = '\0';
}

/* ============================================================================
 * 4. Multi-Phase Hardware Profiler Session (Wrap-Free 64-bit, Pure 32-bit Div)
 * ============================================================================ */

typedef struct {
    /* Timing & multi-phase cycle buckets (64-bit wrap-free) */
    uint64_t    phase_cyc[S5_PROF_MAX_PHASES];
    uint64_t    total_cyc;
    const char *phase_names[S5_PROF_MAX_PHASES];
    uint8_t     num_phases;
    uint8_t     smp_used;
    uint8_t     flags;
    uint8_t     reserved;

    /* Wall-clock RTOS 1ms timestamps */
    uint32_t    start_ms;
    uint32_t    dt_ms;
    uint32_t    start_cyc;

    /* Workload metadata (e.g. width x height, main-core work units for c/unit) */
    uint32_t    dim_w;
    uint32_t    dim_h;
    uint32_t    unit_phase_idx; /* which phase to divide by main_units (e.g. pix) */
    uint32_t    main_units;     /* e.g. w * rows_done[0] */

    /* Hardware CPU & MMU snapshot */
    uint32_t    cpu_core;
    uint32_t    sctlr;
    uint32_t    par_a;          /* e.g. image buffer VA */
    uint32_t    par_b;          /* e.g. LUT / data table VA */

    /* SMP per-core distribution telemetry */
    uint32_t    core_work[S5_PROF_MAX_CORES]; /* 0=main, 1=worker0, 2=worker1 */
    uint32_t    w_core[2];                    /* actual MPIDR cores observed by workers */
} S5ProfSession;

typedef struct {
    uint32_t total_mcyc;    /* total Mcycles (10^6 cycles) */
    uint32_t cpu_mhz;       /* measured Cortex-A7 clock frequency in MHz (0 if dt_ms==0) */
    uint32_t cyc_per_unit;  /* phase[unit_phase_idx] cycles per work unit (e.g. c/px) */
    uint32_t phase_pct[S5_PROF_MAX_PHASES];
    uint32_t phase_mcyc[S5_PROF_MAX_PHASES];
    uint32_t active_cores;  /* 1..3 */
} S5ProfSummary;

/* Initialize & start a hardware profiling session (enables PMCCNTR on current core) */
static inline void s5_prof_begin(S5ProfSession *s,
                                 const char *const *phase_names,
                                 uint8_t num_phases,
                                 uint32_t dim_w, uint32_t dim_h,
                                 uint32_t probe_va_a, uint32_t probe_va_b) {
    s5_prof_pmu_enable();
    if (num_phases > S5_PROF_MAX_PHASES) num_phases = S5_PROF_MAX_PHASES;
    for (uint32_t i = 0u; i < S5_PROF_MAX_PHASES; ++i) {
        s->phase_cyc[i]   = 0u;
        s->phase_names[i] = (phase_names && i < num_phases) ? phase_names[i] : "";
    }
    s->total_cyc      = 0u;
    s->num_phases     = num_phases;
    s->smp_used       = 0u;
    s->flags          = 0u;
    s->reserved       = 0u;
    s->dim_w          = dim_w;
    s->dim_h          = dim_h;
    s->unit_phase_idx = 0u;
    s->main_units     = dim_w * dim_h;
    s->cpu_core       = s5_prof_core_id();
    s->sctlr          = s5_prof_sctlr();
    s->par_a          = probe_va_a ? s5_prof_mmu_par(probe_va_a) : 0u;
    s->par_b          = probe_va_b ? s5_prof_mmu_par(probe_va_b) : 0u;
    s->core_work[0]   = dim_h;
    s->core_work[1]   = 0u;
    s->core_work[2]   = 0u;
    s->w_core[0]      = 9u;
    s->w_core[1]      = 9u;
    s->dt_ms          = 0u;
    s->start_ms       = s5_prof_tick_ms();
    s->start_cyc      = s5_prof_cyc();
}

static inline void s5_prof_add_cyc(S5ProfSession *s, uint8_t phase_idx, uint32_t delta_cyc) {
    if (phase_idx < s->num_phases)
        s->phase_cyc[phase_idx] += (uint64_t)delta_cyc;
}

/* Finish session: captures wall-clock dt_ms and computes wrap-free total_cyc.
 * If phase buckets were populated, sums them (immune to >4.29G 32-bit wrap);
 * otherwise falls back to (pmu_cyc - start_cyc). */
static inline void s5_prof_end(S5ProfSession *s) {
    uint32_t end_cyc = s5_prof_cyc();
    s->dt_ms = s5_prof_tick_ms() - s->start_ms;
    uint64_t sum = 0u;
    for (uint32_t i = 0u; i < s->num_phases; ++i)
        sum += s->phase_cyc[i];
    s->total_cyc = (sum > 0u) ? sum : (uint64_t)(uint32_t)(end_cyc - s->start_cyc);
}

/* Bare-metal -nostdlib safe session copy (never synthesizes libc memcpy!) */
static inline void s5_prof_copy(S5ProfSession *dst, const S5ProfSession *src) {
    volatile uint32_t *d = (volatile uint32_t *)(void *)dst;
    const uint32_t *s    = (const uint32_t *)(const void *)src;
    uint32_t nwords      = (uint32_t)(sizeof(S5ProfSession) / sizeof(uint32_t));
    for (uint32_t i = 0u; i < nwords; ++i)
        d[i] = s[i];
}

/* Compute derived summary using strictly 32-bit unsigned division (ZERO libgcc helpers!) */
static inline void s5_prof_summarize(const S5ProfSession *s, S5ProfSummary *out) {
    uint64_t tot64 = s->total_cyc;
    uint32_t k_tot = (uint32_t)(tot64 >> 10); /* units of 1024 cycles (up to 4.4T cycles) */
    out->total_mcyc = k_tot / 977u;           /* 10^6 / 1024 = 976.5625 (<0.05% error) */

    if (s->dt_ms > 0u) {
        /* cpu_mhz = total_cyc / (dt_ms * 1000) = (k_tot * 1024) / (dt_ms * 1000)
         * Split quotient/remainder to avoid 32-bit overflow while keeping 1 MHz accuracy */
        uint32_t k_per_ms = k_tot / s->dt_ms;
        uint32_t rem_k    = k_tot - k_per_ms * s->dt_ms;
        uint32_t frac     = (rem_k <= 0x3FFFFFu) ? ((rem_k * 1024u) / s->dt_ms) : 0u;
        out->cpu_mhz = (k_per_ms * 1024u + frac + 500u) / 1000u;
    } else {
        out->cpu_mhz = 0u;
    }

    uint32_t uidx = (s->unit_phase_idx < s->num_phases) ? s->unit_phase_idx : 0u;
    uint64_t ucyc = (s->num_phases > 0u) ? s->phase_cyc[uidx] : tot64;
    if (s->main_units >= 1024u) {
        out->cyc_per_unit = (uint32_t)(ucyc >> 10) / (s->main_units >> 10);
    } else if (s->main_units > 0u) {
        out->cyc_per_unit = (uint32_t)ucyc / s->main_units;
    } else {
        out->cyc_per_unit = 0u;
    }

    /* Shift by 14 (16384 cyc/unit) so *100 never overflows even on 100-second frames */
    uint32_t u_tot = (uint32_t)(tot64 >> 14);
    for (uint32_t i = 0u; i < S5_PROF_MAX_PHASES; ++i) {
        if (i < s->num_phases) {
            out->phase_pct[i]  = u_tot ? (((uint32_t)(s->phase_cyc[i] >> 14) * 100u) / u_tot) : 0u;
            out->phase_mcyc[i] = (uint32_t)(s->phase_cyc[i] >> 10) / 977u;
        } else {
            out->phase_pct[i]  = 0u;
            out->phase_mcyc[i] = 0u;
        }
    }

    out->active_cores = 1u + (s->core_work[1] > 0u ? 1u : 0u) +
                             (s->core_work[2] > 0u ? 1u : 0u);
}

/* Format a complete human-readable hardware profiler block into any log buffer */
static inline void s5_prof_format_report(const S5ProfSession *s,
                                         const char *label_a,
                                         const char *label_b,
                                         char *buf, uint32_t *pos, uint32_t cap) {
    if (!s || s->dim_w == 0u)
        return;

    S5ProfSummary sum;
    s5_prof_summarize(s, &sum);

    s5_prof_append_str(buf, pos, cap, "cpu: core=");
    s5_prof_append_u32(buf, pos, cap, s->cpu_core);
    s5_prof_append_str(buf, pos, cap, " sctlr=");
    s5_prof_append_hex32(buf, pos, cap, s->sctlr);
    if (label_a) {
        s5_prof_append_str(buf, pos, cap, " ");
        s5_prof_append_str(buf, pos, cap, label_a);
        s5_prof_append_str(buf, pos, cap, "=");
        s5_prof_append_hex32(buf, pos, cap, s->par_a);
        s5_prof_append_str(buf, pos, cap, "(");
        s5_prof_append_str(buf, pos, cap, s5_prof_par_cache_tag(s->par_a));
        s5_prof_append_str(buf, pos, cap, ")");
    }
    if (label_b) {
        s5_prof_append_str(buf, pos, cap, " ");
        s5_prof_append_str(buf, pos, cap, label_b);
        s5_prof_append_str(buf, pos, cap, "=");
        s5_prof_append_hex32(buf, pos, cap, s->par_b);
        s5_prof_append_str(buf, pos, cap, "(");
        s5_prof_append_str(buf, pos, cap, s5_prof_par_cache_tag(s->par_b));
        s5_prof_append_str(buf, pos, cap, ")");
    }
    s5_prof_append_str(buf, pos, cap, " cf=");
    s5_prof_append_u32(buf, pos, cap, (uint32_t)s->flags);
    s5_prof_append_str(buf, pos, cap, "\r\n");

    s5_prof_append_str(buf, pos, cap, "prof: ");
    s5_prof_append_u32(buf, pos, cap, s->dim_w);
    s5_prof_append_str(buf, pos, cap, "x");
    s5_prof_append_u32(buf, pos, cap, s->dim_h);
    s5_prof_append_str(buf, pos, cap, " dt=");
    s5_prof_append_u32(buf, pos, cap, s->dt_ms);
    s5_prof_append_str(buf, pos, cap, "ms cyc=");
    s5_prof_append_u32(buf, pos, cap, sum.total_mcyc);
    s5_prof_append_str(buf, pos, cap, "M (");
    s5_prof_append_u32(buf, pos, cap, sum.cpu_mhz);
    s5_prof_append_str(buf, pos, cap, "MHz) c/px=");
    s5_prof_append_u32(buf, pos, cap, sum.cyc_per_unit);
    s5_prof_append_str(buf, pos, cap, " smp=");
    s5_prof_append_u32(buf, pos, cap, (uint32_t)s->smp_used);
    s5_prof_append_str(buf, pos, cap, "\r\n");

    if (s->num_phases > 0u) {
        s5_prof_append_str(buf, pos, cap, "  phase%:");
        for (uint32_t i = 0u; i < s->num_phases; ++i) {
            s5_prof_append_str(buf, pos, cap, " ");
            s5_prof_append_str(buf, pos, cap, s->phase_names[i]);
            s5_prof_append_str(buf, pos, cap, "=");
            s5_prof_append_u32(buf, pos, cap, sum.phase_pct[i]);
            s5_prof_append_str(buf, pos, cap, "%");
        }
        s5_prof_append_str(buf, pos, cap, " (M: ");
        for (uint32_t i = 0u; i < s->num_phases; ++i) {
            if (i > 0u) s5_prof_append_str(buf, pos, cap, "/");
            s5_prof_append_u32(buf, pos, cap, sum.phase_mcyc[i]);
        }
        s5_prof_append_str(buf, pos, cap, ")\r\n");
    }

    s5_prof_append_str(buf, pos, cap, "  rows(m/w0/w1): ");
    s5_prof_append_u32(buf, pos, cap, s->core_work[0]);
    s5_prof_append_str(buf, pos, cap, "/");
    s5_prof_append_u32(buf, pos, cap, s->core_work[1]);
    s5_prof_append_str(buf, pos, cap, "/");
    s5_prof_append_u32(buf, pos, cap, s->core_work[2]);
    s5_prof_append_str(buf, pos, cap, " wcores=");
    s5_prof_append_u32(buf, pos, cap, s->w_core[0]);
    s5_prof_append_str(buf, pos, cap, ",");
    s5_prof_append_u32(buf, pos, cap, s->w_core[1]);
    s5_prof_append_str(buf, pos, cap, "\r\n");
}

#ifdef __cplusplus
}
#endif

#endif /* S5_PROF_H */
