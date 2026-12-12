/* Crash-Safe Incremental ARMv7-A NEON SIMD & VFPv4-D32 Verification Plugin (neontst.s5p)
 *
 * Safety-first execution model:
 *   - ZERO NEON instructions executed during on_register() (boot is 100% crash-free).
 *   - Triggered manually from Control Panel ("NEON测试" -> "运行全部测试" or "单步下一项").
 *   - BEFORE EVERY SINGLE TEST: appends "[Txx] RUN <name>..." and flushes A:\NEON.LOG
 *     (fallback B:\NEON.LOG) to SD card!
 *   - AFTER EVERY SINGLE TEST: appends "PASS/FAIL" with exact hex inputs/outputs and
 *     flushes A:\NEON.LOG again!
 *   - Even if an instruction crashes/freezes the camera, the last line in A:\NEON.LOG
 *     pinpoints the EXACT instruction that was executing!
 *   - Optional 07_postboot3 JPEG-task NEON test writes A:\NEONPB3.LOG on next shutter release.
 *
 * Strictly FAT32 8.3 compliant: neontst.s5p, A:\NEON.LOG, A:\NEONPB3.LOG.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"

/* 07_postboot3 loads & executes at CACHED Low-VA 0x07707000 on real S5 V2.9 hardware! */
#define VA_PB3_JPEG_DESC_CALL  0x077537A2u
#define STOCK_PB3_HW1          0xF111u     /* BL 0x07864ACC first halfword */
#define STOCK_PB3_HW2          0xF993u     /* BL 0x07864ACC second halfword */
#define FOURCC_NEON            0x4E4F454Eu /* "NEON" */
#define NEON_TEST_COUNT        15u
#define LOG_CAP                4096u

typedef int (*pb3_desc_fn)(uint32_t image_id, unsigned char *desc);

/* ============================================================================
 * Persistent Static State (.bss — keeps stack tiny, hook next slot valid)
 * ============================================================================ */
static const S5SysSvc  *s_sys         = 0;
static const S5HookSvc *s_hook        = 0;
static const S5FsSvc   *s_fs          = 0;
static const S5UiSvc   *s_ui          = 0;
static pb3_desc_fn      s_next_pb3    = 0;
static S5HookId         s_id_pb3      = S5_HOOK_INVALID_ID;

static char             s_log_buf[LOG_CAP];
static uint32_t         s_log_len     = 0u;
static const char      *s_cur_log_a   = "A:\\NEON.LOG";
static const char      *s_cur_log_b   = "B:\\NEON.LOG";
static uint8_t          s_log_drv     = 0u; /* 0='A', 1='B', 2=write failed */

static uint32_t         s_next_step   = 0u;
static uint32_t         s_pass_cnt    = 0u;
static uint32_t         s_fail_cnt    = 0u;
static uint32_t         s_cpacr       = 0u;
static uint32_t         s_fpexc       = 0u;
static uint32_t         s_fpsid       = 0u;
static uint32_t         s_mvfr0       = 0u;
static uint32_t         s_mvfr1       = 0u;
static uint8_t          s_regs_valid  = 0u;

static int32_t          s_pb3_armed   = 0;  /* 1 = run NEON suite inside next 07_postboot3 call */
static uint32_t         s_pb3_runs    = 0u;
static uint32_t         s_pb3_pass    = 0u;
static uint32_t         s_pb3_fail    = 0u;

/* 16-byte aligned static scratch buffers for NEON tests (zero stack pressure!) */
static uint8_t          s_in_a[64]    __attribute__((aligned(16)));
static uint8_t          s_in_b[64]    __attribute__((aligned(16)));
static uint8_t          s_out_a[64]   __attribute__((aligned(16)));
static uint8_t          s_out_b[64]   __attribute__((aligned(16)));
static uint8_t          s_ref_a[64]   __attribute__((aligned(16)));
static uint8_t          s_ref_b[64]   __attribute__((aligned(16)));
static uint64_t         s_hi_in[16]   __attribute__((aligned(16)));
static uint64_t         s_hi_out[16]  __attribute__((aligned(16)));

/* ============================================================================
 * Log Formatting & Crash-Safe SD Flush Helpers
 * ============================================================================ */

static void log_reset(const char *path_a, const char *path_b) {
    s_cur_log_a = path_a;
    s_cur_log_b = path_b;
    s_log_len = 0u;
    s_log_buf[0] = '\0';
}

static void log_ch(char c) {
    if (s_log_len + 1u < LOG_CAP) {
        s_log_buf[s_log_len++] = c;
        s_log_buf[s_log_len] = '\0';
    }
}

static void log_str(const char *s) {
    while (*s && s_log_len + 1u < LOG_CAP)
        s_log_buf[s_log_len++] = *s++;
    s_log_buf[s_log_len] = '\0';
}

static void log_u32(uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) { log_ch('0'); return; }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) log_ch(tmp[--n]);
}

static void log_hex32(uint32_t v) {
    static const char HEX[] = "0123456789ABCDEF";
    log_str("0x");
    for (int sh = 28; sh >= 0; sh -= 4)
        log_ch(HEX[(v >> sh) & 0xFu]);
}

static void log_hex_bytes(const uint8_t *p, uint32_t n) {
    static const char HEX[] = "0123456789ABCDEF";
    for (uint32_t i = 0u; i < n; ++i) {
        log_ch(HEX[(p[i] >> 4) & 0xFu]);
        log_ch(HEX[p[i] & 0xFu]);
    }
}

