#ifndef VP_OG3K_H
#define VP_OG3K_H

/* ============================================================================
 * 3K Open Gate (2880x1920 3:2, Full-Sensor 2x2 Binning, 10-bit 4:2:0 HEVC)
 * Ported from rileydeacon/s5-unlocker v2.3 to Luminol ABI v3 (MC801 V2.90)
 *
 * Supported Modes (all opt-in, default OFF, 100% dynamically reversible):
 *   - NTSC 48.00p (QID 0x009D / 0x809D, pure addition, readout 14.8 ms)
 *   - NTSC 59.94p (QID 0x008B / 0x808B, repurposes C4K 59.94p slot, 12.4 ms)
 *   - PAL  50.00p (QID 0x008C / 0x808C, repurposes C4K 50.00p slot, 12.8 ms)
 *
 * Safety & Lifecycle Invariants:
 *   1. ZERO hardcoded 0x070DDxxx addresses: cloned DIR1 (41x20B) and 48.00p TG
 *      timing struct (0x2CC B) live in Core-owned persistent RAM @ 0x07201700
 *      (upper half of S5_APP_STATE_ADDR 0x07200000..0x07201FFF, CRC32-guarded,
 *      never zeroed by s5_plugin_unload() -> zero dangling pointers).
 *   2. Anchor-guarded across 03_program, 05_postboot1 (T4 UTF-16LE labels),
 *      and 07_postboot3 (VCL half-res / C4K width / PB3 FPS admit).
 *   3. Recording-locked (0x0B3939D8 != 0): never mutates live code/tables while
 *      recording; atomic 100% stock restoration on OFF / unload / power-off.
 *   4. Self-healing for lazy/reloaded 05_postboot1 and 07_postboot3 via Core
 *      S5SchedSvc timer (active only when 3K Open Gate is enabled).
 *   5. ZERO ARM BLX, ZERO heap allocation, stack <= 128 B.
 * ============================================================================ */

#include <stddef.h>
#include <stdint.h>

/* 3K Open Gate UI enum modes (persisted under v_patch KV key "_ui.8") */
#define VP_OG3K_OFF                  0
#define VP_OG3K_48P                  1
#define VP_OG3K_60P50P               2
#define VP_OG3K_ALL                  3
#define VP_OG3K_COUNT                4u

/* Active runtime bitmask flags read by Thumb-2 mid-function stubs */
#define VP_OG3K_BIT_48               0x01u /* NTSC 0x009D: 2880x1920 48.00p */
#define VP_OG3K_BIT_60               0x02u /* NTSC 0x008B: 2880x1920 59.94p */
#define VP_OG3K_BIT_50               0x04u /* PAL  0x008C: 2880x1920 50.00p */
#define VP_OG3K_BIT_C4K              (VP_OG3K_BIT_60 | VP_OG3K_BIT_50)

/* Core-owned persistent RAM for DIR1 (820 B) + cloned 48p TG table (716 B)
 * Sits right after VpPersistTables (0x07201000..0x0720163F) and strictly before
 * S5BootGuard (0x07202000). */
#define VP_OG3K_PERSIST_VA           0x07201700u
#define VP_OG3K_PERSIST_MAGIC        0x33474F56u /* "VOG3" */
#define VP_OG3K_PERSIST_VERSION      1u

#define VP_OG3K_STOCK_DIR1_VA        0x06FAFCBCu
#define VP_OG3K_STOCK_DIR1_CNT       39u
#define VP_OG3K_NEW_DIR1_CNT         41u
#define VP_OG3K_STOCK_TG_BASE_VA     0x06FBA21Cu
#define VP_OG3K_STOCK_TG_SIZE        0x02CCu
#define VP_OG3K_STOCK_TG48_ENTRY_VA  0x06FBE968u

/* Verified LiveView aspect hook (clean function prologue -> api->hook_inline) */
#define VA_VP_OG3K_LV_ASPECT         0x0679FA9Au
#define VP_ADDR_LV_UI_STATE          0x08A9288Cu

/* Verified 05_postboot1 T4 UTF-16LE Rec Quality detail strings */
#define VP_OG3K_T4_OG48_VA           0x074DC4C6u /* "3840x2160(16:9),47.95p" */
#define VP_OG3K_T4_OG60_VA           0x074DBFFAu /* "4096x2160(17:9),59.94p" */
#define VP_OG3K_T4_OG50_VA           0x074DC1F0u /* "4096x2160(17:9),50.00p" */

/* Verified 07_postboot3 FPS admit patch site */
#define VP_OG3K_PB3_FPS_ADMIT_VA     0x078945EEu
#define VP_OG3K_PB3_FPS_STOCK        0x68C0u
#define VP_OG3K_PB3_FPS_PATCH        0x2001u

typedef struct __attribute__((aligned(64))) {
    uint32_t magic;                            /* +0x000: VP_OG3K_PERSIST_MAGIC */
    uint32_t version;                          /* +0x004: VP_OG3K_PERSIST_VERSION */
    uint32_t crc32;                            /* +0x008: IEEE CRC32 over ready..tg48_tbl */
    uint32_t ready;                            /* +0x00C: 1 once populated */
    uint32_t reserved[12];                     /* +0x010..+0x03F (64 B header) */
    uint32_t dir1_tbl[VP_OG3K_NEW_DIR1_CNT][5];/* +0x040..+0x373 (820 B) */
    uint32_t dir1_pad[3];                      /* +0x374..+0x37F */
    uint32_t tg48_tbl[VP_OG3K_STOCK_TG_SIZE / 4u]; /* +0x380..+0x64B (716 B) */
    uint32_t tg48_pad[13];                     /* +0x64C..+0x67F -> 0x680 B total */
} VpOg3kPersistTables;

_Static_assert(offsetof(VpOg3kPersistTables, dir1_tbl) == 0x40u, "dir1_tbl must be 64B-aligned");
_Static_assert(offsetof(VpOg3kPersistTables, tg48_tbl) == 0x380u, "tg48_tbl must be 64B-aligned");
_Static_assert(VP_OG3K_PERSIST_VA + sizeof(VpOg3kPersistTables) <= 0x07202000u,
               "VpOg3kPersistTables must stay inside 0x07201700..0x07201FFF");

#define VP_OG3K_DIR1_VA              (VP_OG3K_PERSIST_VA + (uint32_t)offsetof(VpOg3kPersistTables, dir1_tbl))
#define VP_OG3K_TG48_VA              (VP_OG3K_PERSIST_VA + (uint32_t)offsetof(VpOg3kPersistTables, tg48_tbl))
#define VP_OG3K_TG48_ENTRY_VA        (VP_OG3K_TG48_VA + 0x290u)

typedef struct {
    uint32_t addr;
    uint32_t stock_val;
    uint32_t patch_val;
} VpPatchU32;

typedef struct {
    uint32_t addr;
    uint16_t stock_val;
    uint16_t patch_val;
} VpPatchU16;

typedef struct {
    uint32_t addr;
    uint16_t stock_hw1;
    uint16_t stock_hw2;
    void    *stub_fn;
    uint8_t  req_mask; /* Required VP_OG3K_BIT_* mask (any bit matching activates site) */
    uint8_t  is_pb3;   /* 1 if site lives in 07_postboot3 (needs PB3 anchor + self-heal) */
} VpOg3kDetour;

typedef uint32_t (*orig_lv_aspect_fn)(uint32_t a0, uint32_t aspect, uint32_t a2);

static const char *const VP_OG3K_LABELS[VP_OG3K_COUNT] = {
    "Off (Stock)",
    "48p only (NTSC)",
    "60p/50p only",
    "Full 48/50/60p",
};

static const uint16_t VP_QIDS_OG3K_48_NTSC[] = { 0x009Du };

/* Referenced from naked Thumb-2 assembly stubs via R_ARM_ABS32 */
static volatile uint32_t s_og3k_mask __attribute__((used)) = 0u;
static int32_t           s_og3k_mode        = VP_OG3K_OFF;
static uint8_t           s_og3k_p3_anchors  = 0u;
static uint8_t           s_og3k_pb1_ok      = 0u;
static uint8_t           s_og3k_pb3_ok      = 0u;
static uint8_t           s_og3k_p3_detours  = 0u;
static uint8_t           s_og3k_detours_on  = 0u;
static uint8_t           s_og3k_pb3_applied = 0u;
static uint8_t           s_og3k_pb1_applied = 0u;
static uint8_t           s_og3k_active_mask = 0u;
static uint8_t           s_og3k_ever_touched = 0u;

