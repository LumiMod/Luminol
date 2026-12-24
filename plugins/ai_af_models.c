/* plugins/ai_af_models/ai_af_models.c — Standalone Luminol ABI v3 (S5P3) Plugin (AIAF.S5P)
 *
 * Open-Source Custom CEVA-XM4 CDNN Model Loader, Real AF Engine Takeover & 11-Mode Multi-Subject AI AF
 * for Lumix DC-S5 / DC-S5D (MC801 FW V2.90)
 *
 * Uses ONLY standard Luminol ABI v3 services (HOK3 + FS3 + SYS3 + UI3 + KV3) and disassembly-verified
 * MC801 V2.90 addresses strictly outside the protected boot/loader region (> 0x064759BE):
 *   - 0x067E077A / 0x067E07A6 (BL 0x068099B6): 6-class / 2-class CDNN model loader
 *   - 0x067977B6 / 0x067977BC / 0x067976FA  : Stock locked CEVA-XM4 DSP stop/start IPC for real hot-reload
 *   - 0x067F3720 (BL 0x06768D60): 40x16B DSP output 5-stage stability router (dual-threshold, highest-conf,
 *                                 sticky lock + hysteresis, fixed-point One-Euro, 1000ms occlusion memory)
 *   - 0x067027BC (BL 0x0677230A) & 0x067F3938 (BL 0x0678714C): Source-level suppression of stock HW ISP
 *                                 face/eye detector & pipe 2 so ONLY custom AI runs outside Stock mode
 *   - 0x06702CBE (BL 0x066F9BE0): Post-hook Focus-Window Builder -> writes smoothed AI target into
 *                                 0x090C663C with verified +0x11 = 2 (LOCKED) so real AF/DFD focuses on it!
 *   - 0x06702C6A / 0x06702E00 (BL 0x066FAF5E): AF focus-area takeover gate
 *
 * Zero VFP/NEON, pre-validates 64-byte CDNN header before touching live DSP RAM,
 * and restores the stock Panasonic NAND model + restarts DSP + removes all hooks atomically on unload!
 */
#include <stdint.h>
#include "s5_p3_abi.h"

#define AIAF_FOURCC            0x46414941u /* "AIAF" */
#define AIAF_CDNN_MULTI_BL     0x067E077Au
#define AIAF_CDNN_SNG_BL       0x067E07A6u
#define AIAF_CDNN_LOAD_TGT     0x068099B6u
#define AIAF_CDNN_FLASH_MULTI  0x43E00000u
#define AIAF_CDNN_MODEL1_PTR   0x08AA7AE4u
#define AIAF_CDNN_MAGIC        0x4E4E4443u /* "CDNN" */
#define AIAF_CDNN_MAX_BYTES    0x00400000u /* 4 MiB */
#define AIAF_CDNN_MAX_SCRATCH  0x01D08000u

#define AIAF_CEVA_IS_RUN_FN    0x067977B6u
#define AIAF_CEVA_STOP_FN      0x067977BCu
#define AIAF_CEVA_START_FN     0x067976FAu
#define AIAF_TIMER_1KHZ_VA     0x08B26380u

#define AIAF_DSP_OUT_BL        0x067F3720u
#define AIAF_PIPE2_SUBMIT_BL   0x067F3938u
#define AIAF_HW_FACE_FETCH_BL  0x067027BCu
#define AIAF_HW_FACE_BL        0x06702BA0u
#define AIAF_HW_FACE_CLR_FN    0x06703234u
#define AIAF_FOCUS_WIN_BL      0x06702CBEu
#define AIAF_TAKEOVER_BL1      0x06702C6Au
#define AIAF_TAKEOVER_BL2      0x06702E00u

#define AIAF_CDNN_BOX_VA       0x090C663Cu
#define AIAF_CDNN_BOX_ATTR_VA  0x090C664Cu
#define AIAF_CDNN_BOX_STAT_VA  0x090C664Du /* +0x11: 2 = primary locked target */
#define AIAF_CDNN_REF_W_VA     0x090C6678u
#define AIAF_CDNN_REF_H_VA     0x090C667Au
#define AIAF_FACE_CH1_BASE_VA  0x090C64C4u
#define AIAF_HW_FACE_BUF1_VA   0x090C714Cu
#define AIAF_HW_FACE_BUF2_VA   0x090C7270u
#define AIAF_HW_FACE_OSD_CNT   0x08C9ADF8u
#define AIAF_AF_MODE_VA        0x08CC1818u /* 2 = MF */

#define AIAF_LOCK_IDLE         0u
#define AIAF_LOCK_ACTIVE       1u
#define AIAF_LOCK_COAST        2u
#define AIAF_COAST_MAX_MS      1000u
#define AIAF_COAST_MAX_FR      32u
#define AIAF_COAST_AF_MS       350u
#define AIAF_COAST_AF_FR       11u

typedef struct {
    uint8_t  class_id;
    uint8_t  pad0;
    uint16_t x1, y1, x2, y2;
    uint16_t pad1;
    uint32_t score_f32;
} AiafDet16;

typedef struct {
    uint32_t   seq, ts;
    uint16_t   img_w, img_h;
    AiafDet16 *dets;
} AiafDspOutHdr;