static void flush_log(void) {
    if (!s_fs || !s_fs->write_all) return;
    if (s_fs->write_all(s_cur_log_a, s_log_buf, s_log_len) == 0) {
        s_log_drv = 0u;
    } else if (s_fs->write_all(s_cur_log_b, s_log_buf, s_log_len) == 0) {
        s_log_drv = 1u;
    } else {
        s_log_drv = 2u;
    }
}

static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos + 1u < cap)
        dst[(*pos)++] = *s++;
    dst[*pos] = '\0';
}

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos + 1u < cap) dst[(*pos)++] = '0';
        dst[*pos] = '\0';
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = tmp[--n];
    dst[*pos] = '\0';
}

static int cmp_bytes(const uint8_t *a, const uint8_t *b, uint32_t n, uint32_t *first_bad) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (a[i] != b[i]) {
            if (first_bad) *first_bad = i;
            return 0;
        }
    }
    return 1;
}

/* ============================================================================
 * 15 Isolated ARMv7-A NEON / VFPv4-D32 Hardware Tests (noinline, exact opcodes)
 * ============================================================================ */

/* T00: Read CPACR (CP10/CP11/ASEDIS), FPEXC (EN), FPSID, MVFR0, MVFR1 */
static __attribute__((noinline)) int test_t00_sysregs(int allow_yield) {
    (void)allow_yield;
    uint32_t cpacr = 0u, fpexc = 0u, fpsid = 0u, mvfr0 = 0u, mvfr1 = 0u;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(cpacr));
    __asm__ volatile("vmrs %0, fpexc" : "=r"(fpexc));
    __asm__ volatile("vmrs %0, fpsid" : "=r"(fpsid));
    __asm__ volatile("vmrs %0, mvfr0" : "=r"(mvfr0));
    __asm__ volatile("vmrs %0, mvfr1" : "=r"(mvfr1));
    s_cpacr = cpacr; s_fpexc = fpexc; s_fpsid = fpsid; s_mvfr0 = mvfr0; s_mvfr1 = mvfr1;
    s_regs_valid = 1u;

    log_str(" CPACR="); log_hex32(cpacr);
    log_str(" FPEXC="); log_hex32(fpexc);
    log_str(" FPSID="); log_hex32(fpsid);
    log_str(" MVFR0="); log_hex32(mvfr0);
    log_str(" MVFR1="); log_hex32(mvfr1);

    int cp_ok    = ((cpacr & 0x00F00000u) == 0x00F00000u); /* CP10/CP11 full access */
    int neon_en  = ((cpacr & 0x80000000u) == 0u);          /* ASEDIS == 0 */
    int fpexc_en = ((fpexc & 0x40000000u) != 0u);          /* FPEXC.EN == 1 */
    return (cp_ok && neon_en && fpexc_en) ? 1 : 0;
}

/* T01: VLD1.8 / VADD.I8 / VST1.8 (16-lane 8-bit add) */
static __attribute__((noinline)) int test_t01_vadd_i8(int allow_yield) {
    (void)allow_yield;
    for (uint32_t i = 0u; i < 16u; ++i) {
        s_in_a[i]  = (uint8_t)(i * 7u);
        s_in_b[i]  = (uint8_t)(100u + i * 3u);
        s_ref_a[i] = (uint8_t)(s_in_a[i] + s_in_b[i]);
        s_out_a[i] = 0u;
    }
    __asm__ volatile(
        "vld1.8  {d0, d1}, [%0]\n\t"
        "vld1.8  {d2, d3}, [%1]\n\t"
        "vadd.i8 q0, q0, q1\n\t"
        "vst1.8  {d0, d1}, [%2]\n\t"
        :: "r"(s_in_a), "r"(s_in_b), "r"(s_out_a)
        : "q0", "q1", "memory"
    );
    uint32_t bad = 0u;
    int ok = cmp_bytes(s_out_a, s_ref_a, 16u, &bad);
    log_str(" out[0..7]="); log_hex_bytes(s_out_a, 8u);
    if (!ok) { log_str(" bad_idx="); log_u32(bad); }
    return ok;
}

/* T02: VQADD.U8 & VQSUB.U8 (16-lane unsigned saturating clamp 0..255) */
static __attribute__((noinline)) int test_t02_vqadd_vqsub_u8(int allow_yield) {
    (void)allow_yield;
    static const uint8_t A[16] = {
        0, 10, 50, 128, 200, 250, 255, 1, 127, 128, 255, 0, 40, 180, 240, 15
    };
    static const uint8_t B[16] = {
        0, 50, 20, 128, 100, 10, 1, 255, 128, 127, 255, 1, 40, 90, 20, 241
    };
    for (uint32_t i = 0u; i < 16u; ++i) {
        s_in_a[i] = A[i]; s_in_b[i] = B[i];
        uint32_t sum = (uint32_t)A[i] + (uint32_t)B[i];
        s_ref_a[i] = (uint8_t)(sum > 255u ? 255u : sum);
        s_ref_b[i] = (uint8_t)(A[i] > B[i] ? (uint32_t)(A[i] - B[i]) : 0u);
    }
    __asm__ volatile(
        "vld1.8   {d0, d1}, [%0]\n\t"
        "vld1.8   {d2, d3}, [%1]\n\t"
        "vqadd.u8 q2, q0, q1\n\t"
        "vqsub.u8 q3, q0, q1\n\t"
        "vst1.8   {d4, d5}, [%2]\n\t"
        "vst1.8   {d6, d7}, [%3]\n\t"
        :: "r"(s_in_a), "r"(s_in_b), "r"(s_out_a), "r"(s_out_b)
        : "q0", "q1", "q2", "q3", "memory"
    );
    uint32_t b1 = 0u, b2 = 0u;
    int ok1 = cmp_bytes(s_out_a, s_ref_a, 16u, &b1);
    int ok2 = cmp_bytes(s_out_b, s_ref_b, 16u, &b2);
    log_str(" qadd="); log_hex_bytes(s_out_a, 8u);
    log_str(" qsub="); log_hex_bytes(s_out_b, 8u);
    return (ok1 && ok2) ? 1 : 0;
}