static S5HookId          s_hk_lv            = S5_HOOK_INVALID_ID;
static orig_lv_aspect_fn s_next_lv          = 0;
static S5SchedHandle     s_og3k_heal_tmr    = S5_SCHED_INVALID_HANDLE;

/* ========================= Verified MC801 V2.90 3K Open Gate Tables ========================= */

/* 48.00p NTSC (0x009D): FPS admit + sensor routing + TRUE48 LUT (03_program, 14 x u16) */
static const VpPatchU16 k_og48_u16[] = {
    /* NTSC_FPS_ADMIT_V23 (FN_QID_SANITIZE 0x066B7898 bitmask 0xBB -> {0,1,3,4,5,7}) */
    { 0x066B7898u, 0xB138u, 0x21BBu },
    { 0x066B789Au, 0x2803u, 0x40C1u },
    { 0x066B789Cu, 0xD005u, 0x07C9u },
    { 0x066B789Eu, 0x2807u, 0xD404u },
    { 0x066B78A0u, 0xD003u, 0xBF00u },
    /* Sensor frequency admit + TBB routing for 24p/48p in NTSC */
    { 0x0649E406u, 0x2003u, 0x2001u },
    { 0x0649DA0Cu, 0x0D17u, 0x1717u },
    { 0x0649DAC6u, 0x170Eu, 0x0E0Eu },
    { 0x0649DB2Cu, 0x0D16u, 0x1616u },
    { 0x0649DBDAu, 0x160Du, 0x0D0Du },
    /* S35_UHD48_ROUTE: TBB #2 fps_idx 4 -> 0x0649DB06, mov.w ip, #0x12 -> #0x62 */
    { 0x0649DACAu, 0x0420u, 0x2020u },
    { 0x0649DB08u, 0x0C12u, 0x0C62u },
    /* TRUE48_LUT: 4795 -> 4800 */
    { 0x06FB0A56u, 0x12BBu, 0x12C0u },
    { 0x06FB0A96u, 0x12BBu, 0x12C0u },
};

/* 48.00p NTSC (0x009D): DIR1 + fmt_tbl[0x9D] + sensor TG48 + HEVC desc/tiles (25 x u32;
 * DIR1 ptr/cnt and TG48 mode/ptr are applied with strict SMP-safe ordering in vp_og3k_apply_48_ptrs!) */
static const VpPatchU32 k_og48_u32[] = {
    /* MOV format jump-table entry for 0x009D (0x03FA -> 0x03FC) */
    { 0x067E7044u, 0x000003FAu,                0x000003FCu },
    /* Mode metadata */
    { 0x06E3DF00u, 0x00000002u,                0x00000009u },
    /* HEVC encoder descriptor @ DESC_OG48_BASE (0x06A09130): 2880x1920 48.00p */
    { 0x06A09150u, 3840u,                      2880u },
    { 0x06A09154u, 2160u,                      1920u },
    { 0x06A09158u, 5u,                         4u },
    { 0x06A0917Cu, 1001u,                      1000u },
    { 0x06A09184u, 67u,                        60u },
    { 0x06A0918Cu, 68u,                        60u },
    { 0x06A09190u, 16080u,                     10800u },
    /* Dual-core HEVC tile descriptor @ TILE4K_4795_BASE (0x06A12254): 1536+1344 x 1920 */
    { 0x06A12254u, 0x003C0002u,                0x00300002u },
    { 0x06A12298u, 0x00110011u,                0x000F000Fu },
    { 0x06A1229Cu, 17u,                        15u },
    { 0x06A1232Cu, 1920u,                      1536u },
    { 0x06A12330u, 2160u,                      1920u },
    { 0x06A12334u, 3840u,                      2880u },
    { 0x06A12338u, 2160u,                      1920u },
    { 0x06A1234Cu, 1920u,                      1536u },
    { 0x06A12354u, 1920u,                      1344u },
    { 0x06A12358u, 2160u,                      1920u },
    { 0x06A1235Cu, 3840u,                      2880u },
    { 0x06A12360u, 2160u,                      1920u },
    { 0x06A123B4u, 1920u,                      1536u },
    { 0x06A123B8u, 2160u,                      1920u },
    { 0x06A123BCu, 1920u,                      1344u },
    { 0x06A123C0u, 2160u,                      1920u },
};

/* 59.94p NTSC (0x008B): HEVC encoder desc + dual-core tiles (21 x u32) */
static const VpPatchU32 k_og60_u32[] = {
    { 0x06A08840u, 4096u,                      2880u },
    { 0x06A08844u, 2160u,                      1920u },
    { 0x06A08874u, 67u,                        60u },
    { 0x06A0887Cu, 68u,                        60u },
    { 0x06A08880u, 17152u,                     10800u },
    { 0x06A10454u, 0x00400002u,                0x00300002u },
    { 0x06A10498u, 0x00110011u,                0x000F000Fu },
    { 0x06A1049Cu, 17u,                        15u },
    { 0x06A1052Cu, 2048u,                      1536u },
    { 0x06A10530u, 2160u,                      1920u },
    { 0x06A10534u, 4096u,                      2880u },
    { 0x06A10538u, 2160u,                      1920u },
    { 0x06A1054Cu, 2048u,                      1536u },
    { 0x06A10554u, 2048u,                      1344u },
    { 0x06A10558u, 2160u,                      1920u },
    { 0x06A1055Cu, 4096u,                      2880u },
    { 0x06A10560u, 2160u,                      1920u },
    { 0x06A105B4u, 2048u,                      1536u },
    { 0x06A105B8u, 2160u,                      1920u },
    { 0x06A105BCu, 2048u,                      1344u },
    { 0x06A105C0u, 2160u,                      1920u },
};

/* 50.00p PAL (0x008C): in-place 0x06FBA21C TG timing + HEVC desc + tiles (25 x u32, 1 x u16) */
static const VpPatchU32 k_og50_u32[] = {
    { 0x06FBA4B4u, 0x020D020Du,                0x021C021Cu },
    { 0x06FBA4B8u, 2574u,                      3000u },
    { 0x06FBA36Cu, 60u,                        50u },
    { 0x06FBA390u, 1287u,                      1500u },
    { 0x06A088B4u, 4096u,                      2880u },
    { 0x06A088B8u, 2160u,                      1920u },
    { 0x06A088E8u, 67u,                        60u },
    { 0x06A088F0u, 68u,                        60u },
    { 0x06A088F4u, 17152u,                     10800u },
    { 0x06A105D4u, 0x00400002u,                0x00300002u },
    { 0x06A10618u, 0x00110011u,                0x000F000Fu },
    { 0x06A1061Cu, 17u,                        15u },
    { 0x06A106ACu, 2048u,                      1536u },
    { 0x06A106B0u, 2160u,                      1920u },
    { 0x06A106B4u, 4096u,                      2880u },
    { 0x06A106B8u, 2160u,                      1920u },
    { 0x06A106CCu, 2048u,                      1536u },
    { 0x06A106D4u, 2048u,                      1344u },
    { 0x06A106D8u, 2160u,                      1920u },
    { 0x06A106DCu, 4096u,                      2880u },
    { 0x06A106E0u, 2160u,                      1920u },
    { 0x06A10734u, 2048u,                      1536u },
    { 0x06A10738u, 2160u,                      1920u },
    { 0x06A1073Cu, 2048u,                      1344u },
    { 0x06A10740u, 2160u,                      1920u },
};

static const VpPatchU16 k_og50_u16[] = {
    { 0x06FC0360u, 5994u, 5000u },
};

/* ========================= Naked Thumb-2 Runtime Detour Stubs =========================
 * Each stub preserves EVERY register & APSR flag required by its exact MC801 V2.90
 * mid-function site and jumps back via 4B-aligned `ldr.w pc, [pc, #0]; .word resume|1`
 * (position-independent, zero register/flag clobber, zero ARM BLX).
 */

/* Helper: returns active 3K OG QID (0x9D / 0x8B / 0x8C) if enabled in s_og3k_mask, else 0.
 * Clobbers ONLY r0 and APSR; preserves r1..r12, sp, lr. */