typedef uint32_t (*aiaf_cdnn_load_fn)(uint32_t nand_addr, uint8_t *dst, uint32_t max_len);
typedef void     (*aiaf_dsp_out_fn)(AiafDspOutHdr *hdr);
typedef uint32_t (*aiaf_u32_4_fn)(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
typedef void     (*aiaf_void_2_fn)(uint32_t a0, uint32_t a1);
typedef uint32_t (*aiaf_take_fn)(const uint8_t *a0, const uint8_t *a1);

static const S5P3HookSvc *s_hook = 0;
static const S5P3FsSvc   *s_fs   = 0;
static const S5P3SysSvc  *s_sys  = 0;
static const S5P3KvSvc   *s_kv   = 0;
static const S5P3UiSvc   *s_ui   = 0;

static S5P3Handle s_hk_multi  = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_sng    = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_dsp    = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_fetch  = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_pipe2  = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_face   = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_fwin   = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_take1  = S5P3_INVALID_HANDLE;
static S5P3Handle s_hk_take2  = S5P3_INVALID_HANDLE;
static S5P3Handle s_kv_h      = S5P3_INVALID_HANDLE;
static S5P3Handle s_page      = S5P3_INVALID_HANDLE;
static S5P3Handle s_items[4];

static void *s_orig_multi = 0;
static void *s_orig_sng   = 0;
static void *s_orig_dsp   = 0;
static void *s_orig_fetch = 0;
static void *s_orig_pipe2 = 0;
static void *s_orig_face  = 0;
static void *s_orig_fwin  = 0;
static void *s_orig_take1 = 0;
static void *s_orig_take2 = 0;

static const uint8_t k_slot_mask[11] = {
    0x3Fu, 0x3Fu, 0x3Fu, 0x0Cu, 0x30u, 0x3Cu, 0x04u, 0x08u, 0x10u, 0x20u, 0x3Fu
};
static const uint8_t k_pack_idx[11] = {
    0u, 1u, 5u, 4u, 4u, 3u, 3u, 3u, 3u, 3u, 2u
};

static uint8_t  s_mode          = 0u; /* Default 0 = Stock */
static uint8_t  s_conf_lvl      = 1u; /* 0=0.35, 1=0.45(Default), 2=0.55 */
static uint8_t  s_loaded_pack   = 0u;
static uint8_t  s_loading       = 0u;
static uint32_t s_swap_count    = 0u;

/* Unified Sticky Lock + One-Euro + Occlusion Memory State */
static uint8_t  s_lock_st       = AIAF_LOCK_IDLE;
static uint8_t  s_lock_cls      = 0u;
static uint8_t  s_lock_grp      = 2u;
static uint8_t  s_lock_coast    = 0u;
static uint8_t  s_lock_af_valid = 0u;
static uint8_t  s_chal_streak   = 0u;
static uint8_t  s_chal_cls      = 0u;
static uint16_t s_chal_cx       = 0u, s_chal_cy = 0u;
static uint16_t s_live_w        = 384u, s_live_h = 256u;
static uint16_t s_sm_x1 = 0u, s_sm_y1 = 0u, s_sm_x2 = 0u, s_sm_y2 = 0u;
static int32_t  s_oe_cx_q8 = 0, s_oe_cy_q8 = 0, s_oe_vx_q8 = 0, s_oe_vy_q8 = 0;
static int32_t  s_oe_w_q8 = 0, s_oe_h_q8 = 0;
static uint32_t s_lock_last_ts  = 0u;

static inline uint32_t aiaf_abs32(int32_t v) { return (v < 0) ? (uint32_t)(-v) : (uint32_t)v; }
static inline int32_t  aiaf_clamp(int32_t v, int32_t lo, int32_t hi) { return (v < lo) ? lo : ((v > hi) ? hi : v); }
static inline uint16_t aiaf_rd16(uint32_t va) { return *(const volatile uint16_t *)(uintptr_t)va; }

static uint8_t aiaf_f32_u8(uint32_t bits) {
    if (bits == 0u || bits >= 0x7F800000u) return 0u;
    int32_t exp = (int32_t)((bits >> 23) & 0xFFu) - 127;
    if (exp >= 0) return 255u;
    if (exp < -8) return 0u;
    uint32_t mant = (bits & 0x7FFFFFu) | 0x800000u;
    uint32_t val = mant >> (uint32_t)(15 - exp);
    return (val > 255u) ? 255u : (uint8_t)val;
}

static uint32_t aiaf_iou_q8(int32_t ax1, int32_t ay1, int32_t ax2, int32_t ay2,
                            int32_t bx1, int32_t by1, int32_t bx2, int32_t by2) {
    int32_t ix1 = (ax1 > bx1) ? ax1 : bx1;
    int32_t iy1 = (ay1 > by1) ? ay1 : by1;
    int32_t ix2 = (ax2 < bx2) ? ax2 : bx2;
    int32_t iy2 = (ay2 < by2) ? ay2 : by2;
    if (ix2 <= ix1 || iy2 <= iy1) return 0u;
    uint32_t inter = (uint32_t)(ix2 - ix1) * (uint32_t)(iy2 - iy1);
    uint32_t aa = (uint32_t)((ax2 > ax1) ? (ax2 - ax1) : 0) * (uint32_t)((ay2 > ay1) ? (ay2 - ay1) : 0);
    uint32_t ab = (uint32_t)((bx2 > bx1) ? (bx2 - bx1) : 0) * (uint32_t)((by2 > by1) ? (by2 - by1) : 0);
    uint32_t uni = aa + ab - inter;
    return uni ? ((inter << 8) / uni) : 0u;
}

static void aiaf_app(char *d, uint32_t cap, uint32_t *p, const char *s) {
    if (!d || cap == 0u || !p || !s) return;
    while (*s && *p + 1u < cap) d[(*p)++] = *s++;
    d[*p] = '\0';
}

static void aiaf_u32(char *d, uint32_t cap, uint32_t *p, uint32_t v) {
    if (!d || cap == 0u || !p) return;
    char t[12];
    uint32_t n = 0u;
    if (!v) t[n++] = '0';
    else while (v && n < 11u) { t[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n && *p + 1u < cap) d[(*p)++] = t[--n];
    d[*p] = '\0';
}

static void aiaf_copy_det(AiafDet16 *dst, const AiafDet16 *src) {
    dst->class_id  = src->class_id;  dst->pad0 = src->pad0;
    dst->x1        = src->x1;        dst->y1   = src->y1;
    dst->x2        = src->x2;        dst->y2   = src->y2;
    dst->pad1      = src->pad1;      dst->score_f32 = src->score_f32;
}

static void aiaf_clear_hw_face_all(void *raw_buf) {
    if (raw_buf) {
        volatile uint8_t *rb = (volatile uint8_t *)raw_buf;
        rb[8] = 0u; rb[20] = 0u;
    }
    /* Pure integer zeroing (avoids calling 0x06703235 -> NEON 0x066C2618 memclr!) */
    volatile uint32_t *b1 = (volatile uint32_t *)(uintptr_t)AIAF_HW_FACE_BUF1_VA;
    for (uint32_t i = 0u; i < (0x124u / 4u); ++i) b1[i] = 0u;
    volatile uint32_t *b2 = (volatile uint32_t *)(uintptr_t)AIAF_HW_FACE_BUF2_VA;
    for (uint32_t i = 0u; i < (0x4DCu / 4u); ++i) b2[i] = 0u;
    *(volatile uint16_t *)(uintptr_t)AIAF_HW_FACE_OSD_CNT = 0u;
    for (uint32_t i = 0u; i < 15u; ++i) {
        *(volatile uint8_t *)(uintptr_t)(AIAF_FACE_CH1_BASE_VA + i * 24u + 0x14u) = 0u;
    }
}

static int aiaf_validate_hdr(const char *path, uint16_t exp_cls) {
    if (!s_fs || !s_fs->open || !s_fs->read || !s_fs->close) return 0;
    uint32_t fd = 0u;
    if (s_fs->open(path, 0u, &fd) != 0) return 0;
    uint8_t hdr[64];
    uint32_t got = s_fs->read(fd, hdr, sizeof(hdr));
    s_fs->close(fd);
    if (got < 64u) return 0;
    uint32_t magic   = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    uint32_t scratch = (uint32_t)hdr[12] | ((uint32_t)hdr[13] << 8) | ((uint32_t)hdr[14] << 16) | ((uint32_t)hdr[15] << 24);
    uint16_t ncls    = (uint16_t)((uint16_t)hdr[16] | ((uint16_t)hdr[17] << 8));
    return (magic == AIAF_CDNN_MAGIC && scratch <= AIAF_CDNN_MAX_SCRATCH && ncls == exp_cls) ? 1 : 0;
}

static int aiaf_stream_pack(uint8_t want_pack, uint8_t *dst, uint32_t cap, uint16_t exp_cls, int is_sng) {
    if (!s_fs || !s_fs->read_all || !dst || cap < 64u) return 0;
    static const char *const k_a[5] = {
        "A:\\S5_AF\\ALL_SUBJECTS.BIN", "A:\\S5_AF\\SMALL_EYE.BIN", "A:\\S5_AF\\VEHICLE.BIN",
        "A:\\S5_AF\\WILDLIFE.BIN", "A:\\S5_AF\\HUMAN_EYE.BIN",
    };
    static const char *const k_b[5] = {
        "B:\\S5_AF\\ALL_SUBJECTS.BIN", "B:\\S5_AF\\SMALL_EYE.BIN", "B:\\S5_AF\\VEHICLE.BIN",
        "B:\\S5_AF\\WILDLIFE.BIN", "B:\\S5_AF\\HUMAN_EYE.BIN",
    };

    const char *chosen = 0;
    uint8_t actual_pack = want_pack;
    if (is_sng) {
        if (aiaf_validate_hdr("A:\\S5_AF_SNG.BIN", exp_cls)) chosen = "A:\\S5_AF_SNG.BIN";
        else if (aiaf_validate_hdr("B:\\S5_AF_SNG.BIN", exp_cls)) chosen = "B:\\S5_AF_SNG.BIN";
    } else if (want_pack >= 1u && want_pack <= 5u) {
        if (aiaf_validate_hdr(k_a[want_pack - 1u], exp_cls)) chosen = k_a[want_pack - 1u];
        else if (aiaf_validate_hdr(k_b[want_pack - 1u], exp_cls)) chosen = k_b[want_pack - 1u];
        if (!chosen && want_pack == 5u) {
            static const uint8_t k_fb[2] = { 2u, 1u };
            for (uint32_t fi = 0u; fi < 2u; ++fi) {
                uint8_t fp = k_fb[fi];
                if (aiaf_validate_hdr(k_a[fp - 1u], exp_cls)) { chosen = k_a[fp - 1u]; actual_pack = fp; break; }
                if (aiaf_validate_hdr(k_b[fp - 1u], exp_cls)) { chosen = k_b[fp - 1u]; actual_pack = fp; break; }
            }
        }
    }
    if (!chosen) return 0;

    uint32_t got = 0u;
    if (s_fs->read_all(chosen, dst, cap, &got) == 0 && got >= 64u) {
        uint32_t magic   = *(const volatile uint32_t *)(const void *)dst;
        uint32_t scratch = *(const volatile uint32_t *)(const void *)(dst + 12u);
        uint16_t ncls    = *(const volatile uint16_t *)(const void *)(dst + 16u);
        if (magic == AIAF_CDNN_MAGIC && scratch <= AIAF_CDNN_MAX_SCRATCH && ncls == exp_cls) {
            if (s_sys && s_sys->dcache_clean_inv) s_sys->dcache_clean_inv((uint32_t)(uintptr_t)dst, got);
            if (!is_sng) { s_loaded_pack = actual_pack; s_swap_count++; }
            return 1;
        }
    }
    return 0;
}

static void aiaf_hot_swap(int force_reload) {
    if (s_loading) return;
    uint8_t want = (s_mode < 11u) ? k_pack_idx[s_mode] : 0u;
    if (!force_reload && want == s_loaded_pack) return;
    uint32_t live_va = *(const volatile uint32_t *)(uintptr_t)AIAF_CDNN_MODEL1_PTR;
    uint32_t live_lo = live_va & 0x7FFFFFFFu;
    if (live_lo < 0x06000000u || live_lo > (0x40000000u - AIAF_CDNN_MAX_BYTES)) return;

    s_loading = 1u;
    int has_dsp = (aiaf_rd16(AIAF_CEVA_STOP_FN) != 0u && aiaf_rd16(AIAF_CEVA_START_FN) != 0u &&
                   aiaf_rd16(AIAF_CEVA_IS_RUN_FN) != 0u);
    uint8_t was_run = 0u;
    if (has_dsp) {
        was_run = ((uint8_t (*)(void))(uintptr_t)(AIAF_CEVA_IS_RUN_FN | 1u))();
        if (was_run) (void)((uint32_t (*)(void))(uintptr_t)(AIAF_CEVA_STOP_FN | 1u))();
    }

    uint8_t *dst = (uint8_t *)(uintptr_t)live_va;
    aiaf_cdnn_load_fn load_fn = (aiaf_cdnn_load_fn)(uintptr_t)(AIAF_CDNN_LOAD_TGT | 1u);
    if (want > 0u) {
        if (!aiaf_stream_pack(want, dst, AIAF_CDNN_MAX_BYTES, 6u, 0) && s_loaded_pack != 0u) {
            if (load_fn(AIAF_CDNN_FLASH_MULTI, dst, AIAF_CDNN_MAX_BYTES) == 0u) {
                if (s_sys && s_sys->dcache_clean_inv) s_sys->dcache_clean_inv(live_va, AIAF_CDNN_MAX_BYTES);
                s_loaded_pack = 0u;
            }
        }
    } else if (s_loaded_pack != 0u) {
        if (load_fn(AIAF_CDNN_FLASH_MULTI, dst, AIAF_CDNN_MAX_BYTES) == 0u) {
            if (s_sys && s_sys->dcache_clean_inv) s_sys->dcache_clean_inv(live_va, AIAF_CDNN_MAX_BYTES);
            s_loaded_pack = 0u;
        }
    }

    if (has_dsp && was_run) {
        (void)((uint32_t (*)(void))(uintptr_t)(AIAF_CEVA_START_FN | 1u))();
    }
    s_loading = 0u;
}

static uint32_t aiaf_cdnn_multi_hook(uint32_t nand_addr, uint8_t *dst, uint32_t max_len) {
    uint8_t want = (s_mode < 11u) ? k_pack_idx[s_mode] : 0u;
    if (want > 0u && aiaf_stream_pack(want, dst, max_len, 6u, 0)) return 0u;
    aiaf_cdnn_load_fn orig = s_orig_multi
        ? (aiaf_cdnn_load_fn)(uintptr_t)((uintptr_t)s_orig_multi | 1u)
        : (aiaf_cdnn_load_fn)(uintptr_t)(AIAF_CDNN_LOAD_TGT | 1u);
    uint32_t rc = orig(nand_addr, dst, max_len);
    if (rc == 0u) s_loaded_pack = 0u;
    return rc;
}

static uint32_t aiaf_cdnn_sng_hook(uint32_t nand_addr, uint8_t *dst, uint32_t max_len) {
    uint8_t want = (s_mode < 11u) ? k_pack_idx[s_mode] : 0u;
    if (want > 0u && aiaf_stream_pack(want, dst, max_len, 2u, 1)) return 0u;
    aiaf_cdnn_load_fn orig = s_orig_sng
        ? (aiaf_cdnn_load_fn)(uintptr_t)((uintptr_t)s_orig_sng | 1u)
        : (aiaf_cdnn_load_fn)(uintptr_t)(AIAF_CDNN_LOAD_TGT | 1u);
    return orig(nand_addr, dst, max_len);
}

static uint32_t aiaf_hw_face_fetch_hook(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (s_mode > 0u) {
        aiaf_clear_hw_face_all((void *)(uintptr_t)r0);
        return 1u; /* Skip stock HW ISP face parsing & OSD update */
    }
    aiaf_u32_4_fn orig = (aiaf_u32_4_fn)(uintptr_t)((uintptr_t)s_orig_fetch | 1u);
    return orig ? orig(r0, r1, r2, r3) : 0u;
}

static uint32_t aiaf_pipe2_submit_hook(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (s_mode > 0u) {
        *(volatile uint8_t *)(uintptr_t)0x08AA7B70u = 0u;
        return 0u;
    }
    aiaf_u32_4_fn orig = (aiaf_u32_4_fn)(uintptr_t)((uintptr_t)s_orig_pipe2 | 1u);
    return orig ? orig(r0, r1, r2, r3) : 0u;
}

static uint32_t aiaf_hw_face_hook(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    /* ALWAYS call 0x06702382 so CEVA-XM4 detections enter 0x090C74C4, then clear HW face buffers */
    aiaf_u32_4_fn orig = (aiaf_u32_4_fn)(uintptr_t)((uintptr_t)s_orig_face | 1u);
    uint32_t rc = orig ? orig(a0, a1, a2, a3) : 0u;
    if (s_mode > 0u) aiaf_clear_hw_face_all(0);
    return rc;
}

static void aiaf_focus_win_post_hook(uint32_t r0, uint32_t r1) {
    if (s_orig_fwin) ((aiaf_void_2_fn)(uintptr_t)((uintptr_t)s_orig_fwin | 1u))(r0, r1);
    if (s_mode == 0u || !s_lock_af_valid) return;
    if (*(const volatile uint8_t *)(uintptr_t)AIAF_AF_MODE_VA == 2u) return;
    if (*(const volatile uint8_t *)(uintptr_t)0x090C7AA2u != 0u) return;
    if (*(const volatile uint32_t *)(uintptr_t)(0x090C5D30u + 0x620u) != 0u) return;

    uint16_t iw = (s_live_w >= 128u && s_live_w <= 1920u) ? s_live_w : 384u;
    uint16_t ih = (s_live_h >= 96u  && s_live_h <= 1280u) ? s_live_h : 256u;
    uint16_t rw = *(const volatile uint16_t *)(uintptr_t)AIAF_CDNN_REF_W_VA;
    uint16_t rh = *(const volatile uint16_t *)(uintptr_t)AIAF_CDNN_REF_H_VA;
    if (rw < 128u || rw > 4096u || rh < 96u || rh > 4096u) {
        rw = iw; rh = ih;
        *(volatile uint16_t *)(uintptr_t)AIAF_CDNN_REF_W_VA = rw;
        *(volatile uint16_t *)(uintptr_t)AIAF_CDNN_REF_H_VA = rh;
    }
    uint32_t x1 = ((uint32_t)s_sm_x1 * rw) / iw, y1 = ((uint32_t)s_sm_y1 * rh) / ih;
    uint32_t x2 = ((uint32_t)s_sm_x2 * rw) / iw, y2 = ((uint32_t)s_sm_y2 * rh) / ih;
    if (x2 <= x1) x2 = x1 + 4u;
    if (y2 <= y1) y2 = y1 + 4u;
    if (x2 > rw) x2 = rw;
    if (y2 > rh) y2 = rh;
    for (uint32_t i = 0u; i < 15u; ++i) {
        *(volatile uint8_t *)(uintptr_t)(AIAF_FACE_CH1_BASE_VA + i * 24u + 0x14u) = 0u;
    }
    volatile uint32_t *cbox = (volatile uint32_t *)(uintptr_t)AIAF_CDNN_BOX_VA;
    cbox[0] = x1; cbox[1] = y1; cbox[2] = x2; cbox[3] = y2;
    *(volatile uint8_t *)(uintptr_t)AIAF_CDNN_BOX_ATTR_VA = s_lock_cls ? s_lock_cls : 1u;
    *(volatile uint8_t *)(uintptr_t)AIAF_CDNN_BOX_STAT_VA = 2u; /* LOCKED */
}

static uint32_t aiaf_takeover_hook(const uint8_t *af_cfg, const uint8_t *af_st) {
    aiaf_take_fn orig = (aiaf_take_fn)(uintptr_t)((uintptr_t)(s_orig_take1 ? s_orig_take1 : s_orig_take2) | 1u);
    if (orig && orig(af_cfg, af_st)) return 1u;
    if (s_mode > 0u && s_lock_af_valid) {
        if (*(const volatile uint8_t *)(uintptr_t)AIAF_AF_MODE_VA == 2u) return 0u;
        if (*(const volatile uint8_t *)(uintptr_t)0x090C7AA2u != 0u) return 0u;
        if (*(const volatile uint32_t *)(uintptr_t)(0x090C5D30u + 0x620u) != 0u) return 0u;
        if (af_cfg && af_cfg[0x67] == 3u) return 0u;
        return 1u;
    }
    return 0u;
}

static void aiaf_oe_step(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t iw, int32_t ih, int init) {
    int32_t rcx = (x1 + x2) << 7, rcy = (y1 + y2) << 7;
    int32_t rw = (x2 - x1) << 8, rh = (y2 - y1) << 8;
    if (init) {
        s_oe_cx_q8 = rcx; s_oe_cy_q8 = rcy; s_oe_vx_q8 = 0; s_oe_vy_q8 = 0;
        s_oe_w_q8 = rw; s_oe_h_q8 = rh;
    } else {
        s_oe_vx_q8 = (s_oe_vx_q8 * 3 + (rcx - s_oe_cx_q8)) >> 2;
        s_oe_vy_q8 = (s_oe_vy_q8 * 3 + (rcy - s_oe_cy_q8)) >> 2;
        uint32_t spd = aiaf_abs32(s_oe_vx_q8 >> 8) + aiaf_abs32(s_oe_vy_q8 >> 8);
        uint32_t a = (spd < 4u) ? 72u : ((spd >= 32u) ? 248u : (72u + ((spd - 4u) * 176u) / 28u));
        s_oe_cx_q8 += (int32_t)(((int64_t)(rcx - s_oe_cx_q8) * (int32_t)a) >> 8);
        s_oe_cy_q8 += (int32_t)(((int64_t)(rcy - s_oe_cy_q8) * (int32_t)a) >> 8);
        s_oe_w_q8  += (rw - s_oe_w_q8) >> 2;
        s_oe_h_q8  += (rh - s_oe_h_q8) >> 2;
    }
    int32_t cx = s_oe_cx_q8 >> 8, cy = s_oe_cy_q8 >> 8;
    int32_t w = s_oe_w_q8 >> 8, h = s_oe_h_q8 >> 8;
    if (w < 8) w = 8;
    if (h < 8) h = 8;
    int32_t sx1 = aiaf_clamp(cx - (w >> 1), 0, iw - 4);
    int32_t sy1 = aiaf_clamp(cy - (h >> 1), 0, ih - 4);
    s_sm_x1 = (uint16_t)sx1; s_sm_y1 = (uint16_t)sy1;
    s_sm_x2 = (uint16_t)aiaf_clamp(sx1 + w, sx1 + 4, iw);
    s_sm_y2 = (uint16_t)aiaf_clamp(sy1 + h, sy1 + 4, ih);
}

static void aiaf_dsp_out_hook(AiafDspOutHdr *hdr) {
    if (hdr && hdr->dets && s_mode > 0u && s_mode < 11u) {
        uint8_t mask = k_slot_mask[s_mode];
        if (s_mode == 2u && s_loaded_pack != 5u) mask = 0x03u;
        static const uint32_t k_ent[3]  = { 0x3EB33333u, 0x3EE66666u, 0x3F0CCCCDu }; /* 0.35, 0.45, 0.55 */
        static const uint32_t k_keep[3] = { 0x3E800000u, 0x3EA8F5C3u, 0x3ED70A3Du }; /* 0.25, 0.33, 0.42 */
        uint8_t cl = (s_conf_lvl <= 2u) ? s_conf_lvl : 1u;
        uint32_t t_ent = k_ent[cl], t_keep = k_keep[cl];
        uint16_t iw = (hdr->img_w >= 128u && hdr->img_w <= 1920u) ? hdr->img_w : 384u;
        uint16_t ih = (hdr->img_h >= 96u  && hdr->img_h <= 1280u) ? hdr->img_h : 256u;
        s_live_w = iw; s_live_h = ih;

        AiafDet16 *dets = hdr->dets;
        uint32_t g2_cnt = 0u;
        for (uint32_t g = 0u; g < 4u; ++g) {
            AiafDet16 *grp = &dets[g * 10u];
            uint32_t w = 0u;
            for (uint32_t i = 0u; i < 10u; ++i) {
                uint8_t cid = grp[i].class_id;
                uint32_t sc = grp[i].score_f32;
                uint32_t bw = (grp[i].x2 > grp[i].x1) ? (uint32_t)(grp[i].x2 - grp[i].x1) : 0u;
                uint32_t bh = (grp[i].y2 > grp[i].y1) ? (uint32_t)(grp[i].y2 - grp[i].y1) : 0u;
                if (cid >= 1u && cid <= 6u && ((mask >> (cid - 1u)) & 1u) != 0u &&
                    sc < 0x7F800000u && sc >= t_keep && bw >= 8u && bh >= 8u && bw <= bh * 8u && bh <= bw * 8u) {
                    if (w != i) aiaf_copy_det(&grp[w], &grp[i]);
                    w++;
                }
            }
            if (g == 2u) g2_cnt = w;
            for (uint32_t i = w; i < 10u; ++i) {
                grp[i].class_id = 0u; grp[i].x1 = 0u; grp[i].y1 = 0u; grp[i].x2 = 0u; grp[i].y2 = 0u; grp[i].score_f32 = 0u;
            }
        }
        if (s_loaded_pack != 5u) {
            AiafDet16 *g2 = &dets[20u], *g3 = &dets[30u];
            uint32_t g3k = 0u;
            for (uint32_t i = 0u; i < 10u; ++i) {
                if (g3[i].class_id == 0u) break;
                uint32_t cx = ((uint32_t)g3[i].x1 + g3[i].x2) >> 1, cy = ((uint32_t)g3[i].y1 + g3[i].y2) >> 1;
                int hp = 0;
                for (uint32_t j = 0u; j < g2_cnt; ++j)
                    if (cx >= g2[j].x1 && cx <= g2[j].x2 && cy >= g2[j].y1 && cy <= g2[j].y2) { hp = 1; break; }
                if (!hp && g2_cnt < 10u) aiaf_copy_det(&g2[g2_cnt++], &g3[i]);
                else { if (g3k != i) aiaf_copy_det(&g3[g3k], &g3[i]); g3k++; }
            }
            for (uint32_t i = g3k; i < 10u; ++i) {
                g3[i].class_id = 0u; g3[i].x1 = 0u; g3[i].y1 = 0u; g3[i].x2 = 0u; g3[i].y2 = 0u; g3[i].score_f32 = 0u;
            }
        }

        /* Collect candidates, choose highest-confidence (or keep sticky locked subject + 1000ms coast memory) */
        AiafDet16 cands[16];
        uint8_t cgrp[16], cidx[16], ccnt = 0u;
        int32_t top_i = -1;
        uint32_t top_f32 = 0u;
        for (uint32_t g = 0u; g < 4u && ccnt < 16u; ++g) {
            for (uint32_t i = 0u; i < 10u && ccnt < 16u; ++i) {
                AiafDet16 *d = &dets[g * 10u + i];
                if (d->class_id == 0u || d->x2 <= d->x1 || d->y2 <= d->y1) continue;
                cands[ccnt] = *d; cgrp[ccnt] = (uint8_t)g; cidx[ccnt] = (uint8_t)i;
                if (d->score_f32 >= t_ent && (top_i < 0 || d->score_f32 > top_f32)) {
                    top_i = (int32_t)ccnt; top_f32 = d->score_f32;
                }
                ccnt++;
            }
        }

        uint32_t now = *(const volatile uint32_t *)(uintptr_t)AIAF_TIMER_1KHZ_VA;
        int32_t chosen = -1;
        int coasting = 0;
        if (s_lock_st != AIAF_LOCK_IDLE) {
            int32_t pcx = (s_oe_cx_q8 + (s_oe_vx_q8 >> 1)) >> 8;
            int32_t pcy = (s_oe_cy_q8 + (s_oe_vy_q8 >> 1)) >> 8;
            int32_t pw = (s_sm_x2 > s_sm_x1) ? (int32_t)(s_sm_x2 - s_sm_x1) : 32;
            int32_t ph = (s_sm_y2 > s_sm_y1) ? (int32_t)(s_sm_y2 - s_sm_y1) : 32;
            uint32_t bd = (uint32_t)(pw > ph ? pw : ph);
            uint32_t max_act = (uint32_t)iw / 3u;
            uint32_t max_cst = ((uint32_t)iw * 2u) / 5u;
            uint32_t gate = (s_lock_st == AIAF_LOCK_COAST) ? ((bd * 9u) / 8u + 28u) : ((bd * 3u) / 4u + 24u);
            if (s_lock_st == AIAF_LOCK_COAST && gate > max_cst) gate = max_cst;
            if (s_lock_st != AIAF_LOCK_COAST && gate > max_act) gate = max_act;
            int32_t mi = -1; uint32_t bm = 0u;
            for (int stg = 0; stg < 2 && mi < 0; ++stg) {
                for (uint32_t i = 0u; i < ccnt; ++i) {
                    int hi = (cands[i].score_f32 >= t_ent);
                    if ((stg == 0 && !hi) || (stg == 1 && hi)) continue;
                    int32_t cx = ((int32_t)cands[i].x1 + cands[i].x2) >> 1;
                    int32_t cy = ((int32_t)cands[i].y1 + cands[i].y2) >> 1;
                    uint32_t cw = (uint32_t)(cands[i].x2 - cands[i].x1);
                    uint32_t ch = (uint32_t)(cands[i].y2 - cands[i].y1);
                    uint32_t d = aiaf_abs32(cx - pcx) + aiaf_abs32(cy - pcy);
                    uint32_t iou = aiaf_iou_q8(pcx - (pw >> 1), pcy - (ph >> 1), pcx + (pw >> 1), pcy + (ph >> 1),
                                               cands[i].x1, cands[i].y1, cands[i].x2, cands[i].y2);
                    int same = (cands[i].class_id == s_lock_cls);
                    if (s_lock_st == AIAF_LOCK_COAST) {
                        if (!same && iou < 48u) continue;
                        if (iou == 0u && (cw * 5u < (uint32_t)pw * 2u || cw * 2u > (uint32_t)pw * 5u ||
                                          ch * 5u < (uint32_t)ph * 2u || ch * 2u > (uint32_t)ph * 5u)) continue;
                    }
                    if (d <= gate || iou >= 32u) {
                        uint32_t sc = iou * 3u + ((d < gate) ? (gate - d) : 0u) + (same ? 96u : 0u);
                        if (sc > bm) { bm = sc; mi = (int32_t)i; }
                    }
                }
            }
            if (mi >= 0) {
                int sw = 0;
                if (top_i >= 0 && top_i != mi &&
                    aiaf_f32_u8(cands[top_i].score_f32) >= (uint16_t)aiaf_f32_u8(cands[mi].score_f32) + 38u) {
                    uint16_t tcx = (uint16_t)(((uint32_t)cands[top_i].x1 + cands[top_i].x2) >> 1);
                    uint16_t tcy = (uint16_t)(((uint32_t)cands[top_i].y1 + cands[top_i].y2) >> 1);
                    if (s_chal_streak > 0u && cands[top_i].class_id == s_chal_cls &&
                        aiaf_abs32((int32_t)tcx - (int32_t)s_chal_cx) + aiaf_abs32((int32_t)tcy - (int32_t)s_chal_cy) <= 96u)
                        s_chal_streak++;
                    else s_chal_streak = 1u;
                    s_chal_cx = tcx; s_chal_cy = tcy; s_chal_cls = cands[top_i].class_id;
                    if (s_chal_streak >= 10u) { sw = 1; s_chal_streak = 0u; }
                } else s_chal_streak = 0u;
                chosen = sw ? top_i : mi;
                aiaf_oe_step(cands[chosen].x1, cands[chosen].y1, cands[chosen].x2, cands[chosen].y2, iw, ih, sw);
                s_lock_st = AIAF_LOCK_ACTIVE; s_lock_cls = cands[chosen].class_id;
                s_lock_grp = cgrp[chosen]; s_lock_coast = 0u; s_lock_last_ts = now;
            } else {
                s_lock_coast++; s_chal_streak = 0u;
                uint32_t el = (uint32_t)(now - s_lock_last_ts);
                if (el <= AIAF_COAST_MAX_MS && s_lock_coast <= AIAF_COAST_MAX_FR) {
                    s_lock_st = AIAF_LOCK_COAST; coasting = 1;
                    s_oe_vx_q8 = (s_oe_vx_q8 * 3) >> 2; s_oe_vy_q8 = (s_oe_vy_q8 * 3) >> 2;
                    int32_t hw = (s_oe_w_q8 >> 9), hh = (s_oe_h_q8 >> 9);
                    int32_t ncx = aiaf_clamp((s_oe_cx_q8 + s_oe_vx_q8) >> 8, hw, (int32_t)iw - hw);
                    int32_t ncy = aiaf_clamp((s_oe_cy_q8 + s_oe_vy_q8) >> 8, hh, (int32_t)ih - hh);
                    s_oe_cx_q8 = ncx << 8; s_oe_cy_q8 = ncy << 8;
                    s_sm_x1 = (uint16_t)aiaf_clamp(ncx - hw, 0, iw - 4);
                    s_sm_y1 = (uint16_t)aiaf_clamp(ncy - hh, 0, ih - 4);
                    s_sm_x2 = (uint16_t)aiaf_clamp(ncx + hw, s_sm_x1 + 4, iw);
                    s_sm_y2 = (uint16_t)aiaf_clamp(ncy + hh, s_sm_y1 + 4, ih);
                } else {
                    s_lock_st = AIAF_LOCK_IDLE; s_lock_coast = 0u; s_lock_af_valid = 0u;
                }
            }
        }
        if (s_lock_st == AIAF_LOCK_IDLE && top_i >= 0) {
            chosen = top_i;
            aiaf_oe_step(cands[chosen].x1, cands[chosen].y1, cands[chosen].x2, cands[chosen].y2, iw, ih, 1);
            s_lock_st = AIAF_LOCK_ACTIVE; s_lock_cls = cands[chosen].class_id;
            s_lock_grp = cgrp[chosen]; s_lock_coast = 0u; s_lock_last_ts = now;
        }

        if (chosen >= 0) {
            uint32_t mg = cgrp[chosen], mi = cidx[chosen];
            AiafDet16 picked = dets[mg * 10u + mi];
            picked.x1 = s_sm_x1; picked.y1 = s_sm_y1; picked.x2 = s_sm_x2; picked.y2 = s_sm_y2;
            if (picked.score_f32 < 0x3F666666u) picked.score_f32 = 0x3F666666u; /* >=0.90f clears 0x06303F44 */
            for (uint32_t k = 0u; k < 40u; ++k) {
                dets[k].class_id = 0u; dets[k].x1 = 0u; dets[k].y1 = 0u; dets[k].x2 = 0u; dets[k].y2 = 0u; dets[k].score_f32 = 0u;
            }
            aiaf_copy_det(&dets[mg * 10u], &picked);
            s_lock_af_valid = 1u;
        } else if (coasting && (uint32_t)(now - s_lock_last_ts) <= AIAF_COAST_AF_MS && s_lock_coast <= AIAF_COAST_AF_FR) {
            for (uint32_t k = 0u; k < 40u; ++k) {
                dets[k].class_id = 0u; dets[k].x1 = 0u; dets[k].y1 = 0u; dets[k].x2 = 0u; dets[k].y2 = 0u; dets[k].score_f32 = 0u;
            }
            uint32_t cg = (s_lock_grp < 4u) ? s_lock_grp : 2u;
            dets[cg * 10u].class_id = s_lock_cls ? s_lock_cls : 3u;
            dets[cg * 10u].x1 = s_sm_x1; dets[cg * 10u].y1 = s_sm_y1;
            dets[cg * 10u].x2 = s_sm_x2; dets[cg * 10u].y2 = s_sm_y2;
            dets[cg * 10u].score_f32 = 0x3F666666u;
            s_lock_af_valid = 1u;
        } else {
            for (uint32_t k = 0u; k < 40u; ++k) {
                dets[k].class_id = 0u; dets[k].x1 = 0u; dets[k].y1 = 0u; dets[k].x2 = 0u; dets[k].y2 = 0u; dets[k].score_f32 = 0u;
            }
            s_lock_af_valid = 0u;
        }
    }
    if (s_orig_dsp) ((aiaf_dsp_out_fn)(uintptr_t)((uintptr_t)s_orig_dsp | 1u))(hdr);
}

static void aiaf_sync_hooks(void) {
    if (!s_hook) return;
    if (s_mode > 0u) {
        if (s_hk_multi < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_CDNN_MULTI_BL,    (void *)aiaf_cdnn_multi_hook,    &s_hk_multi, &s_orig_multi);
        if (s_hk_sng   < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_CDNN_SNG_BL,      (void *)aiaf_cdnn_sng_hook,      &s_hk_sng,   &s_orig_sng);
        if (s_hk_dsp   < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_DSP_OUT_BL,       (void *)aiaf_dsp_out_hook,       &s_hk_dsp,   &s_orig_dsp);
        if (s_hk_fetch < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_HW_FACE_FETCH_BL, (void *)aiaf_hw_face_fetch_hook, &s_hk_fetch, &s_orig_fetch);
        if (s_hk_pipe2 < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_PIPE2_SUBMIT_BL,  (void *)aiaf_pipe2_submit_hook,  &s_hk_pipe2, &s_orig_pipe2);
        if (s_hk_face  < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_HW_FACE_BL,       (void *)aiaf_hw_face_hook,       &s_hk_face,  &s_orig_face);
        if (s_hk_fwin  < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_FOCUS_WIN_BL,     (void *)aiaf_focus_win_post_hook,&s_hk_fwin,  &s_orig_fwin);
        if (s_hk_take1 < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_TAKEOVER_BL1,     (void *)aiaf_takeover_hook,      &s_hk_take1, &s_orig_take1);
        if (s_hk_take2 < 0 && s_hook->hook_bl) (void)s_hook->hook_bl(AIAF_TAKEOVER_BL2,     (void *)aiaf_takeover_hook,      &s_hk_take2, &s_orig_take2);
    } else if (s_hook->hook_remove) {
        if (s_hk_take2 >= 0) { (void)s_hook->hook_remove(s_hk_take2); s_hk_take2 = S5P3_INVALID_HANDLE; s_orig_take2 = 0; }
        if (s_hk_take1 >= 0) { (void)s_hook->hook_remove(s_hk_take1); s_hk_take1 = S5P3_INVALID_HANDLE; s_orig_take1 = 0; }
        if (s_hk_fwin  >= 0) { (void)s_hook->hook_remove(s_hk_fwin);  s_hk_fwin  = S5P3_INVALID_HANDLE; s_orig_fwin  = 0; }
        if (s_hk_face  >= 0) { (void)s_hook->hook_remove(s_hk_face);  s_hk_face  = S5P3_INVALID_HANDLE; s_orig_face  = 0; }
        if (s_hk_pipe2 >= 0) { (void)s_hook->hook_remove(s_hk_pipe2); s_hk_pipe2 = S5P3_INVALID_HANDLE; s_orig_pipe2 = 0; }
        if (s_hk_fetch >= 0) { (void)s_hook->hook_remove(s_hk_fetch); s_hk_fetch = S5P3_INVALID_HANDLE; s_orig_fetch = 0; }
        if (s_hk_dsp   >= 0) { (void)s_hook->hook_remove(s_hk_dsp);   s_hk_dsp   = S5P3_INVALID_HANDLE; s_orig_dsp   = 0; }
        if (s_hk_sng   >= 0) { (void)s_hook->hook_remove(s_hk_sng);   s_hk_sng   = S5P3_INVALID_HANDLE; s_orig_sng   = 0; }
        if (s_hk_multi >= 0) { (void)s_hook->hook_remove(s_hk_multi); s_hk_multi = S5P3_INVALID_HANDLE; s_orig_multi = 0; }
        s_lock_st = AIAF_LOCK_IDLE; s_lock_af_valid = 0u;
    }
}

static void aiaf_save_kv(void) {
    if (!s_kv || s_kv_h < 0 || !s_kv->set_u32) return;
    uint32_t packed = ((uint32_t)(s_mode & 0x0Fu)) | ((uint32_t)(s_conf_lvl & 3u) << 8);
    (void)s_kv->set_u32(s_kv_h, "cfg", packed);
    if (s_kv->flush) (void)s_kv->flush();
}

static int32_t aiaf_get_mode(void *c) { (void)c; return (int32_t)s_mode; }
static int32_t aiaf_get_conf(void *c) { (void)c; return (int32_t)s_conf_lvl; }

static void aiaf_set_mode(void *c, int32_t v) {
    (void)c;
    s_mode = (uint8_t)((v < 0) ? 10 : (v > 10 ? 0 : v));
    s_lock_st = AIAF_LOCK_IDLE; s_lock_af_valid = 0u;
    aiaf_sync_hooks();
    aiaf_hot_swap(0);
    aiaf_save_kv();
}

static void aiaf_set_conf(void *c, int32_t v) {
    (void)c;
    s_conf_lvl = (uint8_t)((v < 0) ? 2 : (v > 2 ? 0 : v));
    aiaf_save_kv();
}

static void aiaf_fmt_mode(void *c, char *b, uint32_t cap) {
    (void)c;
    static const char *const k_lbl[11] = {
        "Stock", "All Subjects", "Human & Eye", "Animals", "Birds & Eye",
        "All Vehicles", "Cars", "Motorcycles", "Airplanes", "Trains", "Small Targets"
    };
    uint32_t p = 0u;
    if (b && cap) b[0] = '\0';
    aiaf_app(b, cap, &p, k_lbl[s_mode % 11u]);
}

static void aiaf_fmt_conf(void *c, char *b, uint32_t cap) {
    (void)c;
    static const char *const k_c[3] = { "Sens 0.35", "Std 0.45", "Strict 0.55" };
    uint32_t p = 0u;
    if (b && cap) b[0] = '\0';
    aiaf_app(b, cap, &p, k_c[s_conf_lvl % 3u]);
}

static void aiaf_fmt_pack(void *c, char *b, uint32_t cap) {
    (void)c;
    static const char *const k_p[6] = {
        "Stock NAND", "ALL_SUBJECTS", "SMALL_EYE", "VEHICLE", "WILDLIFE", "HUMAN_EYE"
    };
    uint32_t p = 0u;
    if (b && cap) b[0] = '\0';
    aiaf_app(b, cap, &p, k_p[s_loaded_pack % 6u]);
    aiaf_app(b, cap, &p, " #");
    aiaf_u32(b, cap, &p, s_swap_count);
}

static void aiaf_on_reload(void *c) {
    (void)c;
    aiaf_hot_swap(1);
    if (s_ui && s_ui->invalidate) s_ui->invalidate();
    if (s_ui && s_ui->toast) {
        s_ui->toast((s_loaded_pack > 0u) ? "AI AF Model Hot-Reloaded" : "Using Stock NAND Model", 1600u);
    }
}

static int aiaf_on_register(const S5P3Ctx *ctx) {
    for (uint32_t i = 0u; i < 4u; ++i) s_items[i] = S5P3_INVALID_HANDLE;
    s_hook = (const S5P3HookSvc *)ctx->query_service(S5P3_SVC_HOOK, 1u);
    s_fs   = (const S5P3FsSvc   *)ctx->query_service(S5P3_SVC_FS, 1u);
    s_sys  = (const S5P3SysSvc  *)ctx->query_service(S5P3_SVC_SYS, 1u);
    s_kv   = (const S5P3KvSvc   *)ctx->query_service(S5P3_SVC_KV, 1u);
    s_ui   = (const S5P3UiSvc   *)ctx->query_service(S5P3_SVC_UI, 1u);
    if (s_kv && s_kv->open_self) s_kv_h = s_kv->open_self();

    if (s_ui && s_ui->create_page && s_ui->register_item) {
        s_page = s_ui->create_page("AI Subject AF Models", AIAF_FOURCC);
        if (s_page >= 0) {
            S5P3UiItemSpec sp;
            for (uint32_t i = 0u; i < 4u; ++i) {
                uint8_t *raw = (uint8_t *)&sp;
                for (uint32_t k = 0u; k < sizeof(sp); ++k) raw[k] = 0u;
                sp.plugin_fourcc = AIAF_FOURCC;
                sp.item_id = (uint16_t)(i + 1u);
                if (i == 0u) {
                    sp.kind = 1u; sp.label = "Subject Mode"; sp.enum_count = 11u;
                    sp.get_val = aiaf_get_mode; sp.set_val = aiaf_set_mode; sp.format_val = aiaf_fmt_mode;
                } else if (i == 1u) {
                    sp.kind = 1u; sp.label = "Confidence Gate"; sp.enum_count = 3u;
                    sp.get_val = aiaf_get_conf; sp.set_val = aiaf_set_conf; sp.format_val = aiaf_fmt_conf;
                } else if (i == 2u) {
                    sp.kind = 5u; sp.label = "Loaded Model"; sp.format_val = aiaf_fmt_pack;
                } else {
                    sp.kind = 3u; sp.label = "Hot-Reload SD Model"; sp.on_action = aiaf_on_reload;
                }
                s_items[i] = s_ui->register_item(s_page, &sp);
            }
        }
    }
    return 0;
}

static void aiaf_on_config_ready(const S5P3Ctx *ctx) {
    (void)ctx;
    if (s_kv && s_kv_h >= 0 && s_kv->get_u32) {
        uint32_t packed = 0u;
        if (s_kv->get_u32(s_kv_h, "cfg", &packed) == 0) {
            uint8_t m = (uint8_t)(packed & 0x0Fu);
            s_mode = (m < 11u) ? m : 0u;
            uint8_t cl = (uint8_t)((packed >> 8) & 3u);
            s_conf_lvl = (cl <= 2u) ? cl : 1u;
        }
    }
    if (s_mode > 0u) {
        aiaf_sync_hooks();
        aiaf_hot_swap(0);
    }
}

static void aiaf_on_deinit(const S5P3Ctx *ctx, s5p3_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    s_mode = 0u;
    if (s_loaded_pack != 0u) aiaf_hot_swap(1);
    aiaf_sync_hooks();
    if (s_ui && s_ui->unregister_item) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (s_items[i] >= 0) { s_ui->unregister_item(s_items[i]); s_items[i] = S5P3_INVALID_HANDLE; }
        }
    }
    s_page = S5P3_INVALID_HANDLE;
    s_kv_h = S5P3_INVALID_HANDLE;
}

static const S5P3Desc g_aiaf_desc = {
    .magic = S5P3_DESC_MAGIC, .abi_major = S5P3_ABI_MAJOR, .name = "AIAF", .flags = 0u,
    .on_register = aiaf_on_register, .on_config_ready = aiaf_on_config_ready, .on_deinit = aiaf_on_deinit,
};

__attribute__((section(".text.entry"), used))
const S5P3Desc *s5_plugin_entry(void) { return &g_aiaf_desc; }