/* T03: VADD.I16 / VSUB.I16 / VMUL.I16 (8-lane 16-bit integer math) */
static __attribute__((noinline)) int test_t03_i16_arith(int allow_yield) {
    (void)allow_yield;
    int16_t *a = (int16_t *)s_in_a;
    int16_t *b = (int16_t *)s_in_b;
    int16_t *out = (int16_t *)s_out_a;
    int16_t *ref = (int16_t *)s_ref_a;
    for (int i = 0; i < 8; ++i) {
        a[i] = (int16_t)(-30 + i * 17);
        b[i] = (int16_t)(12 - i * 5);
        int16_t sum = (int16_t)(a[i] + b[i]);
        int16_t dif = (int16_t)(a[i] - b[i]);
        ref[i] = (int16_t)(sum * dif);
        out[i] = 0;
    }
    __asm__ volatile(
        "vld1.16  {d0, d1}, [%0]\n\t"
        "vld1.16  {d2, d3}, [%1]\n\t"
        "vadd.i16 q2, q0, q1\n\t"
        "vsub.i16 q3, q0, q1\n\t"
        "vmul.i16 q0, q2, q3\n\t"
        "vst1.16  {d0, d1}, [%2]\n\t"
        :: "r"(a), "r"(b), "r"(out)
        : "q0", "q1", "q2", "q3", "memory"
    );
    uint32_t bad = 0u;
    int ok = cmp_bytes(s_out_a, s_ref_a, 16u, &bad);
    log_str(" r0="); log_hex32((uint32_t)(uint16_t)out[0]);
    log_str(" r7="); log_hex32((uint32_t)(uint16_t)out[7]);
    return ok;
}

/* T04: VMULL.U8 + VMLAL.U8 (8-lane widening 8x8->16 multiply-accumulate) */
static __attribute__((noinline)) int test_t04_vmull_vmlal_u8(int allow_yield) {
    (void)allow_yield;
    uint16_t *out = (uint16_t *)s_out_a;
    uint16_t *ref = (uint16_t *)s_ref_a;
    for (uint32_t i = 0u; i < 8u; ++i) {
        s_in_a[i]      = (uint8_t)(20u + i * 33u); /* pixels A */
        s_in_a[8u + i] = (uint8_t)(255u - i * 25u);/* pixels B */
        s_in_b[i]      = (uint8_t)(3u + i * 2u);   /* weight 0 */
        s_in_b[8u + i] = (uint8_t)(16u - (3u + i * 2u)); /* weight 1 */
        ref[i] = (uint16_t)((uint32_t)s_in_a[i] * s_in_b[i] + (uint32_t)s_in_a[8u + i] * s_in_b[8u + i]);
        out[i] = 0u;
    }
    __asm__ volatile(
        "vld1.8   {d0, d1}, [%0]\n\t"
        "vld1.8   {d2, d3}, [%1]\n\t"
        "vmull.u8 q2, d0, d2\n\t"
        "vmlal.u8 q2, d1, d3\n\t"
        "vst1.16  {d4, d5}, [%2]\n\t"
        :: "r"(s_in_a), "r"(s_in_b), "r"(out)
        : "q0", "q1", "q2", "memory"
    );
    uint32_t bad = 0u;
    int ok = cmp_bytes(s_out_a, s_ref_a, 16u, &bad);
    log_str(" m0="); log_u32(out[0]);
    log_str(" m7="); log_u32(out[7]);
    return ok;
}

/* T05: VRSHRN.I16 (8-lane rounding shift right narrow >>4) */
static __attribute__((noinline)) int test_t05_vrshrn_i16(int allow_yield) {
    (void)allow_yield;
    static const uint16_t IN16[8] = { 0, 7, 8, 23, 24, 2048, 4072, 4080 };
    uint16_t *in = (uint16_t *)s_in_a;
    for (uint32_t i = 0u; i < 8u; ++i) {
        in[i] = IN16[i];
        s_ref_a[i] = (uint8_t)((IN16[i] + 8u) >> 4);
        s_out_a[i] = 0u;
    }
    __asm__ volatile(
        "vld1.16    {d0, d1}, [%0]\n\t"
        "vrshrn.i16 d2, q0, #4\n\t"
        "vst1.8     {d2}, [%1]\n\t"
        :: "r"(in), "r"(s_out_a)
        : "q0", "q1", "memory"
    );
    uint32_t bad = 0u;
    int ok = cmp_bytes(s_out_a, s_ref_a, 8u, &bad);
    log_str(" out="); log_hex_bytes(s_out_a, 8u);
    return ok;
}

/* T06: VLD2.8 / VST2.8 (NV16 CbCr deinterleave, adjust, re-interleave) */
static __attribute__((noinline)) int test_t06_vld2_vst2_nv16(int allow_yield) {
    (void)allow_yield;
    for (uint32_t i = 0u; i < 8u; ++i) {
        uint8_t cb = (uint8_t)(40u + i * 20u);
        uint8_t cr = (uint8_t)(220u - i * 18u);
        s_in_a[i * 2u]      = cb;
        s_in_a[i * 2u + 1u] = cr;
        s_ref_a[i * 2u]      = (uint8_t)(cb + 10u);
        s_ref_a[i * 2u + 1u] = (uint8_t)(cr - 10u);
        s_out_a[i * 2u] = 0u; s_out_a[i * 2u + 1u] = 0u;
    }
    __asm__ volatile(
        "vld2.8  {d0, d1}, [%0]\n\t"
        "vmov.i8 d2, #10\n\t"
        "vadd.i8 d0, d0, d2\n\t"
        "vsub.i8 d1, d1, d2\n\t"
        "vst2.8  {d0, d1}, [%1]\n\t"
        :: "r"(s_in_a), "r"(s_out_a)
        : "q0", "q1", "memory"
    );
    uint32_t bad = 0u;
    int ok = cmp_bytes(s_out_a, s_ref_a, 16u, &bad);
    log_str(" cbcr="); log_hex_bytes(s_out_a, 8u);
    return ok;
}