static __attribute__((naked, noinline, used)) uint32_t vp_og3k_eff_qid(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r1, r2}\n\t"
        "ldr   r2, 1f\n\t"
        "ldr   r2, [r2]\n\t"
        "cbz   r2, 8f\n\t"
        "ldr   r0, 2f\n\t"          /* 0x08CC59E6: HDMI RAW override flag */
        "ldrb  r0, [r0]\n\t"
        "cmp   r0, #1\n\t"
        "bne   3f\n\t"
        "ldr   r0, 4f\n\t"          /* 0x08CC5A06: override QID */
        "b     5f\n\t"
        "3:\n\t"
        "ldr   r0, 6f\n\t"          /* 0x08CC4B76: active Rec Format (6 == MOV) */
        "ldrb  r0, [r0]\n\t"
        "cmp   r0, #6\n\t"
        "bne   8f\n\t"
        "ldr   r0, 7f\n\t"          /* 0x08CC553A: active MOV QID */
        "5:\n\t"
        "ldrh  r0, [r0]\n\t"
        "lsls  r0, r0, #17\n\t"
        "lsrs  r0, r0, #17\n\t"     /* mask & 0x7FFF */
        "cmp   r0, #0x9D\n\t"
        "bne   9f\n\t"
        "tst   r2, #1\n\t"
        "bne   12f\n\t"
        "b     8f\n\t"
        "9:\n\t"
        "cmp   r0, #0x8B\n\t"
        "bne   10f\n\t"
        "tst   r2, #2\n\t"
        "bne   12f\n\t"
        "b     8f\n\t"
        "10:\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   8f\n\t"
        "tst   r2, #4\n\t"
        "bne   12f\n\t"
        "8:\n\t"
        "movs  r0, #0\n\t"
        "12:\n\t"
        "pop   {r1, r2}\n\t"
        "bx    lr\n\t"
        ".balign 4\n\t"
        "1: .word s_og3k_mask\n\t"
        "2: .word 0x08CC59E6\n\t"
        "4: .word 0x08CC5A06\n\t"
        "6: .word 0x08CC4B76\n\t"
        "7: .word 0x08CC553A\n\t"
    );
}

/* 1. hook_lut @ 0x0649F870: maps sensor mode LUT 0x12 -> 0x07 (2x2 full-sensor binned) */
static __attribute__((naked, noinline)) void vp_og3k_stub_lut(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "ldr   r1, 1f\n\t"
        "ldr.w r0, [r1, r0, lsl #2]\n\t"
        "cmp   r0, #0x12\n\t"
        "bne   2f\n\t"
        "push  {r0, lr}\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "mov   r1, r0\n\t"
        "pop   {r0, lr}\n\t"
        "cbz   r1, 2f\n\t"
        "movs  r0, #0x07\n\t"
        "2:\n\t"
        "bx    lr\n\t"
        ".balign 4\n\t"
        "1: .word 0x06FB0820\n\t"
    );
}

/* 2. hook_w2 @ 0x0649E096: remaps DIR1 w2 standby/rec keys -> binned 0x2E/0x2C/0x2D */
static __attribute__((naked, noinline)) void vp_og3k_stub_w2(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "ldr   r0, [r1, r0]\n\t"
        "mov   r2, r0\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x9D\n\t"
        "bne   1f\n\t"
        "cmp   r2, #0x22\n\t"
        "beq   4f\n\t"
        "cmp   r2, #0x42\n\t"
        "bne   9f\n\t"
        "4:\n\t"
        "movs  r2, #0x2E\n\t"
        "b     9f\n\t"
        "1:\n\t"
        "cmp   r0, #0x8B\n\t"
        "bne   2f\n\t"
        "cmp   r2, #0x20\n\t"
        "beq   5f\n\t"
        "cmp   r2, #0x40\n\t"
        "bne   9f\n\t"
        "5:\n\t"
        "movs  r2, #0x2C\n\t"
        "b     9f\n\t"
        "2:\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   9f\n\t"
        "cmp   r2, #0x21\n\t"
        "beq   6f\n\t"
        "cmp   r2, #0x41\n\t"
        "bne   9f\n\t"
        "6:\n\t"
        "movs  r2, #0x2D\n\t"
        "9:\n\t"
        "mov   r0, r2\n\t"
        "pop   {r3, r4, r5, pc}\n\t"
    );
}

/* 3. hook_59k_crop @ 0x0653D240 -> 0x0653D244 (ldrd r0, r1, [r5, #0x118]) */
static __attribute__((naked, noinline)) void vp_og3k_stub_crop1(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "ldrd  r0, r1, [r5, #0x118]\n\t"
        "push  {r2, r3, lr}\n\t"
        "push  {r0}\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "mov   r2, r0\n\t"
        "pop   {r0}\n\t"
        "cmp   r2, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r3, #3984\n\t"
        "cmp   r0, r3\n\t"
        "bne   3f\n\t"
        "movw  r3, #2240\n\t"
        "cmp   r1, r3\n\t"
        "bne   3f\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "cmp   r2, #0x8B\n\t"
        "beq   4f\n\t"
        "cmp   r2, #0x8C\n\t"
        "bne   3f\n\t"
        "4:\n\t"
        "movw  r3, #4128\n\t"
        "cmp   r0, r3\n\t"
        "bne   3f\n\t"
        "movw  r3, #2176\n\t"
        "cmp   r1, r3\n\t"
        "bne   3f\n\t"
        "2:\n\t"
        "movw  r0, #6000\n\t"
        "movw  r1, #4000\n\t"
        "3:\n\t"
        "pop.w {r2, r3, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653D245\n\t"
    );
}

/* 4. hook_59k_crop2 @ 0x0653DB7C -> 0x0653DB80 (ldrd r1, r0, [r0, #0x118]; r1=w, r0=h) */
static __attribute__((naked, noinline)) void vp_og3k_stub_crop2(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "ldrd  r1, r0, [r0, #0x118]\n\t"
        "push  {r2, r3, lr}\n\t"
        "push  {r0}\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "mov   r2, r0\n\t"
        "pop   {r0}\n\t"
        "cmp   r2, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r3, #3984\n\t"
        "cmp   r1, r3\n\t"
        "bne   3f\n\t"
        "movw  r3, #2240\n\t"
        "cmp   r0, r3\n\t"
        "bne   3f\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "cmp   r2, #0x8B\n\t"
        "beq   4f\n\t"
        "cmp   r2, #0x8C\n\t"
        "bne   3f\n\t"
        "4:\n\t"
        "movw  r3, #4128\n\t"
        "cmp   r1, r3\n\t"
        "bne   3f\n\t"
        "movw  r3, #2176\n\t"
        "cmp   r0, r3\n\t"
        "bne   3f\n\t"
        "2:\n\t"
        "movw  r1, #6000\n\t"
        "movw  r0, #4000\n\t"
        "3:\n\t"
        "pop.w {r2, r3, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653DB81\n\t"
    );
}

/* 5. hook_59k_crop3 @ 0x0653D6D0 -> 0x0653D6D4 (strd r0, r1, [r5]) */
static __attribute__((naked, noinline)) void vp_og3k_stub_crop3(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r2, r3, lr}\n\t"
        "push  {r0}\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "mov   r2, r0\n\t"
        "pop   {r0}\n\t"
        "cmp   r2, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r3, #3984\n\t"
        "cmp   r0, r3\n\t"
        "bne   3f\n\t"
        "movw  r3, #2240\n\t"
        "cmp   r1, r3\n\t"
        "bne   3f\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "cmp   r2, #0x8B\n\t"
        "beq   4f\n\t"
        "cmp   r2, #0x8C\n\t"
        "bne   3f\n\t"
        "4:\n\t"
        "movw  r3, #4128\n\t"
        "cmp   r0, r3\n\t"
        "bne   3f\n\t"
        "movw  r3, #2176\n\t"
        "cmp   r1, r3\n\t"
        "bne   3f\n\t"
        "2:\n\t"
        "movw  r0, #6000\n\t"
        "movw  r1, #4000\n\t"
        "3:\n\t"
        "pop.w {r2, r3, lr}\n\t"
        "strd  r0, r1, [r5]\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653D6D5\n\t"
    );
}

/* 6. hook_ff3k_crop @ 0x0653D644 -> 0x0653D64C (48p: movw r1,#3984; movw r0,#2240) */
static __attribute__((naked, noinline)) void vp_og3k_stub_ff3k_crop(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r2, lr}\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r1, #6000\n\t"
        "movw  r0, #4000\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "movw  r1, #3984\n\t"
        "movw  r0, #2240\n\t"
        "2:\n\t"
        "pop.w {r2, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653D64D\n\t"
    );
}

/* 7. hook_c4k_crop @ 0x0653D232 -> 0x0653D23E (60p/50p: [r4]=4128/6000, [r4,#4]=2176/4000) */
static __attribute__((naked, noinline)) void vp_og3k_stub_c4k_crop(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r1, lr}\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "pop.w {r1, lr}\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "movw  r0, #6000\n\t"
        "str   r0, [r4]\n\t"
        "movw  r0, #4000\n\t"
        "str   r0, [r4, #4]\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r0, #4128\n\t"
        "str   r0, [r4]\n\t"
        "movw  r0, #2176\n\t"
        "str   r0, [r4, #4]\n\t"
        "3:\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653D23F\n\t"
    );
}

/* 8. hook_c4k_crop_h @ 0x0653D5E8 -> 0x0653D5EC (60p/50p: movw r2,#3168 -> #4000, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_c4k_crop_h(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "movw  r2, #4000\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r2, #3168\n\t"
        "3:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r0, r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653D5ED\n\t"
    );
}

/* 9. hook_c4k_w2ae @ 0x0653D2AE -> 0x0653D2B2 (60p/50p: movw r6,#4096 -> #2880, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_c4k_w2ae(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "movw  r6, #2880\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r6, #4096\n\t"
        "3:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r0, r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653D2B3\n\t"
    );
}

/* 10. hook_c4k_lvh @ 0x0653D95E -> 0x0653D962 (60p/50p: movw r4,#1088 -> mov r4,r7) */
static __attribute__((naked, noinline)) void vp_og3k_stub_c4k_lvh(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, lr}\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "mov   r4, r7\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r4, #1088\n\t"
        "3:\n\t"
        "pop.w {r0, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0653D963\n\t"
    );
}

/* 11. hook_s3_h @ 0x0656E026 -> 0x0656E02A (shared: movw r7,#2160 -> #1920, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_s3_h(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cbz   r0, 1f\n\t"
        "movw  r7, #1920\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "movw  r7, #2160\n\t"
        "2:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r0, r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0656E02B\n\t"
    );
}

/* 12. hook_s3_w @ 0x0656E02C -> 0x0656E030 (48p: movw r0,#3840 -> #2880, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_s3_w(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r0, #2880\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "movw  r0, #3840\n\t"
        "2:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0656E031\n\t"
    );
}

/* 13. hook_s3_c4k_w @ 0x0656E05E -> 0x0656E062 (60p/50p: movw r0,#4096 -> #2880, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_s3_c4k_w(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "movw  r0, #2880\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r0, #4096\n\t"
        "3:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x0656E063\n\t"
    );
}

/* 14. hook_s4_h @ 0x066DF866 -> 0x066DF86A (shared: movw r10,#2160 -> #1920, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_s4_h(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cbz   r0, 1f\n\t"
        "movw  r10, #1920\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "movw  r10, #2160\n\t"
        "2:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r0, r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x066DF86B\n\t"
    );
}

/* 15. hook_s4_w @ 0x066DF8E6 -> 0x066DF8EA (48p: movw r0,#3840 -> #2880, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_s4_w(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r0, #2880\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "movw  r0, #3840\n\t"
        "2:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x066DF8EB\n\t"
    );
}

/* 16. hook_s4_c4k_w @ 0x066DF93E -> 0x066DF942 (60p/50p: movw r0,#4096 -> #2880, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_s4_c4k_w(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "movw  r0, #2880\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r0, #4096\n\t"
        "3:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x066DF943\n\t"
    );
}

/* 17. hook_sel_wh @ 0x06794EB0 -> 0x06794EB8 (shared: r4=3840/2880, r11=2160/1920, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_sel_wh(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "movw  r4, #3840\n\t"
        "movw  r11, #2160\n\t"
        "cmp   r0, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r4, #2880\n\t"
        "movw  r11, #1920\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   3f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "3:\n\t"
        "movw  r11, #1920\n\t"
        "2:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r0, r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x06794EB9\n\t"
    );
}

/* 18. hook_sel_c4k_w @ 0x06794F36 -> 0x06794F3A (60p/50p: movw r4,#4096 -> #2880, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_sel_c4k_w(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "movw  r4, #2880\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r4, #4096\n\t"
        "3:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r0, r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x06794F3B\n\t"
    );
}

/* 19. hook_vcl_wh @ 0x077C1820 -> 0x077C1828 (07_postboot3: r2=1080/960, r6=1920/1440, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_vcl_wh(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r1, lr}\n\t"
        "mrs   r1, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "movw  r2, #1080\n\t"
        "movw  r6, #1920\n\t"
        "cmp   r0, #0x9D\n\t"
        "bne   1f\n\t"
        "movw  r2, #960\n\t"
        "movw  r6, #1440\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   3f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "3:\n\t"
        "movw  r2, #960\n\t"
        "2:\n\t"
        "msr   apsr_nzcvq, r1\n\t"
        "pop.w {r0, r1, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x077C1829\n\t"
    );
}

/* 20. hook_vcl_c4k_w @ 0x077C20E4 -> 0x077C20E8 (07_postboot3: movw r1,#4096 -> #2880, keep APSR) */
static __attribute__((naked, noinline)) void vp_og3k_stub_vcl_c4k_w(void) {
    __asm__ volatile(
        ".syntax unified\n\t"
        "push  {r0, r2, lr}\n\t"
        "mrs   r2, apsr\n\t"
        "bl    vp_og3k_eff_qid\n\t"
        "cmp   r0, #0x8B\n\t"
        "beq   1f\n\t"
        "cmp   r0, #0x8C\n\t"
        "bne   2f\n\t"
        "1:\n\t"
        "movw  r1, #2880\n\t"
        "b     3f\n\t"
        "2:\n\t"
        "movw  r1, #4096\n\t"
        "3:\n\t"
        "msr   apsr_nzcvq, r2\n\t"
        "pop.w {r0, r2, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x077C20E9\n\t"
    );
}