/* T07: VLD4.8 / VST4.8 (RGBA 4-channel deinterleave + R<->B swap) */
static __attribute__((noinline)) int test_t07_vld4_vst4_rgba(int allow_yield) {
    (void)allow_yield;
    for (uint32_t i = 0u; i < 8u; ++i) {
        uint8_t r = (uint8_t)(10u + i), g = (uint8_t)(60u + i), b = (uint8_t)(120u + i), a = 255u;
        s_in_a[i * 4u + 0u] = r; s_in_a[i * 4u + 1u] = g; s_in_a[i * 4u + 2u] = b; s_in_a[i * 4u + 3u] = a;
        s_ref_a[i * 4u + 0u] = b; s_ref_a[i * 4u + 1u] = g; s_ref_a[i * 4u + 2u] = r; s_ref_a[i * 4u + 3u] = a;
        s_out_a[i * 4u + 0u] = 0u; s_out_a[i * 4u + 1u] = 0u; s_out_a[i * 4u + 2u] = 0u; s_out_a[i * 4u + 3u] = 0u;
    }
    __asm__ volatile(
        "vld4.8 {d0, d1, d2, d3}, [%0]\n\t"
        "vswp   d0, d2\n\t"
        "vst4.8 {d0, d1, d2, d3}, [%1]\n\t"
        :: "r"(s_in_a), "r"(s_out_a)
        : "q0", "q1", "memory"
    );
    uint32_t bad = 0u;
    int ok = cmp_bytes(s_out_a, s_ref_a, 32u, &bad);
    log_str(" bgra="); log_hex_bytes(s_out_a, 8u);
    return ok;
}

/* T08: VTBL.8 (8-byte in-register LUT lookup incl. out-of-range -> 0) */
static __attribute__((noinline)) int test_t08_vtbl_8(int allow_yield) {
    (void)allow_yield;
    static const uint8_t TBL[8] = { 11, 22, 33, 44, 55, 66, 77, 88 };
    static const uint8_t IDX[8] = {  7,  0,  3,  2,  8,  1,  6, 99 };
    for (uint32_t i = 0u; i < 8u; ++i) {
        s_in_a[i] = TBL[i]; s_in_b[i] = IDX[i];
        s_ref_a[i] = (IDX[i] < 8u) ? TBL[IDX[i]] : 0u;
        s_out_a[i] = 0xAAu;
    }
    __asm__ volatile(
        "vld1.8 {d0}, [%0]\n\t"
        "vld1.8 {d1}, [%1]\n\t"
        "vtbl.8 d2, {d0}, d1\n\t"
        "vst1.8 {d2}, [%2]\n\t"
        :: "r"(s_in_a), "r"(s_in_b), "r"(s_out_a)
        : "q0", "q1", "memory"
    );
    uint32_t bad = 0u;
    int ok = cmp_bytes(s_out_a, s_ref_a, 8u, &bad);
    log_str(" tbl="); log_hex_bytes(s_out_a, 8u);
    return ok;
}

/* T09: VQMOVUN.S16 (clamp 0..255) & VQMOVN.S16 (clamp -128..127) */
static __attribute__((noinline)) int test_t09_vqmovun_vqmovn(int allow_yield) {
    (void)allow_yield;
    static const int16_t IN16[8] = { -500, -128, -1, 0, 50, 127, 255, 400 };
    static const uint8_t REF_U[8] = { 0, 0, 0, 0, 50, 127, 255, 255 };
    static const int8_t  REF_S[8] = { -128, -128, -1, 0, 50, 127, 127, 127 };
    int16_t *in = (int16_t *)s_in_a;
    for (uint32_t i = 0u; i < 8u; ++i) {
        in[i] = IN16[i];
        s_ref_a[i] = REF_U[i];
        s_ref_b[i] = (uint8_t)REF_S[i];
    }
    __asm__ volatile(
        "vld1.16     {d0, d1}, [%0]\n\t"
        "vqmovun.s16 d2, q0\n\t"
        "vqmovn.s16  d3, q0\n\t"
        "vst1.8      {d2}, [%1]\n\t"
        "vst1.8      {d3}, [%2]\n\t"
        :: "r"(in), "r"(s_out_a), "r"(s_out_b)
        : "q0", "q1", "memory"
    );
    int ok1 = cmp_bytes(s_out_a, s_ref_a, 8u, 0);
    int ok2 = cmp_bytes(s_out_b, s_ref_b, 8u, 0);
    log_str(" u8="); log_hex_bytes(s_out_a, 8u);
    log_str(" s8="); log_hex_bytes(s_out_b, 8u);
    return (ok1 && ok2) ? 1 : 0;
}