static const VpOg3kDetour k_og3k_detours[] = {
    /* Shared 03_program sites (active whenever any 3K Open Gate mode is enabled) */
    { 0x0649F870u, 0x4916u, 0xF851u, (void *)vp_og3k_stub_lut,       VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    { 0x0649E096u, 0x5808u, 0xBD38u, (void *)vp_og3k_stub_w2,        VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    { 0x0653D240u, 0xE9D5u, 0x0146u, (void *)vp_og3k_stub_crop1,     VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    { 0x0653DB7Cu, 0xE9D0u, 0x1046u, (void *)vp_og3k_stub_crop2,     VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    { 0x0653D6D0u, 0xE9C5u, 0x0100u, (void *)vp_og3k_stub_crop3,     VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    { 0x0656E026u, 0xF640u, 0x0770u, (void *)vp_og3k_stub_s3_h,      VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    { 0x066DF866u, 0xF640u, 0x0A70u, (void *)vp_og3k_stub_s4_h,      VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    { 0x06794EB0u, 0xF640u, 0x7400u, (void *)vp_og3k_stub_sel_wh,    VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 0u },
    /* 48.00p-only 03_program sites */
    { 0x0653D644u, 0xF640u, 0x7190u, (void *)vp_og3k_stub_ff3k_crop, VP_OG3K_BIT_48,                   0u },
    { 0x0656E02Cu, 0xF640u, 0x7000u, (void *)vp_og3k_stub_s3_w,      VP_OG3K_BIT_48,                   0u },
    { 0x066DF8E6u, 0xF640u, 0x7000u, (void *)vp_og3k_stub_s4_w,      VP_OG3K_BIT_48,                   0u },
    /* 59.94p / 50.00p C4K-slot 03_program sites */
    { 0x0653D232u, 0xF241u, 0x0020u, (void *)vp_og3k_stub_c4k_crop,  VP_OG3K_BIT_C4K,                  0u },
    { 0x0653D5E8u, 0xF640u, 0x4260u, (void *)vp_og3k_stub_c4k_crop_h,VP_OG3K_BIT_C4K,                  0u },
    { 0x0653D2AEu, 0xF241u, 0x0600u, (void *)vp_og3k_stub_c4k_w2ae,  VP_OG3K_BIT_C4K,                  0u },
    { 0x0653D95Eu, 0xF240u, 0x4440u, (void *)vp_og3k_stub_c4k_lvh,   VP_OG3K_BIT_C4K,                  0u },
    { 0x0656E05Eu, 0xF241u, 0x0000u, (void *)vp_og3k_stub_s3_c4k_w,  VP_OG3K_BIT_C4K,                  0u },
    { 0x066DF93Eu, 0xF241u, 0x0000u, (void *)vp_og3k_stub_s4_c4k_w,  VP_OG3K_BIT_C4K,                  0u },
    { 0x06794F36u, 0xF241u, 0x0400u, (void *)vp_og3k_stub_sel_c4k_w, VP_OG3K_BIT_C4K,                  0u },
    /* 07_postboot3 VCL sites (verified + self-healed on lazy load/reload) */
    { 0x077C1820u, 0xF240u, 0x4238u, (void *)vp_og3k_stub_vcl_wh,    VP_OG3K_BIT_48 | VP_OG3K_BIT_C4K, 1u },
    { 0x077C20E4u, 0xF241u, 0x0100u, (void *)vp_og3k_stub_vcl_c4k_w, VP_OG3K_BIT_C4K,                  1u },
};

/* ========================= LiveView Aspect Inline Hook (0x0679FA9A) ========================= */

static uint32_t vp_hook_lv_aspect(uint32_t a0, uint32_t aspect, uint32_t a2) {
    vp_cb_enter();
    orig_lv_aspect_fn next_fn = s_next_lv;
    if (s_og3k_mask != 0u &&
        ((s5_mmio_rd16(VP_ADDR_LV_UI_STATE) >> 12u) == 1u) &&
        (aspect == 0x00090010u || aspect == 0x00870100u) &&
        vp_og3k_eff_qid() != 0u) {
        aspect = 0x00020003u; /* 3:2 full-sensor Open Gate live view */
    }
    uint32_t ret = next_fn ? next_fn(a0, aspect, a2) : 0u;
    vp_cb_leave();
    return ret;
}

/* ========================= Low-Level Patch & Encoding Helpers ========================= */

static int vp_og3k_encode_bw(uint32_t pc, uint32_t target, uint16_t *out_hw1, uint16_t *out_hw2) {
    int32_t diff = (int32_t)((target & ~1u) - (pc + 4u));
    if (diff < -16777216 || diff > 16777214 || (((uint32_t)diff & 1u) != 0u))
        return 0;
    uint32_t S     = ((uint32_t)diff >> 24u) & 1u;
    uint32_t I1    = ((uint32_t)diff >> 23u) & 1u;
    uint32_t I2    = ((uint32_t)diff >> 22u) & 1u;
    uint32_t imm10 = ((uint32_t)diff >> 12u) & 0x3FFu;
    uint32_t imm11 = ((uint32_t)diff >> 1u)  & 0x7FFu;
    uint32_t J1    = ((~I1) ^ S) & 1u;
    uint32_t J2    = ((~I2) ^ S) & 1u;
    *out_hw1 = (uint16_t)(0xF000u | (S << 10u) | imm10);
    *out_hw2 = (uint16_t)(0x9000u | (J1 << 13u) | (J2 << 11u) | imm11);
    return 1;
}

static void vp_og3k_write_u16(uint32_t va, uint16_t val, int sync_icache) {
    volatile uint16_t *p = (volatile uint16_t *)(uintptr_t)va;
    if (*p == val)
        return;
    *p = val;
    s5_dmb_sy();
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va & ~3u, 4u);
    if (sync_icache && s_api && s_api->icache_sync_smp)
        s_api->icache_sync_smp(va & ~3u, 4u);
}

static void vp_og3k_write_insn4(uint32_t va, uint16_t hw1, uint16_t hw2) {
    if ((va & 3u) == 0u) {
        volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)va;
        uint32_t packed = ((uint32_t)hw2 << 16u) | (uint32_t)hw1;
        if (*w == packed)
            return;
        *w = packed;
    } else {
        volatile uint16_t *h = (volatile uint16_t *)(uintptr_t)va;
        if (h[0] == hw1 && h[1] == hw2)
            return;
        uint32_t cpsr = 0u;
        __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr) :: "memory");
        h[0] = hw1;
        h[1] = hw2;
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        if ((cpsr & 0x80u) == 0u)
            __asm__ volatile("cpsie i" ::: "memory");
    }
    s5_dmb_sy();
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va & ~3u, 8u);
    if (s_api && s_api->icache_sync_smp)
        s_api->icache_sync_smp(va & ~3u, 8u);
}

/* ========================= Persistent Table Prefill (DIR1 + TG48) ========================= */

static uint32_t vp_og3k_persist_crc(const VpOg3kPersistTables *tbl) {
    const uint8_t *p = (const uint8_t *)&tbl->ready;
    uint32_t len = (uint32_t)(sizeof(VpOg3kPersistTables) - offsetof(VpOg3kPersistTables, ready));
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b)
            crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static int vp_og3k_persist_is_valid(const VpOg3kPersistTables *tbl) {
    if (tbl->magic != VP_OG3K_PERSIST_MAGIC ||
        tbl->version != VP_OG3K_PERSIST_VERSION ||
        tbl->ready != 1u)
        return 0;
    return (vp_og3k_persist_crc(tbl) == tbl->crc32) ? 1 : 0;
}

static int vp_og3k_prefill_persist(void) {
    VpOg3kPersistTables *tbl = (VpOg3kPersistTables *)(uintptr_t)VP_OG3K_PERSIST_VA;
    if (vp_og3k_persist_is_valid(tbl))
        return 1;

    /* Verify stock sources before copying */
    const volatile uint32_t *src_dir1 = (const volatile uint32_t *)(uintptr_t)VP_OG3K_STOCK_DIR1_VA;
    const volatile uint32_t *src_tg   = (const volatile uint32_t *)(uintptr_t)VP_OG3K_STOCK_TG_BASE_VA;
    if (src_dir1[0] != 41u || src_dir1[1] != 0x11u)
        return 0;
    if (src_tg[0x2B0u / 4u] != VP_OG3K_STOCK_TG_BASE_VA)
        return 0;

    tbl->magic = 0u;
    tbl->ready = 0u;
    s5_dmb_sy();

    for (uint32_t i = 0u; i < 12u; ++i)
        tbl->reserved[i] = 0u;
    for (uint32_t i = 0u; i < 3u; ++i)
        tbl->dir1_pad[i] = 0u;
    for (uint32_t i = 0u; i < 13u; ++i)
        tbl->tg48_pad[i] = 0u;

    /* 1. Copy 39 stock DIR1 entries (39 * 5 u32) + append 2 extra 48p entries (keys 0x62, 0x92) */
    for (uint32_t i = 0u; i < VP_OG3K_STOCK_DIR1_CNT; ++i) {
        for (uint32_t j = 0u; j < 5u; ++j)
            tbl->dir1_tbl[i][j] = src_dir1[i * 5u + j];
    }
    tbl->dir1_tbl[39][0] = 0x00000062u;
    tbl->dir1_tbl[39][1] = 0x00000011u;
    tbl->dir1_tbl[39][2] = 0x00000022u;
    tbl->dir1_tbl[39][3] = 0x00000030u;
    tbl->dir1_tbl[39][4] = 0x08AABE9Fu;

    tbl->dir1_tbl[40][0] = 0x00000092u;
    tbl->dir1_tbl[40][1] = 0x00000011u;
    tbl->dir1_tbl[40][2] = 0x00000042u;
    tbl->dir1_tbl[40][3] = 0x00000030u;
    tbl->dir1_tbl[40][4] = 0x08AABF65u;

    /* 2. Clone 0x2CC-byte 2x2-binned TG timing struct & configure for 48.00p */
    for (uint32_t i = 0u; i < (VP_OG3K_STOCK_TG_SIZE / 4u); ++i)
        tbl->tg48_tbl[i] = src_tg[i];
    tbl->tg48_tbl[0x150u / 4u] = 0x00000030u; /* 48 fps */
    tbl->tg48_tbl[0x174u / 4u] = 0x00000546u; /* 1350 */
    tbl->tg48_tbl[0x298u / 4u] = 0x02710271u; /* 625 | (625 << 16) */
    tbl->tg48_tbl[0x29Cu / 4u] = 0x00000A8Cu; /* 2700 */
    tbl->tg48_tbl[0x2B0u / 4u] = VP_OG3K_TG48_VA; /* self-pointer */

    tbl->version = VP_OG3K_PERSIST_VERSION;
    tbl->ready   = 1u;
    tbl->crc32   = vp_og3k_persist_crc(tbl);
    s5_dmb_sy();
    tbl->magic   = VP_OG3K_PERSIST_MAGIC;
    s5_dmb_sy();
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean(VP_OG3K_PERSIST_VA, (uint32_t)sizeof(VpOg3kPersistTables));
    s5_dmb_sy();
    return 1;
}

/* ========================= Anchor Verification (03_program / PB1 / PB3) ========================= */

static int vp_og3k_check_u32_tbl(const VpPatchU32 *tbl, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t cur = s5_mmio_rd32(tbl[i].addr);
        if (cur != tbl[i].stock_val && cur != tbl[i].patch_val)
            return 0;
    }
    return 1;
}

static int vp_og3k_check_u16_tbl(const VpPatchU16 *tbl, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        uint16_t cur = s5_mmio_rd16(tbl[i].addr);
        if (cur != tbl[i].stock_val && cur != tbl[i].patch_val)
            return 0;
    }
    return 1;
}

static int vp_og3k_check_detour_site(const VpOg3kDetour *d) {
    uint16_t cur1 = s5_mmio_rd16(d->addr);
    uint16_t cur2 = s5_mmio_rd16(d->addr + 2u);
    if (cur1 == d->stock_hw1 && cur2 == d->stock_hw2)
        return 1;
    uint16_t bw1 = 0u, bw2 = 0u;
    if (vp_og3k_encode_bw(d->addr, (uint32_t)(uintptr_t)d->stub_fn, &bw1, &bw2) &&
        cur1 == bw1 && cur2 == bw2)
        return 1;
    return 0;
}

static int vp_og3k_verify_p3_anchors(void) {
    /* Verify DIR1 ptr/cnt and TG48 mode/ptr anchors (managed with strict SMP ordering) */
    uint32_t d1_ptr = s5_mmio_rd32(0x06FB0778u);
    uint32_t d1_cnt = s5_mmio_rd32(0x06FB077Cu);
    uint32_t tg_mod = s5_mmio_rd32(0x06FC0488u);
    uint32_t tg_ptr = s5_mmio_rd32(0x06FC0490u);
    if ((d1_ptr != VP_OG3K_STOCK_DIR1_VA && d1_ptr != VP_OG3K_DIR1_VA) ||
        (d1_cnt != VP_OG3K_STOCK_DIR1_CNT && d1_cnt != VP_OG3K_NEW_DIR1_CNT) ||
        (tg_mod != 0x0000000Eu && tg_mod != 0x00000007u) ||
        (tg_ptr != VP_OG3K_STOCK_TG48_ENTRY_VA && tg_ptr != VP_OG3K_TG48_ENTRY_VA))
        return 0;
    if (!vp_og3k_check_u16_tbl(k_og48_u16, (uint32_t)(sizeof(k_og48_u16) / sizeof(k_og48_u16[0]))))
        return 0;
    if (!vp_og3k_check_u32_tbl(k_og48_u32, (uint32_t)(sizeof(k_og48_u32) / sizeof(k_og48_u32[0]))))
        return 0;
    if (!vp_og3k_check_u32_tbl(k_og60_u32, (uint32_t)(sizeof(k_og60_u32) / sizeof(k_og60_u32[0]))))
        return 0;
    if (!vp_og3k_check_u32_tbl(k_og50_u32, (uint32_t)(sizeof(k_og50_u32) / sizeof(k_og50_u32[0]))))
        return 0;
    if (!vp_og3k_check_u16_tbl(k_og50_u16, (uint32_t)(sizeof(k_og50_u16) / sizeof(k_og50_u16[0]))))
        return 0;

    uint32_t nd = (uint32_t)(sizeof(k_og3k_detours) / sizeof(k_og3k_detours[0]));
    for (uint32_t i = 0u; i < nd; ++i) {
        if (k_og3k_detours[i].is_pb3)
            continue;
        if (!vp_og3k_check_detour_site(&k_og3k_detours[i]))
            return 0;
        /* Also ensure B.W range is reachable from site to our plugin arena */
        uint16_t bw1 = 0u, bw2 = 0u;
        if (!vp_og3k_encode_bw(k_og3k_detours[i].addr,
                               (uint32_t)(uintptr_t)k_og3k_detours[i].stub_fn, &bw1, &bw2))
            return 0;
    }
    return 1;
}

static int vp_og3k_verify_pb3_anchors(void) {
    uint16_t fps = s5_mmio_rd16(VP_OG3K_PB3_FPS_ADMIT_VA);
    if (fps != VP_OG3K_PB3_FPS_STOCK && fps != VP_OG3K_PB3_FPS_PATCH)
        return 0;
    uint32_t nd = (uint32_t)(sizeof(k_og3k_detours) / sizeof(k_og3k_detours[0]));
    for (uint32_t i = 0u; i < nd; ++i) {
        if (!k_og3k_detours[i].is_pb3)
            continue;
        if (!vp_og3k_check_detour_site(&k_og3k_detours[i]))
            return 0;
        uint16_t bw1 = 0u, bw2 = 0u;
        if (!vp_og3k_encode_bw(k_og3k_detours[i].addr,
                               (uint32_t)(uintptr_t)k_og3k_detours[i].stub_fn, &bw1, &bw2))
            return 0;
    }
    return 1;
}

static int vp_og3k_t4_matches(uint32_t va, const char *s1, const char *s2) {
    int m1 = 1, m2 = 1;
    for (uint32_t i = 0u; i < 24u; ++i) {
        uint16_t c = s5_mmio_rd16(va + i * 2u);
        if (m1) {
            uint16_t e1 = (uint16_t)(uint8_t)s1[i];
            if (c != e1) m1 = 0;
            else if (e1 == 0u) return 1;
        }
        if (m2) {
            uint16_t e2 = (uint16_t)(uint8_t)s2[i];
            if (c != e2) m2 = 0;
            else if (e2 == 0u) return 1;
        }
        if (!m1 && !m2)
            return 0;
    }
    return 0;
}

static void vp_og3k_t4_write(uint32_t va, const char *stock_s, const char *new_s, int apply) {
    if (!vp_og3k_t4_matches(va, stock_s, new_s))
        return;
    const char *src = apply ? new_s : stock_s;
    volatile uint16_t *dst = (volatile uint16_t *)(uintptr_t)va;
    int dirty = 0;
    for (uint32_t i = 0u; i < 24u; ++i) {
        uint16_t v = (uint16_t)(uint8_t)src[i];
        if (dst[i] != v) {
            dst[i] = v;
            dirty = 1;
        }
        if (v == 0u)
            break;
    }
    if (dirty) {
        s5_dmb_sy();
        if (s_api && s_api->dcache_clean_inv)
            s_api->dcache_clean_inv(va & ~3u, 52u);
    }
}

/* SMP-safe ordered update for DIR1 (ptr, cnt) and sensor entry 0x06FC0488 (mode, TG ptr):
 *   - Enable : publish 41-entry DIR1 ptr BEFORE raising cnt 39->41; publish TG48 ptr BEFORE mode 14->7.
 *   - Restore: lower cnt 41->39 BEFORE restoring 39-entry stock ptr; restore mode 7->14 BEFORE stock TG ptr. */
static void vp_og3k_apply_48_ptrs(int apply) {
    if (apply) {
        (void)vp_write_u32_verified(0x06FB0778u, VP_OG3K_DIR1_VA, 0);
        s5_dmb_sy();
        (void)vp_write_u32_verified(0x06FB077Cu, VP_OG3K_NEW_DIR1_CNT, 0);

        (void)vp_write_u32_verified(0x06FC0490u, VP_OG3K_TG48_ENTRY_VA, 0);
        s5_dmb_sy();
        (void)vp_write_u32_verified(0x06FC0488u, 0x00000007u, 0);
    } else {
        (void)vp_write_u32_verified(0x06FB077Cu, VP_OG3K_STOCK_DIR1_CNT, 0);
        s5_dmb_sy();
        (void)vp_write_u32_verified(0x06FB0778u, VP_OG3K_STOCK_DIR1_VA, 0);

        (void)vp_write_u32_verified(0x06FC0488u, 0x0000000Eu, 0);
        s5_dmb_sy();
        (void)vp_write_u32_verified(0x06FC0490u, VP_OG3K_STOCK_TG48_ENTRY_VA, 0);
    }
}

/* Atomic 4B-aligned code patch for FN_QID_SANITIZE NTSC FPS admit (0x066B7898..0x066B78A1)
 * followed by single SMP I-cache sync. */
static void vp_og3k_apply_fps_admit_code(int apply) {
    uint32_t w0 = apply ? ((0x40C1u << 16u) | 0x21BBu) : ((0x2803u << 16u) | 0xB138u);
    uint32_t w1 = apply ? ((0xD404u << 16u) | 0x07C9u) : ((0x2807u << 16u) | 0xD005u);
    uint16_t h4 = apply ? 0xBF00u : 0xD003u;
    volatile uint32_t *p32 = (volatile uint32_t *)(uintptr_t)0x066B7898u;
    volatile uint16_t *p16 = (volatile uint16_t *)(uintptr_t)0x066B78A0u;
    if (p32[0] == w0 && p32[1] == w1 && *p16 == h4)
        return;
    uint32_t cpsr = 0u;
    __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr) :: "memory");
    p32[0] = w0;
    p32[1] = w1;
    *p16   = h4;
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    if ((cpsr & 0x80u) == 0u)
        __asm__ volatile("cpsie i" ::: "memory");
    s5_dmb_sy();
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(0x066B7898u, 12u);
    if (s_api && s_api->icache_sync_smp)
        s_api->icache_sync_smp(0x066B7898u, 12u);
}