/* T10: VEOR / VSHL.U32 / VSHR.U32 (4-lane parallel Xorshift32 PRNG for film grain!) */
static __attribute__((noinline)) int test_t10_xorshift32_vec(int allow_yield) {
    (void)allow_yield;
    static const uint32_t SEEDS[4] = { 0x12345678u, 0x9ABCDEF0u, 0xDEADBEEFu, 0xCAFEBABEu };
    uint32_t *in  = (uint32_t *)s_in_a;
    uint32_t *out = (uint32_t *)s_out_a;
    uint32_t *ref = (uint32_t *)s_ref_a;
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t x = SEEDS[i];
        in[i] = x;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        ref[i] = x;
        out[i] = 0u;
    }
    __asm__ volatile(
        "vld1.32  {d0, d1}, [%0]\n\t"
        "vshl.u32 q1, q0, #13\n\t"
        "veor     q0, q0, q1\n\t"
        "vshr.u32 q1, q0, #17\n\t"
        "veor     q0, q0, q1\n\t"
        "vshl.u32 q1, q0, #5\n\t"
        "veor     q0, q0, q1\n\t"
        "vst1.32  {d0, d1}, [%1]\n\t"
        :: "r"(in), "r"(out)
        : "q0", "q1", "memory"
    );
    int ok = cmp_bytes(s_out_a, s_ref_a, 16u, 0);
    log_str(" rng0="); log_hex32(out[0]);
    log_str(" rng3="); log_hex32(out[3]);
    return ok;
}

/* T11: VMAX.U8 / VMIN.U8 / VCGT.U8 / VBSL (branchless highlight mask select) */
static __attribute__((noinline)) int test_t11_vcgt_vbsl(int allow_yield) {
    (void)allow_yield;
    for (uint32_t i = 0u; i < 16u; ++i) {
        uint8_t v = (uint8_t)(i * 17u); /* 0, 17, 34, ..., 255 */
        s_in_a[i] = v;
        uint8_t clamped = (v < 32u) ? 32u : (v > 220u ? 220u : v);
        s_ref_a[i] = (clamped > 160u) ? 255u : (uint8_t)(clamped >> 1);
        s_out_a[i] = 0u;
    }
    __asm__ volatile(
        "vld1.8  {d0, d1}, [%0]\n\t"
        "vmov.i8 q1, #32\n\t"
        "vmov.i8 q2, #220\n\t"
        "vmax.u8 q0, q0, q1\n\t"
        "vmin.u8 q0, q0, q2\n\t"
        "vmov.i8 q1, #160\n\t"
        "vcgt.u8 q1, q0, q1\n\t"   /* q1 = mask (clamped > 160) */
        "vmov.i8 q2, #255\n\t"     /* true branch */
        "vshr.u8 q3, q0, #1\n\t"   /* false branch */
        "vbsl    q1, q2, q3\n\t"
        "vst1.8  {d2, d3}, [%1]\n\t"
        :: "r"(s_in_a), "r"(s_out_a)
        : "q0", "q1", "q2", "q3", "memory"
    );
    int ok = cmp_bytes(s_out_a, s_ref_a, 16u, 0);
    log_str(" sel="); log_hex_bytes(s_out_a, 8u);
    return ok;
}

/* T12: High 16 D-registers (d16..d31 / q8..q15) + VPUSH/VPOP + Live RTOS Yield! */
static __attribute__((noinline)) int test_t12_hi_regs_rtos(int allow_yield) {
    for (uint32_t i = 0u; i < 16u; ++i) {
        s_hi_in[i]  = ((uint64_t)(0xA0000000u | (i << 24) | 0x5A5Au) << 32) | (uint64_t)(0x13570000u + i);
        s_hi_out[i] = 0ull;
    }
    void (*yield_fn)(uint32_t) = (allow_yield && s_sys) ? s_sys->yield_ms : 0;

    /* Preserve caller's d16..d31, load magic into ALL d16..d31, optionally yield to RTOS,
     * read back ALL d16..d31, then restore original d16..d31! */
    __asm__ volatile(
        "vpush   {d16-d31}\n\t"
        "mov     r4, %0\n\t"
        "vldmia  r4!, {d16-d23}\n\t"
        "vldmia  r4!, {d24-d31}\n\t"
        "cmp     %2, #0\n\t"
        "beq     1f\n\t"
        "movs    r0, #20\n\t"
        "blx     %2\n\t"
        "1:\n\t"
        "mov     r4, %1\n\t"
        "vstmia  r4!, {d16-d23}\n\t"
        "vstmia  r4!, {d24-d31}\n\t"
        "vpop    {d16-d31}\n\t"
        :: "r"(s_hi_in), "r"(s_hi_out), "r"(yield_fn)
        : "r0", "r1", "r2", "r3", "r4", "ip", "lr", "q0", "q1", "q2", "q3", "cc", "memory"
    );

    uint32_t bad = 0u;
    int ok = 1;
    for (uint32_t i = 0u; i < 16u; ++i) {
        if (s_hi_out[i] != s_hi_in[i]) {
            ok = 0;
            bad = i + 16u;
            break;
        }
    }
    log_str(yield_fn ? " yield=20ms" : " yield=0ms");
    if (ok) {
        log_str(" d16..d31=INTACT");
    } else {
        log_str(" CORRUPT_D"); log_u32(bad);
        log_str(" got_lo="); log_hex32((uint32_t)s_hi_out[bad - 16u]);
    }
    return ok;
}