/* ========================= Apply / Restore / Self-Heal Engine ========================= */

static uint8_t vp_og3k_want_mask(int is_pal) {
    if (!vp_is_active() || !s_og3k_p3_anchors)
        return 0u;
    if (s_og3k_mode == VP_OG3K_OFF)
        return 0u;
    if (is_pal) {
        return (s_og3k_mode == VP_OG3K_60P50P || s_og3k_mode == VP_OG3K_ALL)
               ? (uint8_t)VP_OG3K_BIT_50 : 0u;
    }
    uint8_t m = 0u;
    if (s_og3k_mode == VP_OG3K_48P || s_og3k_mode == VP_OG3K_ALL)
        m |= (uint8_t)VP_OG3K_BIT_48;
    if (s_og3k_mode == VP_OG3K_60P50P || s_og3k_mode == VP_OG3K_ALL)
        m |= (uint8_t)VP_OG3K_BIT_60;
    return m;
}

static void vp_og3k_apply_u32_tbl(const VpPatchU32 *tbl, uint32_t n, int apply) {
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t target = apply ? tbl[i].patch_val : tbl[i].stock_val;
        uint32_t cur = s5_mmio_rd32(tbl[i].addr);
        if (cur == target)
            continue;
        if (cur != tbl[i].stock_val && cur != tbl[i].patch_val)
            continue;
        (void)vp_write_u32_verified(tbl[i].addr, target, 0);
    }
}

static void vp_og3k_apply_u16_tbl(const VpPatchU16 *tbl, uint32_t n, int apply, int sync_icache) {
    for (uint32_t i = 0u; i < n; ++i) {
        uint16_t target = apply ? tbl[i].patch_val : tbl[i].stock_val;
        uint16_t cur = s5_mmio_rd16(tbl[i].addr);
        if (cur == target)
            continue;
        if (cur != tbl[i].stock_val && cur != tbl[i].patch_val)
            continue;
        vp_og3k_write_u16(tbl[i].addr, target, sync_icache);
    }
}

static void vp_og3k_sync_pb1_t4(uint8_t mask) {
    static const char k_og48_stk[] = "3840x2160(16:9),47.95p";
    static const char k_og48_new[] = "2880x1920(3:2),48.00p";
    static const char k_og60_stk[] = "4096x2160(17:9),59.94p";
    static const char k_og60_new[] = "2880x1920(3:2),59.94p";
    static const char k_og50_stk[] = "4096x2160(17:9),50.00p";
    static const char k_og50_new[] = "2880x1920(3:2),50.00p";

    int ok48 = vp_og3k_t4_matches(VP_OG3K_T4_OG48_VA, k_og48_stk, k_og48_new);
    int ok60 = vp_og3k_t4_matches(VP_OG3K_T4_OG60_VA, k_og60_stk, k_og60_new);
    int ok50 = vp_og3k_t4_matches(VP_OG3K_T4_OG50_VA, k_og50_stk, k_og50_new);
    s_og3k_pb1_ok = (ok48 && ok60 && ok50) ? 1u : 0u;
    if (!s_og3k_pb1_ok) {
        s_og3k_pb1_applied = 0u;
        return;
    }

    vp_og3k_t4_write(VP_OG3K_T4_OG48_VA, k_og48_stk, k_og48_new, (mask & VP_OG3K_BIT_48) != 0u);
    vp_og3k_t4_write(VP_OG3K_T4_OG60_VA, k_og60_stk, k_og60_new, (mask & VP_OG3K_BIT_60) != 0u);
    vp_og3k_t4_write(VP_OG3K_T4_OG50_VA, k_og50_stk, k_og50_new, (mask & VP_OG3K_BIT_50) != 0u);
    s_og3k_pb1_applied = (mask != 0u) ? 1u : 0u;
}

static void vp_og3k_sync_pb3(uint8_t mask) {
    int pb3_ok = vp_og3k_verify_pb3_anchors();
    s_og3k_pb3_ok = (uint8_t)pb3_ok;
    if (!pb3_ok) {
        s_og3k_pb3_applied = 0u;
        return;
    }

    /* 1. PB3 FPS admit @ 0x078945EE (required for NTSC 48p) */
    uint16_t want_fps = (mask & VP_OG3K_BIT_48) ? VP_OG3K_PB3_FPS_PATCH : VP_OG3K_PB3_FPS_STOCK;
    vp_og3k_write_u16(VP_OG3K_PB3_FPS_ADMIT_VA, want_fps, 1);

    /* 2. PB3 VCL detours @ 0x077C1820 & 0x077C20E4 */
    uint32_t nd = (uint32_t)(sizeof(k_og3k_detours) / sizeof(k_og3k_detours[0]));
    uint8_t applied = 0u;
    for (uint32_t i = 0u; i < nd; ++i) {
        if (!k_og3k_detours[i].is_pb3)
            continue;
        if ((mask & k_og3k_detours[i].req_mask) != 0u) {
            uint16_t bw1 = 0u, bw2 = 0u;
            if (vp_og3k_encode_bw(k_og3k_detours[i].addr,
                                  (uint32_t)(uintptr_t)k_og3k_detours[i].stub_fn, &bw1, &bw2)) {
                vp_og3k_write_insn4(k_og3k_detours[i].addr, bw1, bw2);
                applied++;
            }
        } else {
            vp_og3k_write_insn4(k_og3k_detours[i].addr,
                                k_og3k_detours[i].stock_hw1, k_og3k_detours[i].stock_hw2);
        }
    }
    s_og3k_pb3_applied = applied;
}

static void vp_og3k_sync_state(int force_stock);

static void vp_og3k_heal_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    if (s_deinited || !s_committed || !s_og3k_p3_anchors || vp_is_recording())
        return;
    int is_pal = (vp_rd8(VP_ADDR_SYS_FREQ_PAL) == 1u) ? 1 : 0;
    uint8_t want = vp_og3k_want_mask(is_pal);

    /* Check frequency/mode divergence FIRST (even when want==0, e.g. NTSC 48p switched to PAL!) */
    if (want != s_og3k_active_mask) {
        vp_og3k_sync_state(0);
        return;
    }
    if (want == 0u)
        return;

    /* Check if 07_postboot3 reloaded back to stock while 3K Open Gate is armed */
    int need_pb3 = 0;
    if ((want & VP_OG3K_BIT_48) && s5_mmio_rd16(VP_OG3K_PB3_FPS_ADMIT_VA) == VP_OG3K_PB3_FPS_STOCK)
        need_pb3 = 1;
    if (s5_mmio_rd16(0x077C1820u) == 0xF240u && s5_mmio_rd16(0x077C1822u) == 0x4238u)
        need_pb3 = 1;
    if ((want & VP_OG3K_BIT_C4K) &&
        s5_mmio_rd16(0x077C20E4u) == 0xF241u && s5_mmio_rd16(0x077C20E6u) == 0x0100u)
        need_pb3 = 1;
    if (need_pb3 && vp_spin_lock(&s_vp_lock, 1024u)) {
        if (!vp_is_recording() && !s_deinited) {
            vp_og3k_sync_pb3(want);
            s_og3k_detours_on = (uint8_t)(s_og3k_p3_detours + s_og3k_pb3_applied);
        }
        vp_spin_unlock(&s_vp_lock);
    }

    /* Check if 05_postboot1 T4 strings reloaded back to stock (first char '3' or '4' instead of '2') */
    int need_pb1 = 0;
    if ((want & VP_OG3K_BIT_48) && s5_mmio_rd16(VP_OG3K_T4_OG48_VA) == (uint16_t)'3')
        need_pb1 = 1;
    if ((want & VP_OG3K_BIT_60) && s5_mmio_rd16(VP_OG3K_T4_OG60_VA) == (uint16_t)'4')
        need_pb1 = 1;
    if ((want & VP_OG3K_BIT_50) && s5_mmio_rd16(VP_OG3K_T4_OG50_VA) == (uint16_t)'4')
        need_pb1 = 1;
    if (need_pb1 && vp_spin_lock(&s_vp_lock, 1024u)) {
        if (!vp_is_recording() && !s_deinited)
            vp_og3k_sync_pb1_t4(want);
        vp_spin_unlock(&s_vp_lock);
    }
}