/* T13: VFPv4 VFMA.F32 + VCVT.F32.U32 / VCVT.U32.F32 (4-lane float32 fused multiply-add) */
static __attribute__((noinline)) int test_t13_vfpv4_fma_f32(int allow_yield) {
    (void)allow_yield;
    uint32_t *in  = (uint32_t *)s_in_a;
    uint32_t *out = (uint32_t *)s_out_a;
    uint32_t *ref = (uint32_t *)s_ref_a;
    /* a=[1,2,3,4], b=[10,20,30,40], c=[5,6,7,8] -> a*b+c = [15,46,97,168] */
    in[0] = 1u;  in[1] = 2u;  in[2] = 3u;  in[3] = 4u;
    in[4] = 10u; in[5] = 20u; in[6] = 30u; in[7] = 40u;
    in[8] = 5u;  in[9] = 6u;  in[10] = 7u; in[11] = 8u;
    ref[0] = 15u; ref[1] = 46u; ref[2] = 97u; ref[3] = 168u;
    out[0] = out[1] = out[2] = out[3] = 0u;

    __asm__ volatile(
        "vld1.32      {d0, d1}, [%0]!\n\t"
        "vld1.32      {d2, d3}, [%0]!\n\t"
        "vld1.32      {d4, d5}, [%0]\n\t"
        "vcvt.f32.u32 q0, q0\n\t"
        "vcvt.f32.u32 q1, q1\n\t"
        "vcvt.f32.u32 q2, q2\n\t"
        "vfma.f32     q2, q0, q1\n\t"
        "vcvt.u32.f32 q2, q2\n\t"
        "vst1.32      {d4, d5}, [%1]\n\t"
        : "+r"(in) : "r"(out)
        : "q0", "q1", "q2", "memory"
    );
    int ok = cmp_bytes(s_out_a, s_ref_a, 16u, 0);
    log_str(" fma="); log_u32(out[0]); log_ch(','); log_u32(out[1]);
    log_ch(','); log_u32(out[2]); log_ch(','); log_u32(out[3]);
    return ok;
}

/* T14: Mini NV16 4:2:2 Y+CbCr Pixel Kernel (NEON vs Scalar C bit-exact!)
 * Operation on 16 pixels (16B Y + 16B interleaved int8 CbCr):
 *   Y'  = clamp_u8(Y + 12)
 *   Cb' = clamp_s8((Cb * 20 + 8) >> 4)   (1.25x chroma saturation boost!)
 *   Cr' = clamp_s8((Cr * 20 + 8) >> 4)
 */
static __attribute__((noinline)) int test_t14_nv16_kernel(int allow_yield) {
    (void)allow_yield;
    for (uint32_t i = 0u; i < 16u; ++i) {
        uint8_t y = (uint8_t)(i * 17u);
        int8_t  c = (int8_t)(-110 + (int32_t)i * 15);
        s_in_a[i] = y;
        s_in_b[i] = (uint8_t)c;
        s_ref_a[i] = (uint8_t)((uint32_t)y + 12u > 255u ? 255u : ((uint32_t)y + 12u));
        int32_t sc = ((int32_t)c * 20 + 8) >> 4;
        if (sc < -128) sc = -128;
        if (sc > 127)  sc = 127;
        s_ref_b[i] = (uint8_t)(int8_t)sc;
        s_out_a[i] = 0u; s_out_b[i] = 0u;
    }
    __asm__ volatile(
        /* Y plane: 16 pixels saturating +12 */
        "vld1.8      {d0, d1}, [%0]\n\t"
        "vmov.i8     q1, #12\n\t"
        "vqadd.u8    q0, q0, q1\n\t"
        "vst1.8      {d0, d1}, [%2]\n\t"
        /* C plane: 16 signed int8 (8 Cb + 8 Cr), deinterleave -> *20 -> round >>4 -> clamp s8 -> store */
        "vld2.8      {d2, d3}, [%1]\n\t"
        "vmovl.s8    q2, d2\n\t"        /* Cb[8] as s16 */
        "vmovl.s8    q3, d3\n\t"        /* Cr[8] as s16 */
        "vmov.i16    q4, #20\n\t"
        "vmul.i16    q2, q2, q4\n\t"
        "vmul.i16    q3, q3, q4\n\t"
        "vqrshrn.s16 d2, q2, #4\n\t"    /* signed rounding shift right + saturate [-128..127]! */
        "vqrshrn.s16 d3, q3, #4\n\t"
        "vst2.8      {d2, d3}, [%3]\n\t"
        :: "r"(s_in_a), "r"(s_in_b), "r"(s_out_a), "r"(s_out_b)
        : "q0", "q1", "q2", "q3", "q4", "memory"
    );
    int ok1 = cmp_bytes(s_out_a, s_ref_a, 16u, 0);
    int ok2 = cmp_bytes(s_out_b, s_ref_b, 16u, 0);
    log_str(" y="); log_hex_bytes(s_out_a, 6u);
    log_str(" c="); log_hex_bytes(s_out_b, 6u);
    return (ok1 && ok2) ? 1 : 0;
}

typedef struct {
    const char *name;
    int (*fn)(int allow_yield);
} NeonCase;

static const NeonCase k_cases[NEON_TEST_COUNT] = {
    { "T00_CPACR_FPEXC_MVFR",  test_t00_sysregs      },
    { "T01_VLD1_VADD_I8",      test_t01_vadd_i8      },
    { "T02_VQADD_VQSUB_U8",    test_t02_vqadd_vqsub_u8 },
    { "T03_VADD_VSUB_VMUL_16", test_t03_i16_arith    },
    { "T04_VMULL_VMLAL_U8",    test_t04_vmull_vmlal_u8 },
    { "T05_VRSHRN_I16",        test_t05_vrshrn_i16   },
    { "T06_VLD2_VST2_NV16",    test_t06_vld2_vst2_nv16 },
    { "T07_VLD4_VST4_RGBA",    test_t07_vld4_vst4_rgba },
    { "T08_VTBL_8",            test_t08_vtbl_8       },
    { "T09_VQMOVUN_VQMOVN",    test_t09_vqmovun_vqmovn },
    { "T10_VEOR_VSHL_XORSHF",  test_t10_xorshift32_vec },
    { "T11_VMAX_VCGT_VBSL",    test_t11_vcgt_vbsl    },
    { "T12_D16_D31_RTOS_YLD",  test_t12_hi_regs_rtos },
    { "T13_VFPV4_VFMA_F32",    test_t13_vfpv4_fma_f32 },
    { "T14_NV16_SAT_KERNEL",   test_t14_nv16_kernel  },
};

/* Execute ONE test with strict PRE-FLUSH (crash marker) + POST-FLUSH (result)! */
static int run_one_case(uint32_t idx, int allow_yield) {
    if (idx >= NEON_TEST_COUNT) return 0;

    /* 1. PRE-EXEC marker -> flush to SD BEFORE running any NEON instruction! */
    log_str("["); log_str(k_cases[idx].name); log_str("] RUN...");
    flush_log();
    if (allow_yield && s_sys && s_sys->yield_ms)
        s_sys->yield_ms(10u);

    /* 2. Execute isolated NEON test */
    int ok = k_cases[idx].fn(allow_yield);

    /* 3. POST-EXEC result -> flush to SD immediately! */
    log_str(ok ? " => PASS\n" : " => FAIL\n");
    flush_log();
    return ok;
}

static void run_suite(const char *path_a, const char *path_b, const char *banner,
                      int allow_yield, uint32_t *out_pass, uint32_t *out_fail) {
    log_reset(path_a, path_b);
    log_str("=== S5 V2.9 ARMv7-A NEON Verification (");
    log_str(banner);
    log_str(") ===\n");
    flush_log();

    uint32_t pass = 0u, fail = 0u;
    for (uint32_t i = 0u; i < NEON_TEST_COUNT; ++i) {
        if (run_one_case(i, allow_yield)) pass++;
        else fail++;
    }
    log_str("=== SUMMARY: PASS="); log_u32(pass);
    log_str("/"); log_u32(NEON_TEST_COUNT);
    log_str(" FAIL="); log_u32(fail);
    log_str(" ===\n");
    flush_log();

    if (out_pass) *out_pass = pass;
    if (out_fail) *out_fail = fail;
}

/* ============================================================================
 * Optional 07_postboot3 JPEG-Task NEON Probe Hook (Zero Pixel Modification)
 * ============================================================================ */

static volatile uint32_t s_run_busy = 0u;

static void neontst_on_deinit(s5_deinit_reason_t reason) {
    s_pb3_armed = 0;
    s_id_pb3    = S5_HOOK_INVALID_ID;
    __asm__ volatile("dmb sy" ::: "memory");
    /* Fast power-off path (dram_sleep @ 0x0644F9BE): NEVER call yield_ms or hook_remove! */
    if (reason == S5_DEINIT_POWER_OFF) {
        s_next_pb3 = 0;
        return;
    }
    /* On S5_DEINIT_UNLOAD, Core already removed s_id_pb3 via s5_hook_remove_owner() */
    for (uint32_t w = 0u; s_run_busy != 0u && w < 200u; w += 2u) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(2u);
    }
    s_next_pb3 = 0;
}

static int neontst_pb3_hook(uint32_t image_id, unsigned char *desc) {
    int st = s_next_pb3 ? s_next_pb3(image_id, desc) : -1;
    if (st == 0 && s_pb3_armed) {
        if (__sync_lock_test_and_set(&s_run_busy, 1u) == 0u) {
            s_pb3_armed = 0; /* One-shot per arm */
            run_suite("A:\\NEONPB3.LOG", "B:\\NEONPB3.LOG", "07_postboot3 JPEG task",
                      0, &s_pb3_pass, &s_pb3_fail);
            s_pb3_runs++;
            __sync_lock_release(&s_run_busy);
            if (s_ui && s_ui->invalidate)
                s_ui->invalidate();
        }
    }
    return st;
}

static void try_attach_pb3(void) {
    if (!s_hook) return;
    const volatile uint16_t *p = (const volatile uint16_t *)(uintptr_t)VA_PB3_JPEG_DESC_CALL;
    int is_stock = (p[0] == STOCK_PB3_HW1 && p[1] == STOCK_PB3_HW2);
    if (s_id_pb3 != S5_HOOK_INVALID_ID) {
        if (!is_stock) return;
        (void)s_hook->hook_remove(s_id_pb3);
        s_id_pb3 = S5_HOOK_INVALID_ID;
    }
    (void)s_hook->hook_bl(VA_PB3_JPEG_DESC_CALL, (void *)neontst_pb3_hook,
                          &s_id_pb3, (void **)&s_next_pb3);
}

/* ============================================================================
 * Declarative DevKit UI Actions & Live Status
 * ============================================================================ */

static void act_run_all(void *ctx) {
    (void)ctx;
    if (__sync_lock_test_and_set(&s_run_busy, 1u) != 0u) {
        if (s_ui) s_ui->toast("NEON test running", 1200u);
        return;
    }
    s_next_step = NEON_TEST_COUNT;
    run_suite("A:\\NEON.LOG", "B:\\NEON.LOG", "03_program UI task", 1, &s_pass_cnt, &s_fail_cnt);
    __sync_lock_release(&s_run_busy);
    if (s_ui) {
        if (s_fail_cnt == 0u)
            s_ui->toast("NEON 15/15 all passed! Wrote NEON.LOG", 2200u);
        else
            s_ui->toast("NEON test failed, check NEON.LOG", 2200u);
        s_ui->invalidate();
    }
}