static void vp_og3k_update_heal_timer(uint8_t active_mask) {
    if (!s_api)
        return;
    if (active_mask != 0u && !s_deinited && s_committed) {
        if (s_og3k_heal_tmr == S5_SCHED_INVALID_HANDLE && s_api->sched_add_timer) {
            s_og3k_heal_tmr = s_api->sched_add_timer(200u, vp_og3k_heal_timer_cb, 0);
        }
    } else {
        if (s_og3k_heal_tmr != S5_SCHED_INVALID_HANDLE && s_api->sched_del_timer) {
            (void)s_api->sched_del_timer(s_og3k_heal_tmr);
            s_og3k_heal_tmr = S5_SCHED_INVALID_HANDLE;
        }
    }
}

/* force_stock: 0 = sync to active mode & sys freq, 1 = standby stock restore, 2 = unconditional teardown */
static void vp_og3k_sync_state(int force_stock) {
    if (!s_og3k_p3_anchors)
        return;
    int force_teardown = (force_stock >= 2) ? 1 : 0;
    if (!force_teardown && (s_deinited || !s_committed || vp_is_recording()))
        return;

    int is_pal = (vp_rd8(VP_ADDR_SYS_FREQ_PAL) == 1u) ? 1 : 0;
    uint8_t want = force_stock ? 0u : vp_og3k_want_mask(is_pal);

    /* Ensure persistent DIR1 + TG48 tables are valid BEFORE installing LV hook or detours */
    if ((want & VP_OG3K_BIT_48) != 0u && !vp_og3k_prefill_persist()) {
        want &= (uint8_t)~VP_OG3K_BIT_48;
    }

    /* Fast path: if 3K Open Gate was never enabled and want == 0, touch zero bytes */
    if (want == 0u && !s_og3k_ever_touched) {
        s_og3k_mask        = 0u;
        s_og3k_active_mask = 0u;
        s_og3k_p3_detours  = 0u;
        s_og3k_detours_on  = 0u;
        s_og3k_pb3_applied = 0u;
        s_og3k_pb1_applied = 0u;
        vp_og3k_update_heal_timer(0u);
        return;
    }

    if (!force_teardown && !vp_spin_lock(&s_vp_lock, 4096u))
        return;

    if (!force_teardown && (s_deinited || !s_committed || vp_is_recording())) {
        vp_spin_unlock(&s_vp_lock);
        return;
    }

    if (want != 0u)
        s_og3k_ever_touched = 1u;

    /* Publish mask before enabling detours (or zero mask before unpatching) */
    s_og3k_mask = (uint32_t)want;
    s5_dmb_sy();

    /* 1. Data & code table patches in 03_program (with SMP-safe ptr/cnt & atomic FPS admit ordering) */
    int want_48 = ((want & VP_OG3K_BIT_48) != 0u) ? 1 : 0;
    int want_60 = ((want & VP_OG3K_BIT_60) != 0u) ? 1 : 0;
    int want_50 = ((want & VP_OG3K_BIT_50) != 0u) ? 1 : 0;

    vp_og3k_apply_fps_admit_code(want_48);
    vp_og3k_apply_u16_tbl(&k_og48_u16[5],
                          (uint32_t)(sizeof(k_og48_u16) / sizeof(k_og48_u16[0])) - 5u, want_48, 1);
    vp_og3k_apply_48_ptrs(want_48);
    vp_og3k_apply_u32_tbl(k_og48_u32, (uint32_t)(sizeof(k_og48_u32) / sizeof(k_og48_u32[0])), want_48);
    vp_og3k_apply_u32_tbl(k_og60_u32, (uint32_t)(sizeof(k_og60_u32) / sizeof(k_og60_u32[0])), want_60);
    vp_og3k_apply_u32_tbl(k_og50_u32, (uint32_t)(sizeof(k_og50_u32) / sizeof(k_og50_u32[0])), want_50);
    vp_og3k_apply_u16_tbl(k_og50_u16, (uint32_t)(sizeof(k_og50_u16) / sizeof(k_og50_u16[0])), want_50, 0);

    /* 2. 03_program mid-function detours */
    uint32_t nd = (uint32_t)(sizeof(k_og3k_detours) / sizeof(k_og3k_detours[0]));
    uint8_t detours_on = 0u;
    for (uint32_t i = 0u; i < nd; ++i) {
        if (k_og3k_detours[i].is_pb3)
            continue;
        if ((want & k_og3k_detours[i].req_mask) != 0u) {
            uint16_t bw1 = 0u, bw2 = 0u;
            if (vp_og3k_encode_bw(k_og3k_detours[i].addr,
                                  (uint32_t)(uintptr_t)k_og3k_detours[i].stub_fn, &bw1, &bw2)) {
                vp_og3k_write_insn4(k_og3k_detours[i].addr, bw1, bw2);
                detours_on++;
            }
        } else {
            vp_og3k_write_insn4(k_og3k_detours[i].addr,
                                k_og3k_detours[i].stock_hw1, k_og3k_detours[i].stock_hw2);
        }
    }

    /* 3. 07_postboot3 FPS admit + VCL detours (best-effort; self-healed on lazy load) */
    vp_og3k_sync_pb3(want);

    /* 4. 05_postboot1 T4 Rec Quality labels (best-effort; self-healed on reload) */
    vp_og3k_sync_pb1_t4(want);

    s_og3k_p3_detours  = detours_on;
    s_og3k_detours_on  = (uint8_t)(detours_on + s_og3k_pb3_applied);
    s_og3k_active_mask = want;
    s5_dmb_sy();

    if (!force_teardown)
        vp_spin_unlock(&s_vp_lock);

    /* Manage LiveView 3:2 inline hook outside s_vp_lock (re-check s_deinited to prevent late leak!) */
    if (want != 0u && !s_deinited && s_committed &&
        s_hk_lv == S5_HOOK_INVALID_ID && s_api && s_api->hook_inline) {
        (void)s_api->hook_inline(VA_VP_OG3K_LV_ASPECT, (void *)vp_hook_lv_aspect,
                                 &s_hk_lv, (void **)&s_next_lv);
    } else if ((want == 0u || s_deinited) && s_hk_lv != S5_HOOK_INVALID_ID && s_api && s_api->hook_remove) {
        (void)s_api->hook_remove(s_hk_lv);
        s_hk_lv = S5_HOOK_INVALID_ID;
    }

    vp_og3k_update_heal_timer((!s_deinited && s_committed) ? want : 0u);
}

/* Teardown Phase A (called BEFORE quiescence drain): disarm stubs, stop timer, unhook LV,
 * and restore all 20 mid-function B.W detours back to stock instructions + icache_sync_smp.
 * NOTE: On S5_DEINIT_UNLOAD, Core already detached s_hk_lv via s5_hook_remove_owner()! */
static void vp_og3k_teardown_detours(int remove_hooks) {
    s_og3k_mask = 0u;
    s5_dmb_sy();
    if (remove_hooks) {
        vp_og3k_update_heal_timer(0u);
        if (s_api && s_hk_lv != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_hk_lv);
        }
    } else {
        s_og3k_heal_tmr = S5_SCHED_INVALID_HANDLE;
    }
    s_hk_lv = S5_HOOK_INVALID_ID;
    if (!s_og3k_ever_touched || !s_og3k_p3_anchors)
        return;

    uint32_t nd = (uint32_t)(sizeof(k_og3k_detours) / sizeof(k_og3k_detours[0]));
    int pb3_ok = vp_og3k_verify_pb3_anchors();
    for (uint32_t i = 0u; i < nd; ++i) {
        if (k_og3k_detours[i].is_pb3 && !pb3_ok)
            continue;
        if (vp_og3k_check_detour_site(&k_og3k_detours[i])) {
            vp_og3k_write_insn4(k_og3k_detours[i].addr,
                                k_og3k_detours[i].stock_hw1, k_og3k_detours[i].stock_hw2);
        }
    }
    s_og3k_detours_on  = 0u;
    s_og3k_pb3_applied = 0u;
    s5_dmb_sy();
}

static void vp_og3k_init(void) {
    s_og3k_mask         = 0u;
    s_og3k_p3_anchors   = 0u;
    s_og3k_pb1_ok       = 0u;
    s_og3k_pb3_ok       = 0u;
    s_og3k_p3_detours   = 0u;
    s_og3k_detours_on   = 0u;
    s_og3k_pb3_applied  = 0u;
    s_og3k_pb1_applied  = 0u;
    s_og3k_active_mask  = 0u;
    s_og3k_ever_touched = 0u;
    s_hk_lv             = S5_HOOK_INVALID_ID;
    s_next_lv           = 0;
    s_og3k_heal_tmr     = S5_SCHED_INVALID_HANDLE;

    if (vp_og3k_verify_p3_anchors()) {
        s_og3k_p3_anchors = 1u;
        s_og3k_pb3_ok = (uint8_t)vp_og3k_verify_pb3_anchors();
    }
}

#endif /* VP_OG3K_H */