static void act_run_next(void *ctx) {
    (void)ctx;
    if (__sync_lock_test_and_set(&s_run_busy, 1u) != 0u) {
        if (s_ui) s_ui->toast("NEON test running", 1200u);
        return;
    }
    if (s_next_step == 0u) {
        s_pass_cnt = 0u;
        s_fail_cnt = 0u;
        log_reset("A:\\NEON.LOG", "B:\\NEON.LOG");
        log_str("=== S5 V2.9 NEON Single-Step Log ===\n");
        flush_log();
    }
    if (s_next_step >= NEON_TEST_COUNT) {
        __sync_lock_release(&s_run_busy);
        if (s_ui) s_ui->toast("All 15 done, reset to retest", 1600u);
        return;
    }
    int ok = run_one_case(s_next_step, 1);
    if (ok) s_pass_cnt++;
    else    s_fail_cnt++;
    s_next_step++;
    __sync_lock_release(&s_run_busy);
    if (s_ui) {
        s_ui->toast(ok ? "Single PASS, written to disk" : "Single FAIL, written to disk", 1200u);
        s_ui->invalidate();
    }
}

static void act_reset(void *ctx) {
    (void)ctx;
    s_next_step = 0u;
    s_pass_cnt  = 0u;
    s_fail_cnt  = 0u;
    if (s_ui) {
        s_ui->toast("Test progress reset", 1200u);
        s_ui->invalidate();
    }
}

static int32_t get_i32(void *ctx) { return *(int32_t *)ctx; }
static void set_pb3_armed(void *ctx, int32_t v) {
    (void)ctx;
    s_pb3_armed = v ? 1 : 0;
    if (s_pb3_armed) try_attach_pb3();
}

static void fmt_progress(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (s_next_step == 0u) {
        str_append(buf, &pos, cap, "Pending (15 total)");
        return;
    }
    str_append(buf, &pos, cap, "Pass:");
    str_append_u32(buf, &pos, cap, s_pass_cnt);
    str_append(buf, &pos, cap, "/");
    str_append_u32(buf, &pos, cap, s_next_step);
    str_append(buf, &pos, cap, " Fail:");
    str_append_u32(buf, &pos, cap, s_fail_cnt);
    str_append(buf, &pos, cap, s_log_drv == 0u ? " [A:]" : (s_log_drv == 1u ? " [B:]" : " [No Card]"));
}

static void fmt_regs(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!s_regs_valid) {
        str_append(buf, &pos, cap, "Not probed (run T00)");
        return;
    }
    int en = ((s_cpacr & 0x00F00000u) == 0x00F00000u) && ((s_fpexc & 0x40000000u) != 0u);
    str_append(buf, &pos, cap, en ? "CPACR+FPEXC OK" : "Not enabled!");
    if (s_pb3_runs > 0u) {
        str_append(buf, &pos, cap, " PB3:");
        str_append_u32(buf, &pos, cap, s_pb3_pass);
        str_append(buf, &pos, cap, "/15");
    }
}

static int neontst_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys  = (const S5SysSvc  *)ctx->query_service(S5_SVC_SYS,  1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_fs   = (const S5FsSvc   *)ctx->query_service(S5_SVC_FS,   1u);
    s_ui   = (const S5UiSvc   *)ctx->query_service(S5_SVC_UI,   1u);
    if (!s_sys || !s_hook || !s_fs || !s_ui)
        return -1;

    /* Register UI FIRST so partial init failure never leaks PB3 hooks! */
    S5UiHandle l1 = s_ui->add_l1_tab("NEON Test", FOURCC_NEON);
    if (l1 < 0) return -2;

    static const S5UiItemSpec it_all = {
        .plugin_fourcc = FOURCC_NEON, .item_id = 1u, .kind = S5_UI_ACTION,
        .label = "Run All 15 Tests", .on_action = act_run_all,
    };
    static const S5UiItemSpec it_step = {
        .plugin_fourcc = FOURCC_NEON, .item_id = 2u, .kind = S5_UI_ACTION,
        .label = "Single Step (Next)", .on_action = act_run_next,
    };
    static const S5UiItemSpec it_prog = {
        .plugin_fourcc = FOURCC_NEON, .item_id = 3u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .refresh_ms = 200u,
        .label = "Test Results", .format_val = fmt_progress,
    };
    static const S5UiItemSpec it_regs = {
        .plugin_fourcc = FOURCC_NEON, .item_id = 4u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .refresh_ms = 200u,
        .label = "Hardware Registers", .format_val = fmt_regs,
    };
    static const S5UiItemSpec it_pb3 = {
        .plugin_fourcc = FOURCC_NEON, .item_id = 5u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "Test in Photo Task", .ctx = &s_pb3_armed,
        .get_val = get_i32, .set_val = set_pb3_armed,
    };
    static const S5UiItemSpec it_rst = {
        .plugin_fourcc = FOURCC_NEON, .item_id = 6u, .kind = S5_UI_ACTION,
        .label = "Reset Test Progress", .on_action = act_reset,
    };

    if (s_ui->register_item(l1, &it_all)  < 0) return -10;
    if (s_ui->register_item(l1, &it_step) < 0) return -11;
    if (s_ui->register_item(l1, &it_prog) < 0) return -12;
    if (s_ui->register_item(l1, &it_regs) < 0) return -13;
    if (s_ui->register_item(l1, &it_pb3)  < 0) return -14;
    if (s_ui->register_item(l1, &it_rst)  < 0) return -15;

    /* Best-effort attach to 07_postboot3 AFTER UI succeeds (does nothing until armed!) */
    try_attach_pb3();

    s_sys->log_str("[neontst] ready (Native ABI v3, crash-safe per-test SD log)\n");
    return 0;
}

static void neontst_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    neontst_on_deinit(reason);
}

static const S5PluginDesc g_neontst_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "neontst",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = neontst_on_register,
    .on_config_ready = 0,
    .on_deinit       = neontst_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_neontst_desc;
}
