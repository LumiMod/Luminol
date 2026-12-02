/* S5_ALLOW_NEON */
/* High-Precision 17^3 Direct-YCbCr SOOC JPEG LUT Plugin (lut17.s5p)
 *
 * Key upgrades over legacy 9^3 6-bit 0xBEEF JPEG baking:
 *   1. True 17^3 (4,913-node) full 8-bit Direct-YCbCr->YCbCr tetrahedral interpolation
 *      (exact bit-accurate identity across 0..255, neutral chroma 128 on grid node 8).
 *   2. ARMv7-A NEON SIMD 16-pixel branchless tetrahedral kernel (hardware-verified 15/15
 *      PASS on real DC-S5 Cortex-A7 VFPv4-D32 + RTOS full D0..D31 context save) +
 *      4.8 KB L1-resident Y-only odd-pixel LUT + per-row L1 D-Cache streaming + PLD prefetch.
 *   3. Optional 2x2 Bayer ordered spatial dithering on the 4-bit tetrahedral remainder
 *      (eliminates 8-bit banding in smooth skies & skin tones, zero noise on flat areas).
 *   4. Zero-overhead LUT strength blending (0..100%) pre-baked into both 17^3 JPEG LUT
 *      and 9^3 0xBEEF Live View ISP table (works for ALL built-in presets & SD .S5L slots!).
 *   5. Direct CDU Hardware JPEG Encoder hooks (03_program @ 0x06890D38 & 0x0677A6E6) with
 *      Pass-2 rate-control deduplication (zero double-baking, zero 07_postboot3 touches).
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "s5_prof.h"
#include "common/s5_photo_cdu.h"
#include "common/s5_lv_lut.h"
#include "common/s5_smp_pool.h"
#include <arm_neon.h>

#define ADDR_LIVE_CLOCK        0x08AA047Au /* Verified 0x06795EBE: u16 yr, u8 mon,day,hr,min,sec */

#define FOURCC_LUT17           0x3731544Cu /* "LT17" */

/* S5L1 binary container layout (17^3 = 22,660 B, 33^3 = 146,756 B, 32B-aligned blocks) */
#define S5L_MAGIC              0x314C3553u /* "S5L1" */
#define S5L_VERSION            1u
#define S5L_FLAG_BEEF9         0x01u
#define S5L_FLAG_YCBCR17       0x02u
#define S5L_FLAG_YCBCR33       0x04u
#define S5L_HEADER_SIZE        64u
#define S5L_BEEF9_WORDS        1472u       /* 2,944 B (32B aligned) */
#define S5L_YCBCR17_NODES      (17u * 17u * 17u) /* 4,913  (19,652 B) */
#define S5L_YCBCR33_NODES      (33u * 33u * 33u) /* 35,937 (143,748 B) */
#define S5L17_TOTAL_SIZE       (S5L_HEADER_SIZE + S5L_BEEF9_WORDS * 2u + S5L_YCBCR17_NODES * 4u)
#define S5L33_TOTAL_SIZE       (S5L_HEADER_SIZE + S5L_BEEF9_WORDS * 2u + S5L_YCBCR33_NODES * 4u)

#define MODE_OFF               0
#define MAX_SD_LUTS            256u
#define AUTO_SCAN_MAX          100u
#define AUTO_SCAN_MISS_LIMIT   3u
#define AUTO_SCAN_EMPTY_LIMIT  2u
#define IO_CHUNK_SIZE          4096u
#define S5L_CACHE_MAGIC        0x48434143u /* "CACH" stored inside S5LHeader.reserved[0..19] */

enum {
    LUT_FMT_S5L  = 0u,
    LUT_FMT_VLT  = 1u,
    LUT_FMT_CUBE = 2u,
};

typedef struct {
    char    fname[S5_DIR_NAME_MAX]; /* FAT32 8.3 or exFAT long filename (*.S5L / *.VLT / *.CUB / *.CUBE) */
    uint8_t drv;                    /* 0='A', 1='B' */
    uint8_t grid;                   /* Target Direct-YCbCr grid: 17 or 33 */
    uint8_t fmt;                    /* LUT_FMT_* */
    uint8_t pad;
    char    title[24];              /* Display title from S5L1 header or TITLE "..." */
} S5LutEntry;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t crc32;
    char     title[24];
    uint8_t  reserved[24];
} S5LHeader;

typedef struct {
    uint32_t magic;      /* S5L_CACHE_MAGIC ("CACH") */
    uint32_t src_size;   /* Exact byte size of source .VLT / .CUB / .CUBE */
    uint32_t head_crc;   /* CRC32 of first min(src_size, 4096) bytes */
    uint32_t tail_crc;   /* CRC32 of last min(src_size, 4096) bytes */
    uint32_t src_grid;   /* Parsed source 3D grid dimension (e.g. 17, 33, 65) */
} S5LCacheMeta;

typedef struct {
    S5LHeader hdr;
    uint16_t  beef9[S5L_BEEF9_WORDS];      /* +0x0040 (2,944 B, 32B aligned, pristine 100%) */
    uint32_t  ycbcr[S5L_YCBCR33_NODES];    /* +0x0BC0 (143,748 B, active strength-blended) */
    uint32_t  ycbcr_raw[S5L_YCBCR33_NODES];/* +0x23D44 (143,748 B, pristine 100% cache) */
    uint8_t   tail_pad64[56];              /* Pad total size to 64B D-Cache line alignment */
} S5LLoadBuf;

#define DIAG_RING_MAX 16u

typedef struct {
    uint8_t  site;      /* 'A' or 'B' */
    uint8_t  ch;
    uint8_t  status;    /* 0=OK(baked), 1=off, 2=style, 3=packed/sz, 4=addr, 5=dup, 6=partial, 7=est_skip */
    uint8_t  fmt_48;    /* 0=4:2:0, !=0=4:2:2 */
    uint16_t w;
    uint16_t h;
    uint16_t ys;
    uint16_t cs;
    uint32_t y_addr;
    uint32_t c_addr;
    uint32_t y_va;
    uint8_t  packed;
    uint8_t  fmt_44;
    uint8_t  grid;      /* 0=stamp-only, 17=17^3, 33=33^3 */
    uint8_t  cached;
    uint32_t y_sample;  /* first 4 bytes of Y plane */
    uint32_t c_sample;  /* first 4 bytes of C plane */
    uint32_t dt_ms;     /* RTOS 1ms wall-clock duration for this encode pass */
} Lut17DiagRec;

enum {
    PROF_PH_INV  = 0u,
    PROF_PH_PIX  = 1u,
    PROF_PH_CLN  = 2u,
    PROF_PH_WAIT = 3u,
    PROF_PH_STMP = 4u,
    PROF_PH_CNT  = 5u,
};

typedef struct {
    uint64_t cyc_inv;
    uint64_t cyc_pix;
    uint64_t cyc_cln;
} Lut17StripProf;

typedef struct {
    uint32_t        y_va;
    uint32_t        c_va;
    uint32_t        w;
    uint32_t        ys;
    uint32_t        cs;
    int             y_cached;
    int             c_cached;
    int             use_dith;
    uint32_t        dith_mul;
    uint32_t        dith_add;
    uint8_t         grid;
    Lut17StripProf *main_prof;
} S5LutStripCtx;

/* ============================================================================
 * Persistent Static State (.bss — keeps RTOS stack tiny & hook next slots valid)
 * ============================================================================ */
static const S5CoreApi *s_api           = 0;
static S5PhotoHandle    s_photo_h       = S5_PHOTO_INVALID_HANDLE;
static s5_lv_style_fn   s_next_hlg      = 0;
static s5_lv_style_fn   s_next_style    = 0;
static s5_lv_apply_fn   s_next_lv_apply = 0;
static S5HookId         s_id_hlg        = S5_HOOK_INVALID_ID;
static S5HookId         s_id_style      = S5_HOOK_INVALID_ID;
static S5HookId         s_id_lv_apply   = S5_HOOK_INVALID_ID;

/* Managed DRAM heap buffer for active 17^3 / 33^3 LUT (146.8 KB allocated lazily via api->heap_alloc
 * so lut17.s5p shrinks from 204 KB -> ~57 KB in RWX Arena, and consumes 0 B when no .S5L is loaded!) */
static S5LLoadBuf      *s_lut_buf     = 0;
static S5LHeader        s_scan_hdr    __attribute__((aligned(64)));
static uint8_t          s_io_buf[IO_CHUNK_SIZE]   __attribute__((aligned(64)));
static uint8_t          s_tail_buf[IO_CHUNK_SIZE] __attribute__((aligned(64)));
static uint16_t         s_beef_act[S5L_BEEF9_WORDS]   __attribute__((aligned(64)));
static uint8_t          s_lut17_y[S5L_YCBCR17_NODES]  __attribute__((aligned(64)));
static uint32_t         s_w_stk[2][1024]              __attribute__((aligned(64)));
static char             s_log_buf[4096] __attribute__((aligned(64)));
static S5LutEntry       s_catalog[MAX_SD_LUTS];
static uint32_t         s_catalog_cnt = 0u;

enum {
    PICKER_KEY_AF_MODE  = 0, /* Default: Rear [•] AF Mode / Focus Point (b0 0x00020000) */
    PICKER_KEY_FN1_DEL  = 1, /* Rear [🗑/↩/Fn1] button in Live View ONLY (b0 0x00000080) */
    PICKER_KEY_FN2      = 2, /* Front lens-side Fn2 button (b0 0x00100000) */
    PICKER_KEY_DISP     = 3, /* DISP button (b0 0x00000040) */
    PICKER_KEY_OFF      = 4, /* Disabled */
};

/* User-configurable settings (auto-persisted via DevKit UI KV) */
static int32_t          s_enabled     = 1;
static int32_t          s_mode        = 1;   /* 0=OFF, 1..s_catalog_cnt = active SD LUT */
static int32_t          s_strength    = 100; /* 0..100% */
static int32_t          s_dither      = 1;   /* 2x2 Bayer ordered dithering */
static int32_t          s_all_styles  = 1;   /* 1=all photo styles, 0=V-Log & Custom 1..10 only */
static int32_t          s_lv_sync     = 0;   /* Optional Live View ISP 0xBEEF sync (default OFF) */
static int32_t          s_stamp_fmt   = 0;   /* 0=OFF, 1..6 = Retro Quartz Red Date Stamp format */
static int32_t          s_stamp_size  = 1;   /* 0=Small, 1=Medium(default), 2=Large */
static int32_t          s_smp_en      = 1;   /* 3-Core SMP multi-threading (toggleable for A/B) */
static int32_t          s_picker_key  = PICKER_KEY_AF_MODE; /* Live View LUT picker hotkey */

static S5UiHandle       s_hud_h       = S5_UI_INVALID_HANDLE;
static S5KeyHandle      s_key_h       = S5_KEY_INVALID_HANDLE;
static S5KeyHandle      s_act_h       = S5_KEY_INVALID_HANDLE;
static uint8_t          s_picker_open = 0u;
static uint16_t         s_picker_scroll = 0u;

/* Runtime telemetry & shared Photo Pipeline SDK state (LV / SMP) */
static uint8_t          s_lut_ready    = 0u;
static uint8_t          s_lut_grid     = 17u; /* 17 or 33 */
static uint8_t          s_beef_ready   = 0u;
static uint8_t          s_sd_err       = 0u;  /* 0=ok, 1=open fail, 2=hdr/size bad, 3=crc bad */
static uint8_t          s_loaded_drv   = 0u;  /* 0='A', 1='B' */
static uint8_t          s_last_rebaked = 0u;  /* 1 if last load performed a runtime .VLT/.CUB/.CUBE rebake */
static uint32_t         s_calls_a      = 0u;
static uint32_t         s_calls_b      = 0u;
static uint32_t         s_jpg_hits     = 0u;
static uint32_t         s_last_skip    = 0u; /* 0=none/ok, 1=off, 2=style, 7=est_skip */
static uint32_t         s_last_w       = 0u;
static uint32_t         s_last_h       = 0u;
static char             s_active_title[24];

static S5ProfSession    s_cur_prof;
static S5LvLutState     s_lv;
static S5SmpPool        s_smp         __attribute__((aligned(64)));

/* Lock-free in-RAM diagnostic ring & hardware micro-profiler (flushed ONLY on UI click) */
static Lut17DiagRec     s_diag_ring[DIAG_RING_MAX];
static uint32_t         s_diag_wr     = 0u;
static S5ProfSession    s_prof;

/* ============================================================================
 * Small Zero-Dependency Helpers (Strict Alignment Safe)
 * ============================================================================ */

static inline uint8_t clamp_u8(int32_t v) {
    uint32_t out;
    __asm__("usat %0, #8, %1" : "=r"(out) : "r"(v));
    return (uint8_t)out;
}

static inline uint32_t get32_le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void mem_copy_u8(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; ++i)
        d[i] = s[i];
}

static void mem_zero_u8(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i)
        d[i] = 0u;
}

static void str_copy(char *dst, const char *src, uint32_t cap) {
    if (cap == 0u) return;
    uint32_t i = 0u;
    while (src[i] && i + 1u < cap) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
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

static void str_append_i32(char *dst, uint32_t *pos, uint32_t cap, int32_t v) {
    if (v < 0) {
        if (*pos + 1u < cap) dst[(*pos)++] = '-';
        dst[*pos] = '\0';
        str_append_u32(dst, pos, cap, (uint32_t)(-(v + 1)) + 1u);
    } else {
        str_append_u32(dst, pos, cap, (uint32_t)v);
    }
}

/* Compact IEEE 802.3 CRC32 (nibble-table, 64 B rodata, zero stack overhead) */
static uint32_t calc_crc32_step(uint32_t crc, const uint8_t *data, uint32_t len) {
    static const uint32_t LUT[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ LUT[crc & 0xFu];
        crc = (crc >> 4) ^ LUT[crc & 0xFu];
    }
    return crc;
}

static uint32_t calc_crc32(const uint8_t *data, uint32_t len) {
    return ~calc_crc32_step(0xFFFFFFFFu, data, len);
}

static void str_append_hex32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    static const char HEX[] = "0123456789ABCDEF";
    for (int sh = 28; sh >= 0; sh -= 4) {
        if (*pos + 1u < cap)
            dst[(*pos)++] = HEX[(v >> sh) & 0xFu];
    }
    dst[*pos] = '\0';
}

/* ============================================================================
 * 9^3 0xBEEF Live View ISP Packer + 17^3 Strength Blender (Pure Integer)
 * ============================================================================ */

/* Verified Panasonic DC-S5 V2.9 (MC801) 0x06E39EB4 9^3 octant slot map */
static const uint16_t BEEF9_SLOT_OFF[729] = {
    0, 125, 1, 126, 2, 127, 3, 128, 96, 405, 505, 406, 506, 407, 507, 408,
    508, 485, 16, 141, 17, 142, 18, 143, 19, 144, 100, 421, 521, 422, 522, 423,
    523, 424, 524, 489, 32, 157, 33, 158, 34, 159, 35, 160, 104, 437, 537, 438,
    538, 439, 539, 440, 540, 493, 48, 173, 49, 174, 50, 175, 51, 176, 108, 453,
    553, 454, 554, 455, 555, 456, 556, 497, 64, 189, 65, 190, 66, 191, 67, 192,
    116, 225, 325, 226, 326, 227, 327, 228, 328, 305, 585, 665, 586, 666, 587, 667,
    588, 668, 649, 241, 341, 242, 342, 243, 343, 244, 344, 309, 601, 681, 602, 682,
    603, 683, 604, 684, 653, 257, 357, 258, 358, 259, 359, 260, 360, 313, 617, 697,
    618, 698, 619, 699, 620, 700, 657, 273, 373, 274, 374, 275, 375, 276, 376, 317,
    633, 713, 634, 714, 635, 715, 636, 716, 661, 289, 389, 290, 390, 291, 391, 292,
    392, 321, 4, 129, 5, 130, 6, 131, 7, 132, 97, 409, 509, 410, 510, 411,
    511, 412, 512, 486, 20, 145, 21, 146, 22, 147, 23, 148, 101, 425, 525, 426,
    526, 427, 527, 428, 528, 490, 36, 161, 37, 162, 38, 163, 39, 164, 105, 441,
    541, 442, 542, 443, 543, 444, 544, 494, 52, 177, 53, 178, 54, 179, 55, 180,
    109, 457, 557, 458, 558, 459, 559, 460, 560, 498, 68, 193, 69, 194, 70, 195,
    71, 196, 117, 229, 329, 230, 330, 231, 331, 232, 332, 306, 589, 669, 590, 670,
    591, 671, 592, 672, 650, 245, 345, 246, 346, 247, 347, 248, 348, 310, 605, 685,
    606, 686, 607, 687, 608, 688, 654, 261, 361, 262, 362, 263, 363, 264, 364, 314,
    621, 701, 622, 702, 623, 703, 624, 704, 658, 277, 377, 278, 378, 279, 379, 280,
    380, 318, 637, 717, 638, 718, 639, 719, 640, 720, 662, 293, 393, 294, 394, 295,
    395, 296, 396, 322, 8, 133, 9, 134, 10, 135, 11, 136, 98, 413, 513, 414,
    514, 415, 515, 416, 516, 487, 24, 149, 25, 150, 26, 151, 27, 152, 102, 429,
    529, 430, 530, 431, 531, 432, 532, 491, 40, 165, 41, 166, 42, 167, 43, 168,
    106, 445, 545, 446, 546, 447, 547, 448, 548, 495, 56, 181, 57, 182, 58, 183,
    59, 184, 110, 461, 561, 462, 562, 463, 563, 464, 564, 499, 72, 197, 73, 198,
    74, 199, 75, 200, 118, 233, 333, 234, 334, 235, 335, 236, 336, 307, 593, 673,
    594, 674, 595, 675, 596, 676, 651, 249, 349, 250, 350, 251, 351, 252, 352, 311,
    609, 689, 610, 690, 611, 691, 612, 692, 655, 265, 365, 266, 366, 267, 367, 268,
    368, 315, 625, 705, 626, 706, 627, 707, 628, 708, 659, 281, 381, 282, 382, 283,
    383, 284, 384, 319, 641, 721, 642, 722, 643, 723, 644, 724, 663, 297, 397, 298,
    398, 299, 399, 300, 400, 323, 12, 137, 13, 138, 14, 139, 15, 140, 99, 417,
    517, 418, 518, 419, 519, 420, 520, 488, 28, 153, 29, 154, 30, 155, 31, 156,
    103, 433, 533, 434, 534, 435, 535, 436, 536, 492, 44, 169, 45, 170, 46, 171,
    47, 172, 107, 449, 549, 450, 550, 451, 551, 452, 552, 496, 60, 185, 61, 186,
    62, 187, 63, 188, 111, 465, 565, 466, 566, 467, 567, 468, 568, 500, 76, 201,
    77, 202, 78, 203, 79, 204, 119, 237, 337, 238, 338, 239, 339, 240, 340, 308,
    597, 677, 598, 678, 599, 679, 600, 680, 652, 253, 353, 254, 354, 255, 355, 256,
    356, 312, 613, 693, 614, 694, 615, 695, 616, 696, 656, 269, 369, 270, 370, 271,
    371, 272, 372, 316, 629, 709, 630, 710, 631, 711, 632, 712, 660, 285, 385, 286,
    386, 287, 387, 288, 388, 320, 645, 725, 646, 726, 647, 727, 648, 728, 664, 301,
    401, 302, 402, 303, 403, 304, 404, 324, 80, 205, 81, 206, 82, 207, 83, 208,
    120, 469, 569, 470, 570, 471, 571, 472, 572, 501, 84, 209, 85, 210, 86, 211,
    87, 212, 121, 473, 573, 474, 574, 475, 575, 476, 576, 502, 88, 213, 89, 214,
    90, 215, 91, 216, 122, 477, 577, 478, 578, 479, 579, 480, 580, 503, 92, 217,
    93, 218, 94, 219, 95, 220, 123, 481, 581, 482, 582, 483, 583, 484, 584, 504,
    112, 221, 113, 222, 114, 223, 115, 224, 124
};

/* Pack active 9^3 0xBEEF ISP Live View table from pristine s_lut_buf->beef9 (100% or
 * fast RGB linear blend at <100% strength), falling back to YCbCr sampling if needed.
 * Keeps s_beef_act[0..1] == {0xBEEF, 1} intact throughout rebuilds and cleans D-Cache. */
static void rebuild_beef9_active(void) {
    if (!s_lut_ready || !s_lut_buf) {
        s_beef_ready = 0u;
        return;
    }

    int32_t pct = s_strength;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    if ((s_lut_buf->hdr.flags & S5L_FLAG_BEEF9) != 0u &&
        s_lut_buf->beef9[0] == 0xBEEFu && s_lut_buf->beef9[1] == 1u) {
        if (pct == 100) {
            for (uint32_t i = 2u; i < S5L_BEEF9_WORDS; ++i)
                s_beef_act[i] = s_lut_buf->beef9[i];
        } else {
            uint32_t alpha = (uint32_t)((pct * 256 + 50) / 100);
            uint32_t inv   = 256u - alpha;
            for (uint32_t i = 2u + 729u * 2u; i < S5L_BEEF9_WORDS; ++i)
                s_beef_act[i] = 0u;
            for (uint32_t bi = 0u; bi < 9u; ++bi) {
                uint32_t id_b6 = (bi * 63u + 4u) >> 3;
                for (uint32_t gi = 0u; gi < 9u; ++gi) {
                    uint32_t id_g6 = (gi * 63u + 4u) >> 3;
                    for (uint32_t ri = 0u; ri < 9u; ++ri) {
                        uint32_t id_r6 = (ri * 63u + 4u) >> 3;
                        uint32_t slot = BEEF9_SLOT_OFF[bi * 81u + gi * 9u + ri];
                        uint32_t w0 = s_lut_buf->beef9[2u + slot * 2u];
                        uint32_t w1 = s_lut_buf->beef9[2u + slot * 2u + 1u];
                        uint32_t r6 = (((w0 & 0x3Fu) * alpha) + id_r6 * inv + 128u) >> 8;
                        uint32_t b6 = ((((w0 >> 6) & 0x3Fu) * alpha) + id_b6 * inv + 128u) >> 8;
                        uint32_t g6_raw = ((w0 >> 12) & 0x0Fu) | ((w1 & 0x03u) << 4);
                        uint32_t g6 = ((g6_raw * alpha) + id_g6 * inv + 128u) >> 8;
                        s_beef_act[2u + slot * 2u]      = (uint16_t)((r6 & 0x3Fu) | ((b6 & 0x3Fu) << 6) | ((g6 & 0x0Fu) << 12));
                        s_beef_act[2u + slot * 2u + 1u] = (uint16_t)((g6 >> 4) & 0x03u);
                    }
                }
            }
        }
        s_beef_act[0] = 0xBEEFu;
        s_beef_act[1] = 1u;
        __asm__ volatile("dmb sy" ::: "memory");
        if (s_api && s_api->dcache_clean)
            s_api->dcache_clean((uint32_t)(uintptr_t)&s_beef_act[0], S5L_BEEF9_WORDS * 2u);
        s_lv.pending_dirty = 1u;
        s_beef_ready = 1u;
        return;
    }

    /* Fallback path: bake 9^3 0xBEEF from active 17^3 or 33^3 s_lut_buf->ycbcr */
    for (uint32_t i = 2u + 729u * 2u; i < S5L_BEEF9_WORDS; ++i)
        s_beef_act[i] = 0u;

    const int is33     = (s_lut_grid == 33u);
    const uint32_t scb = is33 ? 33u : 17u;
    const uint32_t scr = is33 ? 1089u : 289u;
    const uint32_t sdg = scr + scb + 1u;
    const uint32_t sh  = is33 ? 3u : 4u;
    const uint32_t msk = is33 ? 7u : 15u;
    const uint32_t thr = is33 ? 252u : 248u;
    const uint32_t scl = is33 ? 8u : 16u;
    const uint32_t rnd = is33 ? 4u : 8u;

    for (uint32_t bi = 0u; bi < 9u; ++bi) {
        int32_t b = (int32_t)((bi == 8u) ? 255u : (bi << 5));
        for (uint32_t gi = 0u; gi < 9u; ++gi) {
            int32_t g = (int32_t)((gi == 8u) ? 255u : (gi << 5));
            for (uint32_t ri = 0u; ri < 9u; ++ri) {
                int32_t r = (int32_t)((ri == 8u) ? 255u : (ri << 5));
                uint32_t y_u  = (uint32_t)clamp_u8((77 * r + 150 * g + 29 * b + 128) >> 8);
                uint32_t cb_u = (uint32_t)clamp_u8(((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128);
                uint32_t cr_u = (uint32_t)clamp_u8(((128 * r - 107 * g - 21 * b + 128) >> 8) + 128);

                const uint32_t *p = s_lut_buf->ycbcr + (cr_u >> sh) * scr + (cb_u >> sh) * scb + (y_u >> sh);
                uint32_t yw  = (y_u  & msk) + (y_u  >= thr ? 1u : 0u);
                uint32_t cbw = (cb_u & msk) + (cb_u >= thr ? 1u : 0u);
                uint32_t crw = (cr_u & msk) + (cr_u >= thr ? 1u : 0u);
                uint32_t v0 = p[0], v3 = p[sdg], v1, v2, w1, w2, w3;
                if (cbw >= crw) {
                    if (yw >= cbw)      { v1 = p[1];   v2 = p[scb + 1u]; w1 = yw;  w2 = cbw; w3 = crw; }
                    else if (yw >= crw) { v1 = p[scb]; v2 = p[scb + 1u]; w1 = cbw; w2 = yw;  w3 = crw; }
                    else                { v1 = p[scb]; v2 = p[scr + scb]; w1 = cbw; w2 = crw; w3 = yw;  }
                } else {
                    if (yw >= crw)      { v1 = p[1];   v2 = p[scr + 1u]; w1 = yw;  w2 = crw; w3 = cbw; }
                    else if (yw >= cbw) { v1 = p[scr]; v2 = p[scr + 1u]; w1 = crw; w2 = yw;  w3 = cbw; }
                    else                { v1 = p[scr]; v2 = p[scr + scb]; w1 = crw; w2 = cbw; w3 = yw;  }
                }
                uint32_t k0 = scl - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
                uint32_t ycr = (v0 & 0x00FF00FFu) * k0 + (v1 & 0x00FF00FFu) * k1 +
                               (v2 & 0x00FF00FFu) * k2 + (v3 & 0x00FF00FFu) * k3 + (rnd | (rnd << 16));
                uint32_t cbv = ((v0 >> 8) & 0xFFu) * k0 + ((v1 >> 8) & 0xFFu) * k1 +
                               ((v2 >> 8) & 0xFFu) * k2 + ((v3 >> 8) & 0xFFu) * k3 + rnd;

                int32_t yo  = (int32_t)((ycr >> sh) & 0xFFu);
                int32_t cbo = (int32_t)((cbv >> sh) & 0xFFu) - 128;
                int32_t cro = (int32_t)((ycr >> (16u + sh)) & 0xFFu) - 128;

                uint32_t ro = (uint32_t)clamp_u8(yo + ((359 * cro + 128) >> 8));
                uint32_t go = (uint32_t)clamp_u8(yo - ((88 * cbo + 183 * cro + 128) >> 8));
                uint32_t bo = (uint32_t)clamp_u8(yo + ((454 * cbo + 128) >> 8));

                uint32_t r6 = (ro * 63u + 127u) / 255u;
                uint32_t g6 = (go * 63u + 127u) / 255u;
                uint32_t b6 = (bo * 63u + 127u) / 255u;
                uint32_t slot = BEEF9_SLOT_OFF[bi * 81u + gi * 9u + ri];
                s_beef_act[2u + slot * 2u]      = (uint16_t)((r6 & 0x3Fu) | ((b6 & 0x3Fu) << 6) | ((g6 & 0x0Fu) << 12));
                s_beef_act[2u + slot * 2u + 1u] = (uint16_t)((g6 >> 4) & 0x03u);
            }
        }
    }
    s_beef_act[0] = 0xBEEFu;
    s_beef_act[1] = 1u;
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)&s_beef_act[0], S5L_BEEF9_WORDS * 2u);
    s_lv.pending_dirty = 1u;
    s_beef_ready = 1u;
}

/* Blend pristine s_lut_buf->ycbcr_raw -> active s_lut_buf->ycbcr according to s_strength (0..100%)
 * without mutating ycbcr_raw (zero SD re-read or .VLT/.CUBE re-bake on strength adjustment). */
static void rebuild_active_lut(void) {
    if (!s_lut_ready || !s_lut_buf) {
        s_beef_ready = 0u;
        return;
    }

    int32_t pct = s_strength;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    const uint32_t grid = (s_lut_grid == 33u) ? 33u : 17u;
    const uint32_t sh   = (grid == 33u) ? 3u : 4u;

    if (pct == 100) {
        const uint32_t nodes = grid * grid * grid;
        for (uint32_t i = 0u; i < nodes; ++i) {
            uint32_t v = s_lut_buf->ycbcr_raw[i];
            s_lut_buf->ycbcr[i] = v;
            if (grid == 17u)
                s_lut17_y[i] = (uint8_t)(v & 0xFFu);
        }
        rebuild_beef9_active();
        return;
    }

    uint32_t alpha = (uint32_t)((pct * 256 + 50) / 100);
    uint32_t inv   = 256u - alpha;
    uint32_t idx   = 0u;

    for (uint32_t cr_i = 0u; cr_i < grid; ++cr_i) {
        uint32_t id_cr = (cr_i == grid - 1u) ? 255u : (cr_i << sh);
        for (uint32_t cb_i = 0u; cb_i < grid; ++cb_i) {
            uint32_t id_cb = (cb_i == grid - 1u) ? 255u : (cb_i << sh);
            for (uint32_t y_i = 0u; y_i < grid; ++y_i) {
                uint32_t id_y = (y_i == grid - 1u) ? 255u : (y_i << sh);
                uint32_t raw  = s_lut_buf->ycbcr_raw[idx];
                uint32_t ry   = raw & 0xFFu;
                uint32_t rcb  = (raw >> 8) & 0xFFu;
                uint32_t rcr  = (raw >> 16) & 0xFFu;

                uint32_t oy   = (ry * alpha + id_y * inv + 128u) >> 8;
                uint32_t ocb  = (rcb * alpha + id_cb * inv + 128u) >> 8;
                uint32_t ocr  = (rcr * alpha + id_cr * inv + 128u) >> 8;
                if (grid == 17u)
                    s_lut17_y[idx] = (uint8_t)oy;
                s_lut_buf->ycbcr[idx++] = (oy & 0xFFu) | ((ocb & 0xFFu) << 8) | ((ocr & 0xFFu) << 16);
            }
        }
    }
    rebuild_beef9_active();
}

/* ============================================================================
 * Optional Live View ISP 3D-LUT Hardware Sync (via common/s5_lv_lut.h)
 * ============================================================================ */

static int lv_lut_should_enable(uint32_t style) {
    return s_lv_sync && s_enabled && s_mode != MODE_OFF &&
           s_strength > 0 && s_beef_ready &&
           s5_lv_lut_beef_valid(&s_lv) &&
           s5_photo_style_matches_lut((uint8_t)style, s_all_styles);
}

static void sync_liveview_isp(void) {
    uint32_t style = s5_lv_read_photo_style(&s_lv);
    s5_lv_lut_sync(&s_lv, lv_lut_should_enable(style));
}

/* ============================================================================
 * Dynamic SD LUT Catalog (.S5L / .VLT / .CUB / exFAT .CUBE, up to 256 slots)
 * + Streaming Fixed-Point Runtime Rebaker & Persistent A:\LUT\CACHE\*.S5L
 * ============================================================================ */

static char ascii_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

static int str_cmp_ci(const char *a, const char *b) {
    while (*a && *b) {
        uint8_t ca = (uint8_t)ascii_upper(*a);
        uint8_t cb = (uint8_t)ascii_upper(*b);
        if (ca != cb)
            return (ca < cb) ? -1 : 1;
        ++a; ++b;
    }
    if (*a == '\0' && *b == '\0') return 0;
    return (*a == '\0') ? -1 : 1;
}

static int str_eq_ci(const char *a, const char *b) {
    return str_cmp_ci(a, b) == 0;
}

static int has_stream_fs(void) {
    return (s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, file_close) + sizeof(s_api->file_close)) &&
            s_api->file_open && s_api->file_read && s_api->file_seek && s_api->file_close) ? 1 : 0;
}

static int has_dir_list(void) {
    return (s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, dir_list) + sizeof(s_api->dir_list)) &&
            s_api->dir_list != 0) ? 1 : 0;
}

/* Validate & normalize *.S5L / *.VLT / *.CUB (8.3 FAT32) or exFAT long filenames (<= 63 chars).
 * Sets *out_fmt to LUT_FMT_* and preserves exact filename case when upper_ascii == 0 (for dir_list). */
static int norm_lut_name(const char *in, char out[S5_DIR_NAME_MAX], uint8_t *out_fmt, int upper_ascii) {
    if (!in || in[0] == '\0' || in[0] == '.')
        return 0;

    uint32_t len = 0u;
    uint32_t last_dot = 0xFFFFFFFFu;
    while (in[len] != '\0') {
        char c = in[len];
        if (c == '\\' || c == '/' || c == ':' || (uint8_t)c < 0x20u || (uint8_t)c >= 0x7Fu)
            return 0;
        if (c == '.')
            last_dot = len;
        if (len + 1u >= S5_DIR_NAME_MAX)
            return 0;
        out[len] = upper_ascii ? ascii_upper(c) : c;
        len++;
    }
    out[len] = '\0';

    if (last_dot == 0xFFFFFFFFu || last_dot == 0u)
        return 0;
    uint32_t ext_off = last_dot + 1u;
    uint32_t ext_len = len - ext_off;
    const char *e = in + ext_off;
    char e0 = ascii_upper(e[0]);
    char e1 = ascii_upper(e[1]);
    char e2 = ascii_upper(e[2]);
    char e3 = (ext_len == 4u) ? ascii_upper(e[3]) : '\0';

    if (ext_len == 3u && e0 == 'S' && e1 == '5' && e2 == 'L') {
        if (out_fmt) *out_fmt = LUT_FMT_S5L;
        return 1;
    }
    if (ext_len == 3u && e0 == 'V' && e1 == 'L' && e2 == 'T') {
        if (out_fmt) *out_fmt = LUT_FMT_VLT;
        return 1;
    }
    if ((ext_len == 3u && e0 == 'C' && e1 == 'U' && e2 == 'B') ||
        (ext_len == 4u && e0 == 'C' && e1 == 'U' && e2 == 'B' && e3 == 'E')) {
        if (out_fmt) *out_fmt = LUT_FMT_CUBE;
        return 1;
    }
    return 0;
}

static void build_lut_path(char dst[80], uint8_t drv, const char *fname) {
    uint32_t pos = 0u;
    dst[pos++] = (drv == 0u) ? 'A' : 'B';
    dst[pos++] = ':';
    dst[pos++] = '\\';
    dst[pos++] = 'L';
    dst[pos++] = 'U';
    dst[pos++] = 'T';
    dst[pos++] = '\\';
    for (uint32_t i = 0u; fname[i] && pos < 79u; ++i)
        dst[pos++] = fname[i];
    dst[pos] = '\0';
}

static int is_fat83_stem_char(char c) {
    char u = ascii_upper(c);
    return (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_' || u == '-';
}

/* Deterministic strict FAT32 8.3 cache path: <A|B>:\LUT\CACHE\<stem+tag>.S5L (stem <= 8 [A-Z0-9_-]) */
static void build_cache_path(char dst[32], uint8_t drv, const char *fname, uint8_t fmt) {
    static const char HEX[] = "0123456789ABCDEF";
    uint32_t pos = 0u;
    dst[pos++] = (drv == 0u) ? 'A' : 'B';
    dst[pos++] = ':'; dst[pos++] = '\\';
    dst[pos++] = 'L'; dst[pos++] = 'U'; dst[pos++] = 'T'; dst[pos++] = '\\';
    dst[pos++] = 'C'; dst[pos++] = 'A'; dst[pos++] = 'C'; dst[pos++] = 'H'; dst[pos++] = 'E'; dst[pos++] = '\\';

    uint32_t last_dot = 0xFFFFFFFFu;
    uint32_t fn_len = 0u;
    char up_fn[S5_DIR_NAME_MAX];
    while (fname[fn_len] != '\0' && fn_len + 1u < S5_DIR_NAME_MAX) {
        if (fname[fn_len] == '.')
            last_dot = fn_len;
        up_fn[fn_len] = ascii_upper(fname[fn_len]);
        fn_len++;
    }
    up_fn[fn_len] = '\0';

    uint32_t stem_len = (last_dot != 0xFFFFFFFFu) ? last_dot : fn_len;
    int simple_stem = (stem_len >= 1u && stem_len <= 7u) ? 1 : 0;
    for (uint32_t i = 0u; i < stem_len && simple_stem; ++i) {
        if (!is_fat83_stem_char(up_fn[i]))
            simple_stem = 0;
    }

    char tag = (fmt == LUT_FMT_VLT) ? 'V'
             : ((last_dot != 0xFFFFFFFFu && (fn_len - last_dot) == 5u) ? 'E' : 'C');
    if (simple_stem) {
        for (uint32_t i = 0u; i < stem_len && pos < 27u; ++i)
            dst[pos++] = up_fn[i];
        dst[pos++] = tag;
    } else {
        uint32_t pfx_cnt = 0u;
        for (uint32_t i = 0u; i < stem_len && pfx_cnt < 4u && pos < 27u; ++i) {
            if (is_fat83_stem_char(up_fn[i])) {
                dst[pos++] = up_fn[i];
                pfx_cnt++;
            }
        }
        if (pfx_cnt == 0u)
            dst[pos++] = 'L';
        uint32_t h = calc_crc32((const uint8_t *)up_fn, fn_len) & 0xFFFFu;
        dst[pos++] = HEX[(h >> 12) & 0xFu];
        dst[pos++] = HEX[(h >> 8) & 0xFu];
        dst[pos++] = HEX[(h >> 4) & 0xFu];
        dst[pos++] = HEX[h & 0xFu];
    }
    dst[pos++] = '.'; dst[pos++] = 'S'; dst[pos++] = '5'; dst[pos++] = 'L'; dst[pos] = '\0';
}

static int ascii_ci_starts(const char *s, const char *pfx) {
    uint32_t i = 0u;
    while (pfx[i] != '\0') {
        if (ascii_upper(s[i]) != pfx[i])
            return 0;
        i++;
    }
    return 1;
}

static uint32_t parse_u32_tok(const char *s) {
    uint32_t v = 0u;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
    }
    return v;
}

/* Fast 512-byte header probe for .VLT / .CUB / .CUBE without loading multi-MB body */
static int __attribute__((noinline)) probe_vlt_cube_header(const char *buf, uint32_t len,
                                                           const char *fname, uint8_t fmt,
                                                           uint8_t drv, S5LutEntry *out_e) {
    if (!buf || len == 0u || !out_e)
        return 0;

    uint8_t src_grid = 17u;
    int saw_valid = 0;
    int has_explicit_size = 0;
    char title[24];
    title[0] = '\0';
    for (uint32_t i = 0u; fname[i] && fname[i] != '.' && i < 23u; ++i) {
        title[i] = fname[i];
        title[i + 1u] = '\0';
    }

    uint32_t pos = 0u;
    while (pos < len) {
        while (pos < len && (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r' || buf[pos] == '\n'))
            pos++;
        if (pos >= len) break;
        if (pos == 0u && len >= 3u && (uint8_t)buf[0] == 0xEFu && (uint8_t)buf[1] == 0xBBu && (uint8_t)buf[2] == 0xBFu) {
            pos += 3u;
            continue;
        }
        uint32_t line_start = pos;
        while (pos < len && buf[pos] != '\r' && buf[pos] != '\n')
            pos++;
        uint32_t line_end = pos;
        if (buf[line_start] == '#') {
            saw_valid = 1;
            continue;
        }
        if (ascii_ci_starts(buf + line_start, "TITLE")) {
            saw_valid = 1;
            uint32_t q1 = line_start + 5u;
            while (q1 < line_end && buf[q1] != '"') q1++;
            if (q1 < line_end) {
                q1++;
                uint32_t ti = 0u;
                while (q1 < line_end && buf[q1] != '"' && ti < 23u)
                    title[ti++] = buf[q1++];
                title[ti] = '\0';
            }
            continue;
        }
        if (ascii_ci_starts(buf + line_start, "VLT_")) {
            saw_valid = 1;
            if (!has_explicit_size)
                src_grid = 17u;
            continue;
        }
        if (ascii_ci_starts(buf + line_start, "LUT_3D_SIZE") && line_end > line_start + 11u) {
            saw_valid = 1;
            uint32_t n = parse_u32_tok(buf + line_start + 11u);
            if (n >= 2u && n <= 65u) {
                src_grid = (uint8_t)n;
                has_explicit_size = 1;
            }
            continue;
        }
        if (ascii_ci_starts(buf + line_start, "LUT_3D") && line_end > line_start + 6u) {
            saw_valid = 1;
            uint32_t n = parse_u32_tok(buf + line_start + 6u);
            if (n >= 2u && n <= 65u) {
                src_grid = (uint8_t)n;
                has_explicit_size = 1;
            }
            continue;
        }
        if (ascii_ci_starts(buf + line_start, "LUT_1D") ||
            ascii_ci_starts(buf + line_start, "DOMAIN_")) {
            saw_valid = 1;
            continue;
        }
        char c0 = buf[line_start];
        if ((c0 >= '0' && c0 <= '9') || c0 == '-' || c0 == '+' || c0 == '.') {
            saw_valid = 1;
            break; /* Header ended cleanly */
        }
    }
    if (!saw_valid)
        return 0;

    str_copy(out_e->fname, fname, sizeof(out_e->fname));
    out_e->drv  = drv;
    out_e->grid = (src_grid >= 33u) ? 33u : 17u;
    out_e->fmt  = fmt;
    out_e->pad  = 0u;
    str_copy(out_e->title, title[0] ? title : fname, sizeof(out_e->title));
    return 1;
}

static int catalog_contains(const char *fname) {
    for (uint32_t i = 0u; i < s_catalog_cnt; ++i) {
        if (str_eq_ci(s_catalog[i].fname, fname))
            return 1;
    }
    return 0;
}

/* Probe 64-byte S5L1 or 512-byte VLT/CUBE header and append to catalog ONLY if valid */
static int __attribute__((noinline)) try_add_catalog_entry_ex(const char *raw_name, int prefer_drv,
                                                               int exact_drv, int upper_ascii) {
    if (s_catalog_cnt >= MAX_SD_LUTS || !s_api)
        return 0;
    char norm[S5_DIR_NAME_MAX];
    uint8_t fmt = LUT_FMT_S5L;
    if (!norm_lut_name(raw_name, norm, &fmt, upper_ascii))
        return 0;
    if (catalog_contains(norm))
        return 1; /* already present -> counts as existing */

    uint32_t drv_order[2] = { (prefer_drv == 1) ? 1u : 0u, (prefer_drv == 1) ? 0u : 1u };
    uint32_t max_k = exact_drv ? 1u : 2u;
    for (uint32_t k = 0u; k < max_k; ++k) {
        char path[80];
        uint32_t got = 0u;
        uint8_t drv = (uint8_t)drv_order[k];
        build_lut_path(path, drv, norm);
        if (fmt == LUT_FMT_S5L) {
            if (s_api->file_read_all(path, &s_scan_hdr, (uint32_t)sizeof(s_scan_hdr), &got) == 0 &&
                got == (uint32_t)sizeof(s_scan_hdr) &&
                s_scan_hdr.magic == S5L_MAGIC &&
                s_scan_hdr.version == S5L_VERSION &&
                (s_scan_hdr.flags & (S5L_FLAG_YCBCR17 | S5L_FLAG_YCBCR33)) != 0u) {
                S5LutEntry *e = &s_catalog[s_catalog_cnt++];
                str_copy(e->fname, norm, sizeof(e->fname));
                e->drv  = drv;
                e->grid = (s_scan_hdr.flags & S5L_FLAG_YCBCR33) ? 33u : 17u;
                e->fmt  = LUT_FMT_S5L;
                e->pad  = 0u;
                s_scan_hdr.title[23] = '\0';
                str_copy(e->title, s_scan_hdr.title[0] ? s_scan_hdr.title : norm, sizeof(e->title));
                return 1;
            }
        } else {
            if (has_stream_fs()) {
                uint32_t pfd = 0u;
                if (s_api->file_open(path, S5_FOPEN_READ, &pfd) == 0) {
                    got = s_api->file_read(pfd, s_io_buf, 512u);
                    s_api->file_close(pfd);
                }
            } else {
                (void)s_api->file_read_all(path, s_io_buf, 512u, &got);
            }
            if (got > 0u && probe_vlt_cube_header((const char *)s_io_buf, got, norm, fmt, drv,
                                                  &s_catalog[s_catalog_cnt])) {
                s_catalog_cnt++;
                return 1;
            }
        }
    }
    return 0;
}

static int try_add_catalog_entry(const char *raw_name, int prefer_drv) {
    return try_add_catalog_entry_ex(raw_name, prefer_drv, 0, 1);
}

static void scan_manifest_file(const char *path, int prefer_drv) {
    uint32_t got = 0u;
    if (s_api->file_read_all(path, s_log_buf, (uint32_t)(sizeof(s_log_buf) - 1u), &got) != 0 || got == 0u)
        return;
    s_log_buf[got] = '\0';

    uint32_t i = 0u;
    while (i < got && s_catalog_cnt < MAX_SD_LUTS) {
        while (i < got && (s_log_buf[i] == ' ' || s_log_buf[i] == '\t' || s_log_buf[i] == '\r' || s_log_buf[i] == '\n'))
            ++i;
        if (i >= got) break;
        if (s_log_buf[i] == '#') {
            while (i < got && s_log_buf[i] != '\n') ++i;
            continue;
        }
        char tok[S5_DIR_NAME_MAX];
        uint32_t t = 0u;
        while (i < got && s_log_buf[i] != '\r' && s_log_buf[i] != '\n' &&
               s_log_buf[i] != '#' && s_log_buf[i] != ' ' && s_log_buf[i] != '\t') {
            if (t + 1u < sizeof(tok)) tok[t++] = s_log_buf[i];
            ++i;
        }
        tok[t] = '\0';
        while (i < got && s_log_buf[i] != '\n') ++i;
        if (t >= 5u)
            (void)try_add_catalog_entry(tok, prefer_drv);
    }
}

typedef struct {
    char    name[S5_DIR_NAME_MAX];
    uint8_t drv;
    uint8_t fmt;
    uint8_t pad[2];
} S5DirLutCand;

typedef struct {
    S5DirLutCand *cands;
    uint32_t      cnt;
    uint32_t      cap;
    uint8_t       cur_drv;
} S5DirScanCtx;

/* Phase 1 (runs under non-reentrant fs_io_lock): pure in-memory filtering ONLY, zero file I/O! */
static int lut17_dir_cb(const S5DirEntry *entry, void *ctx) {
    if (!entry || !ctx)
        return 0;
    S5DirScanCtx *dctx = (S5DirScanCtx *)ctx;
    if ((entry->attr & (S5_DIR_ATTR_DIR | S5_DIR_ATTR_HIDDEN | S5_DIR_ATTR_SYSTEM | S5_DIR_ATTR_VOLUME)) != 0u)
        return 1;
    if (entry->name[0] == '\0' || entry->name[0] == '.')
        return 1;
    if (entry->size == 0u || entry->size > (16u * 1024u * 1024u))
        return 1;

    char norm[S5_DIR_NAME_MAX];
    uint8_t fmt = LUT_FMT_S5L;
    if (!norm_lut_name(entry->name, norm, &fmt, 0))
        return 1;
    if (catalog_contains(norm))
        return 1;
    for (uint32_t i = 0u; i < dctx->cnt; ++i) {
        if (str_eq_ci(dctx->cands[i].name, norm))
            return 1; /* A: preferred over B: on duplicate filename */
    }
    if (s_catalog_cnt + dctx->cnt >= dctx->cap)
        return 0;

    S5DirLutCand *dst = &dctx->cands[dctx->cnt++];
    str_copy(dst->name, norm, sizeof(dst->name));
    dst->drv = dctx->cur_drv;
    dst->fmt = fmt;
    dst->pad[0] = 0u;
    dst->pad[1] = 0u;
    return (s_catalog_cnt + dctx->cnt < dctx->cap) ? 1 : 0;
}

static void mem_copy_u8(void *dst, const void *src, uint32_t n);

/* Phase 2: enumerate A:\LUT & B:\LUT safely, sort combined candidates alphabetically, then probe headers. */
static int __attribute__((noinline)) scan_dir_luts(void) {
    if (!has_dir_list() || !s_api->heap_alloc || !s_api->heap_free)
        return 0;
    S5DirLutCand *cands = (S5DirLutCand *)s_api->heap_alloc(MAX_SD_LUTS * (uint32_t)sizeof(S5DirLutCand), 8u);
    if (!cands)
        return 0;

    S5DirScanCtx dctx;
    dctx.cands   = cands;
    dctx.cnt     = 0u;
    dctx.cap     = MAX_SD_LUTS;
    dctx.cur_drv = 0u;
    (void)s_api->dir_list("A:\\LUT", lut17_dir_cb, &dctx);

    if (s_catalog_cnt + dctx.cnt < dctx.cap) {
        dctx.cur_drv = 1u;
        (void)s_api->dir_list("B:\\LUT", lut17_dir_cb, &dctx);
    }

    for (uint32_t i = 1u; i < dctx.cnt; ++i) {
        S5DirLutCand key;
        mem_copy_u8(&key, &cands[i], (uint32_t)sizeof(S5DirLutCand));
        uint32_t j = i;
        while (j > 0u) {
            int cmp = str_cmp_ci(cands[j - 1u].name, key.name);
            if (cmp < 0 || (cmp == 0 && cands[j - 1u].drv <= key.drv))
                break;
            mem_copy_u8(&cands[j], &cands[j - 1u], (uint32_t)sizeof(S5DirLutCand));
            j--;
        }
        mem_copy_u8(&cands[j], &key, (uint32_t)sizeof(S5DirLutCand));
    }

    for (uint32_t i = 0u; i < dctx.cnt && s_catalog_cnt < MAX_SD_LUTS; ++i)
        (void)try_add_catalog_entry_ex(cands[i].name, (int)cands[i].drv, 1, 0);

    s_api->heap_free(cands);
    return 1;
}

static void scan_sd_luts(void) {
    s_catalog_cnt = 0u;
    if (!s_api) return;

    /* 1. Manifest files (explicit user priority ordering across A:/B:) */
    scan_manifest_file("A:\\LUT\\S5L.TXT", 0);
    scan_manifest_file("B:\\LUT\\S5L.TXT", 1);
    scan_manifest_file("A:\\LUT\\LIST.TXT", 0);
    scan_manifest_file("B:\\LUT\\LIST.TXT", 1);

    /* 2. Native directory enumeration via Core api->dir_list (discovers arbitrary *.S5L / *.VLT / *.CUB / *.CUBE) */
    if (scan_dir_luts())
        return;

    /* 3. Legacy fallback ONLY when Core lacks api->dir_list: numbered 001..100 auto-scan */
    static const char *const EXTS[4] = { ".S5L", ".VLT", ".CUB", ".CUBE" };
    uint32_t consec_miss = 0u;
    for (uint32_t n = 1u; n <= AUTO_SCAN_MAX && s_catalog_cnt < MAX_SD_LUTS; ++n) {
        int slot_hit = 0;
        for (uint32_t ei = 0u; ei < 4u && s_catalog_cnt < MAX_SD_LUTS; ++ei) {
            char num[12];
            num[0] = (char)('0' + (n / 100u));
            num[1] = (char)('0' + ((n / 10u) % 10u));
            num[2] = (char)('0' + (n % 10u));
            const char *ext = EXTS[ei];
            uint32_t ep = 3u;
            for (uint32_t j = 0u; ext[j]; ++j)
                num[ep++] = ext[j];
            num[ep] = '\0';
            if (try_add_catalog_entry(num, 0))
                slot_hit = 1;
        }
        if (slot_hit) {
            consec_miss = 0u;
        } else {
            uint32_t lim = (s_catalog_cnt == 0u) ? AUTO_SCAN_EMPTY_LIMIT : AUTO_SCAN_MISS_LIMIT;
            if (++consec_miss >= lim)
                break;
        }
    }
}

static int lut_ensure_buf(void) {
    if (s_lut_buf)
        return 1;
    if (!s_api ||
        s_api->struct_size < (uint32_t)(offsetof(S5CoreApi, heap_alloc) + sizeof(s_api->heap_alloc)) ||
        !s_api->heap_alloc) {
        return 0;
    }
    s_lut_buf = (S5LLoadBuf *)s_api->heap_alloc((uint32_t)sizeof(S5LLoadBuf), 64u);
    return (s_lut_buf != 0) ? 1 : 0;
}

/* ============================================================================
 * Runtime Streaming .VLT / .CUB / .CUBE Parser, Integer Q15 Rebaker & .S5L Cache
 * ============================================================================ */

static uint32_t div_u64_u32(uint64_t num, uint32_t den) {
    if (den == 0u) return 0u;
    uint64_t rem = 0u, quo = 0u;
    for (int b = 63; b >= 0; --b) {
        rem = (rem << 1) | ((num >> b) & 1u);
        if (rem >= (uint64_t)den) {
            rem -= (uint64_t)den;
            quo |= (1ULL << b);
        }
    }
    return (uint32_t)quo;
}

typedef struct {
    char      line_buf[128];
    uint32_t  line_len;
    int32_t   dom_min_q15[3];
    int32_t   dom_max_q15[3];
    uint16_t *rgb;
    uint32_t  lut_n;
    uint32_t  expected;
    uint32_t  count;
    uint32_t  skip_1d;
    uint8_t   is_vlt;
    uint8_t   has_explicit_size;
    uint8_t   has_domain;
    uint8_t   seen_float;
    uint8_t   error;
    char      title[24];
    uint32_t  total_bytes;
    uint32_t  head_crc;
    uint32_t  tail_len;
} S5CubeParseState;

static S5CubeParseState s_parse __attribute__((aligned(64)));

static inline uint16_t clamp_q15(int32_t v) {
    if (v <= 0) return 0u;
    if (v >= 32768) return 32768u;
    return (uint16_t)v;
}

/* Pure 32-bit integer fixed-point parser -> Q15 (1.0 == 32768), zero libgcc 64-bit div. */
static int __attribute__((noinline)) parse_fp_q15(const char **pp, int32_t *out_q15, int *out_is_float) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return 0;

    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') { p++; }

    uint32_t ip = 0u;
    int saw_digit = 0;
    while (*p >= '0' && *p <= '9') {
        saw_digit = 1;
        if (ip < 65000u) ip = ip * 10u + (uint32_t)(*p - '0');
        p++;
    }
    uint32_t frac = 0u, scale = 1u;
    int is_flt = 0;
    if (*p == '.') {
        is_flt = 1;
        p++;
        while (*p >= '0' && *p <= '9') {
            saw_digit = 1;
            if (scale < 100000u) {
                frac = frac * 10u + (uint32_t)(*p - '0');
                scale *= 10u;
            }
            p++;
        }
    }
    if (!saw_digit) return 0;

    uint32_t frac_q15 = (frac * 32768u + (scale >> 1)) / scale;
    uint32_t mag_q15 = (ip << 15) + frac_q15;
    if (*p == 'e' || *p == 'E') {
        is_flt = 1;
        p++;
        int eneg = 0;
        if (*p == '-') { eneg = 1; p++; }
        else if (*p == '+') { p++; }
        int exp = 0;
        while (*p >= '0' && *p <= '9') {
            if (exp < 12) exp = exp * 10 + (*p - '0');
            p++;
        }
        for (int e = 0; e < exp && e < 12; ++e) {
            if (eneg) mag_q15 = (mag_q15 + 5u) / 10u;
            else      mag_q15 = (mag_q15 < 200000000u) ? (mag_q15 * 10u) : 200000000u;
        }
    }
    *out_q15 = neg ? -(int32_t)mag_q15 : (int32_t)mag_q15;
    if (out_is_float) *out_is_float = is_flt;
    *pp = p;
    return 1;
}

static int parse_ensure_rgb_buf(uint32_t lut_n) {
    if (s_parse.rgb) return 1;
    if (lut_n < 2u || lut_n > 65u) return 0;
    uint32_t nodes = lut_n * lut_n * lut_n;
    if (!s_api || !s_api->heap_alloc) return 0;
    s_parse.lut_n    = lut_n;
    s_parse.expected = nodes;
    s_parse.rgb      = (uint16_t *)s_api->heap_alloc(nodes * 3u * (uint32_t)sizeof(uint16_t), 64u);
    return (s_parse.rgb != 0) ? 1 : 0;
}

static void __attribute__((noinline)) parse_vlt_cube_line(char *line, uint32_t len) {
    if (s_parse.error) return;
    if (len >= 3u && (uint8_t)line[0] == 0xEFu && (uint8_t)line[1] == 0xBBu && (uint8_t)line[2] == 0xBFu) {
        line += 3;
        len  -= 3u;
    }
    uint32_t s = 0u;
    while (s < len && (line[s] == ' ' || line[s] == '\t')) s++;
    while (len > s && (line[len - 1u] == ' ' || line[len - 1u] == '\t' || line[len - 1u] == '\r'))
        len--;
    line[len] = '\0';
    const char *p = line + s;
    if (*p == '\0' || *p == '#')
        return;

    if (ascii_ci_starts(p, "TITLE")) {
        const char *q1 = p + 5u;
        while (*q1 && *q1 != '"') q1++;
        if (*q1 == '"') {
            q1++;
            uint32_t ti = 0u;
            while (*q1 && *q1 != '"' && ti < 23u)
                s_parse.title[ti++] = *q1++;
            s_parse.title[ti] = '\0';
        }
        return;
    }
    if (ascii_ci_starts(p, "VLT_")) {
        s_parse.is_vlt = 1u;
        if (!s_parse.has_explicit_size)
            s_parse.lut_n = 17u;
        return;
    }
    if (ascii_ci_starts(p, "LUT_1D_SIZE")) {
        s_parse.skip_1d = parse_u32_tok(p + 11u);
        return;
    }
    if (ascii_ci_starts(p, "LUT_3D_SIZE")) {
        uint32_t n = parse_u32_tok(p + 11u);
        if (n < 2u || n > 65u || s_parse.rgb) { s_parse.error = 1u; return; }
        s_parse.lut_n = n;
        s_parse.has_explicit_size = 1u;
        return;
    }
    if (ascii_ci_starts(p, "LUT_3D")) {
        uint32_t n = parse_u32_tok(p + 6u);
        if (n >= 2u && n <= 65u && !s_parse.rgb) {
            s_parse.lut_n = n;
            s_parse.has_explicit_size = 1u;
        }
        return;
    }
    if (ascii_ci_starts(p, "DOMAIN_MIN") || ascii_ci_starts(p, "DOMAIN_MAX")) {
        int is_max = ascii_ci_starts(p, "DOMAIN_MAX");
        const char *q = p + 10u;
        int32_t *dst = is_max ? s_parse.dom_max_q15 : s_parse.dom_min_q15;
        (void)parse_fp_q15(&q, &dst[0], 0);
        (void)parse_fp_q15(&q, &dst[1], 0);
        (void)parse_fp_q15(&q, &dst[2], 0);
        s_parse.has_domain = 1u;
        return;
    }

    char c0 = *p;
    if (!((c0 >= '0' && c0 <= '9') || c0 == '-' || c0 == '+' || c0 == '.'))
        return;

    if (s_parse.skip_1d > 0u) {
        s_parse.skip_1d--;
        return;
    }

    int32_t r15 = 0, g15 = 0, b15 = 0;
    int f0 = 0, f1 = 0, f2 = 0;
    if (!parse_fp_q15(&p, &r15, &f0) || !parse_fp_q15(&p, &g15, &f1) || !parse_fp_q15(&p, &b15, &f2))
        return;

    if (!s_parse.rgb && !parse_ensure_rgb_buf(s_parse.lut_n)) {
        s_parse.error = 1u;
        return;
    }
    if (s_parse.count >= s_parse.expected)
        return;

    if (f0 || f1 || f2)
        s_parse.seen_float = 1u;
    if (!s_parse.is_vlt && !s_parse.seen_float && !s_parse.has_domain && !f0 && !f1 && !f2 &&
        (r15 > (16 << 15) || g15 > (16 << 15) || b15 > (16 << 15))) {
        s_parse.is_vlt = 1u;
    }

    uint16_t *out = s_parse.rgb + s_parse.count * 3u;
    int32_t vals[3] = { r15, g15, b15 };
    for (uint32_t ch = 0u; ch < 3u; ++ch) {
        int32_t q15 = vals[ch];
        if (s_parse.is_vlt)
            q15 = (q15 <= 0) ? 0 : (int32_t)(((uint32_t)q15 + 2047u) / 4095u);
        out[ch] = clamp_q15(q15);
    }
    s_parse.count++;
}

static int __attribute__((noinline)) parse_vlt_cube_stream(const char *path, const S5LutEntry *e,
                                                           S5LCacheMeta *out_meta) {
    if (!has_stream_fs())
        return 0;

    uint32_t fd = 0u;
    if (s_api->file_open(path, S5_FOPEN_READ, &fd) != 0)
        return 0;

    s_parse.line_len          = 0u;
    s_parse.dom_min_q15[0]    = 0; s_parse.dom_min_q15[1] = 0; s_parse.dom_min_q15[2] = 0;
    s_parse.dom_max_q15[0]    = 32768; s_parse.dom_max_q15[1] = 32768; s_parse.dom_max_q15[2] = 32768;
    s_parse.rgb               = 0;
    s_parse.lut_n             = 17u;
    s_parse.expected          = 0u;
    s_parse.count             = 0u;
    s_parse.skip_1d           = 0u;
    s_parse.is_vlt            = (e->fmt == LUT_FMT_VLT) ? 1u : 0u;
    s_parse.has_explicit_size = 0u;
    s_parse.has_domain        = 0u;
    s_parse.seen_float        = 0u;
    s_parse.error             = 0u;
    s_parse.total_bytes       = 0u;
    s_parse.head_crc          = 0u;
    s_parse.tail_len          = 0u;
    str_copy(s_parse.title, e->title[0] ? e->title : e->fname, sizeof(s_parse.title));

    for (;;) {
        uint32_t got = s_api->file_read(fd, s_io_buf, IO_CHUNK_SIZE);
        if (got == 0u)
            break;

        if (s_parse.total_bytes == 0u)
            s_parse.head_crc = calc_crc32(s_io_buf, got);
        s_parse.total_bytes += got;

        /* Maintain rolling last-4096-byte tail window in 1 sequential pass */
        if (got >= IO_CHUNK_SIZE) {
            mem_copy_u8(s_tail_buf, s_io_buf + (got - IO_CHUNK_SIZE), IO_CHUNK_SIZE);
            s_parse.tail_len = IO_CHUNK_SIZE;
        } else if (s_parse.tail_len + got <= IO_CHUNK_SIZE) {
            mem_copy_u8(s_tail_buf + s_parse.tail_len, s_io_buf, got);
            s_parse.tail_len += got;
        } else {
            uint32_t shift = s_parse.tail_len + got - IO_CHUNK_SIZE;
            uint32_t keep  = s_parse.tail_len - shift;
            for (uint32_t k = 0u; k < keep; ++k)
                s_tail_buf[k] = s_tail_buf[k + shift];
            mem_copy_u8(s_tail_buf + keep, s_io_buf, got);
            s_parse.tail_len = IO_CHUNK_SIZE;
        }

        if (!s_parse.error) {
            for (uint32_t i = 0u; i < got; ++i) {
                char c = (char)s_io_buf[i];
                if (c == '\n' || c == '\r') {
                    if (s_parse.line_len > 0u) {
                        parse_vlt_cube_line(s_parse.line_buf, s_parse.line_len);
                        s_parse.line_len = 0u;
                    }
                } else if (s_parse.line_len + 1u < sizeof(s_parse.line_buf)) {
                    s_parse.line_buf[s_parse.line_len++] = c;
                }
            }
        }
    }
    s_api->file_close(fd);

    if (s_parse.line_len > 0u && !s_parse.error) {
        parse_vlt_cube_line(s_parse.line_buf, s_parse.line_len);
        s_parse.line_len = 0u;
    }

    if (s_parse.error || !s_parse.rgb || s_parse.expected == 0u || s_parse.count < s_parse.expected) {
        if (s_parse.rgb && s_api->heap_free) {
            s_api->heap_free(s_parse.rgb);
            s_parse.rgb = 0;
        }
        return 0;
    }

    if (out_meta) {
        out_meta->magic    = S5L_CACHE_MAGIC;
        out_meta->src_size = s_parse.total_bytes;
        out_meta->head_crc = s_parse.head_crc;
        out_meta->tail_crc = calc_crc32(s_tail_buf, s_parse.tail_len);
        out_meta->src_grid = s_parse.lut_n;
    }
    return 1;
}

/* Pure integer 6-simplex tetrahedral interpolation over RGB LUT in Q15 (0..32768) */
static void sample_rgb_q15(const uint16_t *rgb, uint32_t n,
                           uint32_t r15, uint32_t g15, uint32_t b15,
                           uint32_t *out_r15, uint32_t *out_g15, uint32_t *out_b15) {
    uint32_t sc = n - 1u;
    uint32_t rf = r15 * sc, gf = g15 * sc, bf = b15 * sc;
    uint32_t ri = rf >> 15, gi = gf >> 15, bi = bf >> 15;
    if (ri > n - 2u) ri = n - 2u;
    if (gi > n - 2u) gi = n - 2u;
    if (bi > n - 2u) bi = n - 2u;
    uint32_t dr = rf - (ri << 15);
    uint32_t dg = gf - (gi << 15);
    uint32_t db = bf - (bi << 15);

    uint32_t sn  = n * 3u;
    uint32_t sn2 = n * sn;
    const uint16_t *p = rgb + bi * sn2 + gi * sn + ri * 3u;
    const uint16_t *c0 = p;
    const uint16_t *c7 = p + sn2 + sn + 3u;
    const uint16_t *c1, *c2;
    uint32_t w1, w2, w3;

    if (dr >= dg) {
        if (dg >= db)      { c1 = p + 3u;  c2 = p + sn + 3u;  w1 = dr; w2 = dg; w3 = db; }
        else if (dr >= db) { c1 = p + 3u;  c2 = p + sn2 + 3u; w1 = dr; w2 = db; w3 = dg; }
        else               { c1 = p + sn2; c2 = p + sn2 + 3u; w1 = db; w2 = dr; w3 = dg; }
    } else {
        if (db > dg)       { c1 = p + sn2; c2 = p + sn2 + sn; w1 = db; w2 = dg; w3 = dr; }
        else if (db > dr)  { c1 = p + sn;  c2 = p + sn2 + sn; w1 = dg; w2 = db; w3 = dr; }
        else               { c1 = p + sn;  c2 = p + sn + 3u;  w1 = dg; w2 = dr; w3 = db; }
    }

    uint32_t k0 = 32768u - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
    *out_r15 = ((uint32_t)c0[0] * k0 + (uint32_t)c1[0] * k1 + (uint32_t)c2[0] * k2 + (uint32_t)c7[0] * k3 + 16384u) >> 15;
    *out_g15 = ((uint32_t)c0[1] * k0 + (uint32_t)c1[1] * k1 + (uint32_t)c2[1] * k2 + (uint32_t)c7[1] * k3 + 16384u) >> 15;
    *out_b15 = ((uint32_t)c0[2] * k0 + (uint32_t)c1[2] * k1 + (uint32_t)c2[2] * k2 + (uint32_t)c7[2] * k3 + 16384u) >> 15;
}

typedef struct {
    const uint16_t *rgb;
    uint32_t        src_n;
    uint32_t        dst_grid;
    int32_t         dom_min_q15[3];
    int32_t         dom_max_q15[3];
} S5RebakeYcbcrCtx;

/* Adobe Cube LUT 1.0 spec: DOMAIN_MIN / DOMAIN_MAX normalize INPUT coordinates into [0..32768]. */
static inline uint32_t norm_dom_q15(uint32_t in15, int32_t dmin, int32_t dmax) {
    if (dmin == 0 && dmax == 32768)
        return in15;
    int32_t span = dmax - dmin;
    if (span <= 0)
        return in15;
    int32_t rel = (int32_t)in15 - dmin;
    if (rel <= 0)
        return 0u;
    if (rel >= span)
        return 32768u;
    uint64_t num = ((uint64_t)(uint32_t)rel << 15) + ((uint32_t)span >> 1);
    return (uint32_t)div_u64_u32(num, (uint32_t)span);
}

static void __attribute__((noinline)) rebake_ycbcr_cr_range(const S5RebakeYcbcrCtx *ctx,
                                                            uint32_t cr0, uint32_t cr1) {
    const uint32_t grid = ctx->dst_grid;
    const uint32_t step = (grid == 33u) ? 8u : 16u;
    const uint32_t g2   = grid * grid;

    for (uint32_t cr_i = cr0; cr_i < cr1; ++cr_i) {
        int32_t cr_v = (int32_t)((cr_i * step > 255u) ? 255u : (cr_i * step)) - 128;
        for (uint32_t cb_i = 0u; cb_i < grid; ++cb_i) {
            int32_t cb_v = (int32_t)((cb_i * step > 255u) ? 255u : (cb_i * step)) - 128;
            uint32_t *dst_row = s_lut_buf->ycbcr_raw + cr_i * g2 + cb_i * grid;
            for (uint32_t y_i = 0u; y_i < grid; ++y_i) {
                int32_t y_v = (int32_t)((y_i * step > 255u) ? 255u : (y_i * step));
                /* BT.601 Full-Range YCbCr -> RGB Q15 using pure 32-bit hardware sdiv */
                int32_t r_u = (y_v * 16384 + 22970 * cr_v) * 2;
                int32_t g_u = (y_v * 16384 - 5638 * cb_v - 11700 * cr_v) * 2;
                int32_t b_u = (y_v * 16384 + 29032 * cb_v) * 2;

                uint32_t r15 = norm_dom_q15(clamp_q15((r_u <= 0) ? 0 : ((r_u + 127) / 255)),
                                            ctx->dom_min_q15[0], ctx->dom_max_q15[0]);
                uint32_t g15 = norm_dom_q15(clamp_q15((g_u <= 0) ? 0 : ((g_u + 127) / 255)),
                                            ctx->dom_min_q15[1], ctx->dom_max_q15[1]);
                uint32_t b15 = norm_dom_q15(clamp_q15((b_u <= 0) ? 0 : ((b_u + 127) / 255)),
                                            ctx->dom_min_q15[2], ctx->dom_max_q15[2]);

                uint32_t ro = 0u, go = 0u, bo = 0u;
                sample_rgb_q15(ctx->rgb, ctx->src_n, r15, g15, b15, &ro, &go, &bo);

                /* BT.601 Full-Range RGB Q15 -> YCbCr u8 (exact sum=32768 / 0 -> bit-exact gray) */
                uint32_t y15   = (9798u * ro + 19235u * go + 3735u * bo + 16384u) >> 15;
                uint32_t yo    = (uint32_t)clamp_u8((int32_t)((y15 * 255u + 16384u) >> 15));
                int32_t  cb15  = -5529 * (int32_t)ro - 10855 * (int32_t)go + 16384 * (int32_t)bo;
                int32_t  cr15  = 16384 * (int32_t)ro - 13720 * (int32_t)go - 2664  * (int32_t)bo;
                int64_t  cb255 = (int64_t)cb15 * 255LL;
                int64_t  cr255 = (int64_t)cr15 * 255LL;
                int32_t  cbs   = (int32_t)((cb255 + (1LL << 29)) >> 30);
                int32_t  crs   = (int32_t)((cr255 + (1LL << 29)) >> 30);
                if (cbs < -128) cbs = -128; else if (cbs > 127) cbs = 127;
                if (crs < -128) crs = -128; else if (crs > 127) crs = 127;

                dst_row[y_i] = (yo & 0xFFu) | (((uint32_t)(cbs + 128) & 0xFFu) << 8) |
                               (((uint32_t)(crs + 128) & 0xFFu) << 16);
            }
        }
    }
}

static void rebake_ycbcr_smp_cb(void *user_ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    (void)worker_idx;
    rebake_ycbcr_cr_range((const S5RebakeYcbcrCtx *)user_ctx, u0, u1);
}

static void __attribute__((noinline)) rebake_rgb_to_s5l(const uint16_t *rgb, uint32_t src_n,
                                                        uint32_t dst_grid, const char *title,
                                                        const S5LCacheMeta *meta,
                                                        const int32_t dmin[3], const int32_t dmax[3]) {
    /* 1. Direct RGB->RGB 9^3 0xBEEF (avoids intermediate YCbCr roundtrip loss) */
    s_lut_buf->beef9[0] = 0xBEEFu;
    s_lut_buf->beef9[1] = 1u;
    for (uint32_t i = 2u + 729u * 2u; i < S5L_BEEF9_WORDS; ++i)
        s_lut_buf->beef9[i] = 0u;

    for (uint32_t bi = 0u; bi < 9u; ++bi) {
        uint32_t b15 = norm_dom_q15(bi << 12, dmin[2], dmax[2]);
        for (uint32_t gi = 0u; gi < 9u; ++gi) {
            uint32_t g15 = norm_dom_q15(gi << 12, dmin[1], dmax[1]);
            for (uint32_t ri = 0u; ri < 9u; ++ri) {
                uint32_t r15 = norm_dom_q15(ri << 12, dmin[0], dmax[0]);
                uint32_t ro = 0u, go = 0u, bo = 0u;
                sample_rgb_q15(rgb, src_n, r15, g15, b15, &ro, &go, &bo);
                uint32_t r6 = (ro * 63u + 16384u) >> 15;
                uint32_t g6 = (go * 63u + 16384u) >> 15;
                uint32_t b6 = (bo * 63u + 16384u) >> 15;
                if (r6 > 63u) r6 = 63u;
                if (g6 > 63u) g6 = 63u;
                if (b6 > 63u) b6 = 63u;
                uint32_t slot = BEEF9_SLOT_OFF[bi * 81u + gi * 9u + ri];
                s_lut_buf->beef9[2u + slot * 2u]      = (uint16_t)((r6 & 0x3Fu) | ((b6 & 0x3Fu) << 6) | ((g6 & 0x0Fu) << 12));
                s_lut_buf->beef9[2u + slot * 2u + 1u] = (uint16_t)((g6 >> 4) & 0x03u);
            }
        }
    }

    /* 2. Direct-YCbCr 17^3 or 33^3 into ycbcr_raw (3-Core SMP accelerated for 33^3!) */
    S5RebakeYcbcrCtx rctx;
    rctx.rgb            = rgb;
    rctx.src_n          = src_n;
    rctx.dst_grid       = dst_grid;
    rctx.dom_min_q15[0] = dmin[0]; rctx.dom_min_q15[1] = dmin[1]; rctx.dom_min_q15[2] = dmin[2];
    rctx.dom_max_q15[0] = dmax[0]; rctx.dom_max_q15[1] = dmax[1]; rctx.dom_max_q15[2] = dmax[2];
    S5SmpRunStats st;
    s5_smp_pool_run(&s_smp, (s_smp_en && dst_grid == 33u) ? 1 : 0, dst_grid, 4u, dst_grid,
                    rebake_ycbcr_smp_cb, &rctx, &st);

    /* 3. Build canonical S5L1 header + "CACH" source fingerprint + CRC32 */
    mem_zero_u8(&s_lut_buf->hdr, sizeof(s_lut_buf->hdr));
    s_lut_buf->hdr.magic   = S5L_MAGIC;
    s_lut_buf->hdr.version = S5L_VERSION;
    s_lut_buf->hdr.flags   = S5L_FLAG_BEEF9 | ((dst_grid == 33u) ? S5L_FLAG_YCBCR33 : S5L_FLAG_YCBCR17);
    str_copy(s_lut_buf->hdr.title, title, sizeof(s_lut_buf->hdr.title));
    if (meta)
        mem_copy_u8(s_lut_buf->hdr.reserved, meta, sizeof(*meta));

    uint32_t ycbcr_bytes = dst_grid * dst_grid * dst_grid * 4u;
    uint32_t crc = calc_crc32_step(0xFFFFFFFFu, (const uint8_t *)s_lut_buf->beef9, S5L_BEEF9_WORDS * 2u);
    crc = calc_crc32_step(crc, (const uint8_t *)s_lut_buf->ycbcr_raw, ycbcr_bytes);
    s_lut_buf->hdr.crc32 = ~crc;
}

static int __attribute__((noinline)) verify_source_matches_cache(const char *src_path,
                                                                 const S5LCacheMeta *meta) {
    uint32_t sfd = 0u;
    if (meta->src_size == 0u || s_api->file_open(src_path, S5_FOPEN_READ, &sfd) != 0)
        return 0;

    int ok = 0;
    if (meta->src_size <= IO_CHUNK_SIZE) {
        uint32_t got = s_api->file_read(sfd, s_io_buf, IO_CHUNK_SIZE);
        uint8_t eof_b = 0u;
        if (got == meta->src_size && s_api->file_read(sfd, &eof_b, 1u) == 0u) {
            uint32_t hc = calc_crc32(s_io_buf, got);
            if (hc == meta->head_crc && hc == meta->tail_crc)
                ok = 1;
        }
    } else {
        uint8_t eof_b = 0u;
        if (s_api->file_seek(sfd, (int32_t)meta->src_size, S5_SEEK_SET) == 0 &&
            s_api->file_read(sfd, &eof_b, 1u) == 0u &&
            s_api->file_seek(sfd, 0, S5_SEEK_SET) == 0) {
            uint32_t hg = s_api->file_read(sfd, s_io_buf, IO_CHUNK_SIZE);
            if (hg == IO_CHUNK_SIZE && calc_crc32(s_io_buf, IO_CHUNK_SIZE) == meta->head_crc &&
                s_api->file_seek(sfd, -(int32_t)IO_CHUNK_SIZE, S5_SEEK_END) == 0) {
                uint32_t tg = s_api->file_read(sfd, s_tail_buf, IO_CHUNK_SIZE);
                if (tg == IO_CHUNK_SIZE && calc_crc32(s_tail_buf, IO_CHUNK_SIZE) == meta->tail_crc)
                    ok = 1;
            }
        }
    }
    s_api->file_close(sfd);
    return ok;
}

static int __attribute__((noinline)) try_load_cached_s5l(const char *src_path, const char *cache_path,
                                                         uint8_t *out_grid) {
    if (!has_stream_fs())
        return 0;

    uint32_t cfd = 0u;
    if (s_api->file_open(cache_path, S5_FOPEN_READ, &cfd) != 0)
        return 0;

    uint32_t hg = s_api->file_read(cfd, &s_lut_buf->hdr, S5L_HEADER_SIZE);
    S5LCacheMeta meta;
    mem_copy_u8(&meta, s_lut_buf->hdr.reserved, sizeof(meta));

    uint8_t grid = 0u;
    if ((s_lut_buf->hdr.flags & S5L_FLAG_YCBCR33) != 0u)      grid = 33u;
    else if ((s_lut_buf->hdr.flags & S5L_FLAG_YCBCR17) != 0u) grid = 17u;

    if (hg != S5L_HEADER_SIZE ||
        s_lut_buf->hdr.magic != S5L_MAGIC ||
        s_lut_buf->hdr.version != S5L_VERSION ||
        meta.magic != S5L_CACHE_MAGIC ||
        grid == 0u ||
        !verify_source_matches_cache(src_path, &meta)) {
        s_api->file_close(cfd);
        return 0;
    }

    uint32_t beef_bytes  = S5L_BEEF9_WORDS * 2u;
    uint32_t ycbcr_bytes = (uint32_t)grid * (uint32_t)grid * (uint32_t)grid * 4u;
    uint32_t bg = s_api->file_read(cfd, s_lut_buf->beef9, beef_bytes);
    uint32_t yg = s_api->file_read(cfd, s_lut_buf->ycbcr_raw, ycbcr_bytes);
    uint8_t extra = 0u;
    uint32_t eg = s_api->file_read(cfd, &extra, 1u);
    s_api->file_close(cfd);

    if (bg != beef_bytes || yg != ycbcr_bytes || eg != 0u)
        return 0;

    uint32_t crc = calc_crc32_step(0xFFFFFFFFu, (const uint8_t *)s_lut_buf->beef9, beef_bytes);
    crc = calc_crc32_step(crc, (const uint8_t *)s_lut_buf->ycbcr_raw, ycbcr_bytes);
    if (~crc != s_lut_buf->hdr.crc32)
        return 0;

    *out_grid = grid;
    return 1;
}

static void __attribute__((noinline)) save_cached_s5l(const char *cache_path, uint32_t dst_grid) {
    if (!has_stream_fs())
        return;
    uint32_t wfd = 0u;
    if (s_api->file_open(cache_path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &wfd) != 0)
        return;
    uint32_t ycbcr_bytes = dst_grid * dst_grid * dst_grid * 4u;
    if (s_api->file_write(wfd, &s_lut_buf->hdr, S5L_HEADER_SIZE) == 0 &&
        s_api->file_write(wfd, s_lut_buf->beef9, S5L_BEEF9_WORDS * 2u) == 0) {
        (void)s_api->file_write(wfd, s_lut_buf->ycbcr_raw, ycbcr_bytes);
    }
    s_api->file_close(wfd);
}

static int __attribute__((noinline)) load_catalog_s5l(uint32_t idx_0based) {
    s_last_rebaked = 0u;
    if (idx_0based >= s_catalog_cnt || !s_api) {
        s_sd_err = 1u;
        return 0;
    }
    if (!lut_ensure_buf()) {
        s_sd_err = 1u;
        return 0;
    }
    const S5LutEntry *e = &s_catalog[idx_0based];
    char path[80];
    build_lut_path(path, e->drv, e->fname);

    uint8_t grid = 0u;
    if (e->fmt == LUT_FMT_S5L) {
        uint32_t got = 0u;
        uint32_t max_read = S5L33_TOTAL_SIZE + 1u;
        if (max_read > (uint32_t)sizeof(S5LLoadBuf))
            max_read = (uint32_t)sizeof(S5LLoadBuf);
        if (s_api->file_read_all(path, s_lut_buf, max_read, &got) != 0 || got == 0u) {
            s_sd_err = 1u;
            return 0;
        }
        if (s_lut_buf->hdr.magic == S5L_MAGIC && s_lut_buf->hdr.version == S5L_VERSION) {
            if ((s_lut_buf->hdr.flags & S5L_FLAG_YCBCR33) != 0u && got == S5L33_TOTAL_SIZE)
                grid = 33u;
            else if ((s_lut_buf->hdr.flags & S5L_FLAG_YCBCR17) != 0u && got == S5L17_TOTAL_SIZE)
                grid = 17u;
        }
        if (grid == 0u) {
            s_sd_err = 2u;
            return 0;
        }
        const uint8_t *body = ((const uint8_t *)s_lut_buf) + S5L_HEADER_SIZE;
        uint32_t crc = calc_crc32(body, got - S5L_HEADER_SIZE);
        if (crc != s_lut_buf->hdr.crc32) {
            s_sd_err = 3u;
            return 0;
        }
        uint32_t nodes = (uint32_t)grid * (uint32_t)grid * (uint32_t)grid;
        mem_copy_u8(s_lut_buf->ycbcr_raw, s_lut_buf->ycbcr, nodes * 4u);
    } else {
        char cache_path[32];
        build_cache_path(cache_path, e->drv, e->fname, e->fmt);
        if (!try_load_cached_s5l(path, cache_path, &grid)) {
            S5LCacheMeta meta;
            if (!parse_vlt_cube_stream(path, e, &meta)) {
                s_sd_err = (s_parse.total_bytes == 0u) ? 1u : 2u;
                return 0;
            }
            grid = (meta.src_grid >= 33u) ? 33u : 17u;
            rebake_rgb_to_s5l(s_parse.rgb, meta.src_grid, grid, s_parse.title, &meta,
                              s_parse.dom_min_q15, s_parse.dom_max_q15);
            if (s_api->heap_free)
                s_api->heap_free(s_parse.rgb);
            s_parse.rgb = 0;
            save_cached_s5l(cache_path, grid);
            s_last_rebaked = 1u;
        }
    }

    s_sd_err = 0u;
    s_loaded_drv = e->drv;
    s_lut_grid = grid;
    s_lut_ready = 1u;
    /* NOTE: s_beef_ready is published ONLY by rebuild_beef9_active() AFTER s_beef_act
     * is fully populated and D-Cache cleaned (never before!). */
    s_lut_buf->hdr.title[23] = '\0';
    str_copy(s_active_title, s_lut_buf->hdr.title[0] ? s_lut_buf->hdr.title : e->title, sizeof(s_active_title));
    return 1;
}

/* Formats an elegant, pure printable-ASCII EXIF note for Core's Software (0x0131) writer.
 * Result fits inside S5_PHOTO_EXIF_NOTE_MAX (48 B) so "Ver.2.9 | <note>" is <= 63 chars:
 *   - 100% LUT:              "Cinema TealOrange"
 *   - <100% LUT:             "Cinema TealOrange (50%)"
 *   - LUT + Time Stamp:      "Cinema TealOrange (50%) | TimeStamp"
 *   - Stamp only:            "TimeStamp" */
static __attribute__((noinline)) void lut17_format_exif_note(int do_lut, int do_stamp,
                                                             char *out, uint32_t cap) {
    if (!out || cap == 0u)
        return;
    out[0] = '\0';
    if (!do_lut && !do_stamp)
        return;

    uint32_t pos = 0u;
    if (do_lut) {
        char name[24];
        uint32_t npos = 0u;
        int started = 0;
        for (uint32_t i = 0u; i < sizeof(s_active_title) && s_active_title[i] != '\0' && npos + 1u < sizeof(name); ++i) {
            uint8_t c = (uint8_t)s_active_title[i];
            if (c < 0x20u || c > 0x7Eu || c == '"' || c == '|' || c == '/')
                continue;
            if (!started && c == ' ')
                continue;
            started = 1;
            name[npos++] = (char)c;
        }
        while (npos > 0u && name[npos - 1u] == ' ')
            npos--;
        name[npos] = '\0';

        if (npos == 0u && s_mode > 0 && (uint32_t)(s_mode - 1) < s_catalog_cnt) {
            const char *fn = s_catalog[s_mode - 1].fname;
            for (uint32_t i = 0u; fn[i] != '\0' && fn[i] != '.' && npos + 1u < sizeof(name); ++i)
                name[npos++] = fn[i];
            name[npos] = '\0';
        }
        if (npos == 0u)
            str_copy(name, "Custom", sizeof(name));

        str_append(out, &pos, cap, name);
        if (s_strength > 0 && s_strength < 100) {
            str_append(out, &pos, cap, " (");
            str_append_u32(out, &pos, cap, (uint32_t)s_strength);
            str_append(out, &pos, cap, "%)");
        }
        if (do_stamp)
            str_append(out, &pos, cap, " | TimeStamp");
    } else {
        str_append(out, &pos, cap, "TimeStamp");
    }
}

static void lut17_on_exif(void *ctx, char *out_note, uint32_t cap) {
    (void)ctx;
    int do_lut = (s_enabled && s_lut_ready && s_lut_buf != 0 && s_strength > 0 &&
                  s5_photo_style_matches_lut(s5_photo_style_read(), s_all_styles)) ? 1 : 0;
    int do_stamp = (s_stamp_fmt > 0) ? 1 : 0;
    lut17_format_exif_note(do_lut, do_stamp, out_note, cap);
}

/* Drain any in-flight CDU pass (and its s_smp usage) under Core lock before mutating s_lut_buf or s_smp */
static void lut17_drain_cdu_for_reconfig(void) {
    if (s_photo_h != S5_PHOTO_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, photo_set_active) + sizeof(s_api->photo_set_active)) &&
        s_api->photo_set_active) {
        (void)s_api->photo_set_active(s_photo_h, 0);
    }
}

static void lut17_sync_photo_state(void) {
    if (!s_api || s_photo_h == S5_PHOTO_INVALID_HANDLE)
        return;
    int do_lut   = (s_enabled && s_lut_ready && s_lut_buf != 0 && s_strength > 0);
    int do_stamp = (s_stamp_fmt > 0);
    int active   = (do_lut || do_stamp) ? 1 : 0;
    (void)s_api->photo_set_active(s_photo_h, active);
    s_api->photo_notify_cfg_changed(s_photo_h);
    if (s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, photo_set_exif) + sizeof(s_api->photo_set_exif)) &&
        s_api->photo_set_exif) {
        int style_lut = (do_lut && s5_photo_style_matches_lut(s5_photo_style_read(), s_all_styles)) ? 1 : 0;
        if (style_lut || do_stamp) {
            char note[S5_PHOTO_EXIF_NOTE_MAX];
            lut17_format_exif_note(style_lut, do_stamp, note, sizeof(note));
            (void)s_api->photo_set_exif(s_photo_h, note);
        } else {
            (void)s_api->photo_set_exif(s_photo_h, 0);
        }
    }
}

static void apply_current_mode(void) {
    lut17_drain_cdu_for_reconfig();
    s_lut_ready    = 0u;
    s_beef_ready   = 0u;
    s_sd_err       = 0u;
    s_last_rebaked = 0u;
    s5_dmb_sy();

    if (s_catalog_cnt == 0u) {
        s_mode = MODE_OFF;
        str_copy(s_active_title, "无可用LUT", sizeof(s_active_title));
        lut17_sync_photo_state();
        sync_liveview_isp();
        return;
    }

    if (s_mode == MODE_OFF) {
        str_copy(s_active_title, "关闭", sizeof(s_active_title));
        lut17_sync_photo_state();
        sync_liveview_isp();
        return;
    }

    if (s_mode > (int32_t)s_catalog_cnt)
        s_mode = (int32_t)s_catalog_cnt;
    if (s_mode < 1)
        s_mode = 1;

    if (load_catalog_s5l((uint32_t)(s_mode - 1))) {
        rebuild_active_lut();
    } else {
        s_lut_ready = 0u;
        str_copy(s_active_title, "SD加载失败", sizeof(s_active_title));
    }
    lut17_sync_photo_state();
    sync_liveview_isp();
}

/* ============================================================================
 * High-Precision 17^3 Direct-YCbCr Tetrahedral + 2x2 Bayer Dithering Kernel
 *
 * Grid nodes k in 0..16 sit at min(k*16, 255).
 * Weight mapping w = (v & 15) + (v >= 248) produces bit-exact identity for ALL
 * 256 byte values 0..255, with neutral chroma 128 landing on node 8 (w = 0).
 * SWAR 2-lane (Y + Cr) max sum = 255*16 + 14 = 4094 < 65535 (zero overflow!).
 * ============================================================================ */

static inline void process_pair_ycbcr17(
    const uint32_t *p_uv,
    uint32_t y0, uint32_t y1,
    uint32_t cb_w, uint32_t cr_w, int cb_ge_cr,
    uint32_t d0, uint32_t d1,
    unsigned char *yp, int8_t *cp)
{
    const uint32_t scb = 17u, scr = 289u, s_diag = 307u;

    /* Pixel 0 (even): SWAR 2-lane (Y + Cr together) + Cb */
    const uint32_t *p0 = p_uv + (y0 >> 4);
    uint32_t yw0 = (y0 & 15u) + (y0 >= 248u ? 1u : 0u);
    uint32_t v0 = p0[0], v3 = p0[s_diag], v1, v2;
    uint32_t w1, w2, w3;

    if (cb_ge_cr) {
        if (yw0 >= cb_w)      { v1 = p0[1];   v2 = p0[scb + 1u]; w1 = yw0;  w2 = cb_w; w3 = cr_w; }
        else if (yw0 >= cr_w) { v1 = p0[scb]; v2 = p0[scb + 1u]; w1 = cb_w; w2 = yw0;  w3 = cr_w; }
        else                  { v1 = p0[scb]; v2 = p0[scr + scb]; w1 = cb_w; w2 = cr_w; w3 = yw0; }
    } else {
        if (yw0 >= cr_w)      { v1 = p0[1];   v2 = p0[scr + 1u]; w1 = yw0;  w2 = cr_w; w3 = cb_w; }
        else if (yw0 >= cb_w) { v1 = p0[scr]; v2 = p0[scr + 1u]; w1 = cr_w; w2 = yw0;  w3 = cb_w; }
        else                  { v1 = p0[scr]; v2 = p0[scr + scb]; w1 = cr_w; w2 = cb_w; w3 = yw0; }
    }

    uint32_t k0 = 16u - w1;
    uint32_t k1 = w1 - w2;
    uint32_t k2 = w2 - w3;
    uint32_t k3 = w3;

    uint32_t d0_swar = d0 | (d0 << 16);
    uint32_t ycr = (v0 & 0x00FF00FFu) * k0 + (v1 & 0x00FF00FFu) * k1 +
                   (v2 & 0x00FF00FFu) * k2 + (v3 & 0x00FF00FFu) * k3 + d0_swar;
    uint32_t cbv = ((v0 >> 8) & 0xFFu) * k0 + ((v1 >> 8) & 0xFFu) * k1 +
                   ((v2 >> 8) & 0xFFu) * k2 + ((v3 >> 8) & 0xFFu) * k3 + d0;

    yp[0] = (uint8_t)(ycr >> 4);
    cp[0] = (int8_t)((int32_t)(cbv >> 4) - 128);
    cp[1] = (int8_t)((int32_t)(ycr >> 20) - 128);

    /* Pixel 1 (odd): ONLY Y1' needed for 4:2:2 NV16 (unsigned convex blend, 0..255 exact) */
    const uint8_t *p1b = (const uint8_t *)(p_uv + (y1 >> 4));
    uint32_t yw1 = (y1 & 15u) + (y1 >= 248u ? 1u : 0u);
    uint32_t q0 = p1b[0], q3 = p1b[s_diag << 2], q1, q2;
    uint32_t u1, u2, u3;

    if (cb_ge_cr) {
        if (yw1 >= cb_w)      { q1 = p1b[4];        q2 = p1b[(scb + 1u) << 2]; u1 = yw1;  u2 = cb_w; u3 = cr_w; }
        else if (yw1 >= cr_w) { q1 = p1b[scb << 2]; q2 = p1b[(scb + 1u) << 2]; u1 = cb_w; u2 = yw1;  u3 = cr_w; }
        else                  { q1 = p1b[scb << 2]; q2 = p1b[(scr + scb) << 2]; u1 = cb_w; u2 = cr_w; u3 = yw1; }
    } else {
        if (yw1 >= cr_w)      { q1 = p1b[4];        q2 = p1b[(scr + 1u) << 2]; u1 = yw1;  u2 = cr_w; u3 = cb_w; }
        else if (yw1 >= cb_w) { q1 = p1b[scr << 2]; q2 = p1b[(scr + 1u) << 2]; u1 = cr_w; u2 = yw1;  u3 = cb_w; }
        else                  { q1 = p1b[scr << 2]; q2 = p1b[(scr + scb) << 2]; u1 = cr_w; u2 = cb_w; u3 = yw1; }
    }

    uint32_t j0 = 16u - u1;
    uint32_t j1 = u1 - u2;
    uint32_t j2 = u2 - u3;
    uint32_t j3 = u3;
    yp[1] = (uint8_t)((q0 * j0 + q1 * j1 + q2 * j2 + q3 * j3 + d1) >> 4);
}

/* High-Precision 33^3 Direct-YCbCr Tetrahedral Scalar Pair Kernel (NV16 tail + NV12).
 * Grid nodes k in 0..32 sit at min(k*8, 255); neutral 128 lands exactly on node 16!
 * Weight mapping w = (v & 7) + (v >= 252) produces 100% bit-exact identity across 0..255. */
static inline void process_pair_ycbcr33(
    const uint32_t *p_uv,
    uint32_t y0, uint32_t y1,
    uint32_t cb_w, uint32_t cr_w, int cb_ge_cr,
    uint32_t d0, uint32_t d1,
    unsigned char *yp, int8_t *cp)
{
    const uint32_t scb = 33u, scr = 1089u, s_diag = 1123u;

    const uint32_t *p0 = p_uv + (y0 >> 3);
    uint32_t yw0 = (y0 & 7u) + (y0 >= 252u ? 1u : 0u);
    uint32_t v0 = p0[0], v3 = p0[s_diag], v1, v2;
    uint32_t w1, w2, w3;

    if (cb_ge_cr) {
        if (yw0 >= cb_w)      { v1 = p0[1];   v2 = p0[scb + 1u]; w1 = yw0;  w2 = cb_w; w3 = cr_w; }
        else if (yw0 >= cr_w) { v1 = p0[scb]; v2 = p0[scb + 1u]; w1 = cb_w; w2 = yw0;  w3 = cr_w; }
        else                  { v1 = p0[scb]; v2 = p0[scr + scb]; w1 = cb_w; w2 = cr_w; w3 = yw0; }
    } else {
        if (yw0 >= cr_w)      { v1 = p0[1];   v2 = p0[scr + 1u]; w1 = yw0;  w2 = cr_w; w3 = cb_w; }
        else if (yw0 >= cb_w) { v1 = p0[scr]; v2 = p0[scr + 1u]; w1 = cr_w; w2 = yw0;  w3 = cb_w; }
        else                  { v1 = p0[scr]; v2 = p0[scr + scb]; w1 = cr_w; w2 = cb_w; w3 = yw0; }
    }

    uint32_t k0 = 8u - w1;
    uint32_t k1 = w1 - w2;
    uint32_t k2 = w2 - w3;
    uint32_t k3 = w3;

    uint32_t d0_swar = d0 | (d0 << 16);
    uint32_t ycr = (v0 & 0x00FF00FFu) * k0 + (v1 & 0x00FF00FFu) * k1 +
                   (v2 & 0x00FF00FFu) * k2 + (v3 & 0x00FF00FFu) * k3 + d0_swar;
    uint32_t cbv = ((v0 >> 8) & 0xFFu) * k0 + ((v1 >> 8) & 0xFFu) * k1 +
                   ((v2 >> 8) & 0xFFu) * k2 + ((v3 >> 8) & 0xFFu) * k3 + d0;

    yp[0] = (uint8_t)(ycr >> 3);
    cp[0] = (int8_t)((int32_t)(cbv >> 3) - 128);
    cp[1] = (int8_t)((int32_t)(ycr >> 19) - 128);

    const uint8_t *p1b = (const uint8_t *)(p_uv + (y1 >> 3));
    uint32_t yw1 = (y1 & 7u) + (y1 >= 252u ? 1u : 0u);
    uint32_t q0 = p1b[0], q3 = p1b[s_diag << 2], q1, q2;
    uint32_t u1, u2, u3;

    if (cb_ge_cr) {
        if (yw1 >= cb_w)      { q1 = p1b[4];        q2 = p1b[(scb + 1u) << 2]; u1 = yw1;  u2 = cb_w; u3 = cr_w; }
        else if (yw1 >= cr_w) { q1 = p1b[scb << 2]; q2 = p1b[(scb + 1u) << 2]; u1 = cb_w; u2 = yw1;  u3 = cr_w; }
        else                  { q1 = p1b[scb << 2]; q2 = p1b[(scr + scb) << 2]; u1 = cb_w; u2 = cr_w; u3 = yw1; }
    } else {
        if (yw1 >= cr_w)      { q1 = p1b[4];        q2 = p1b[(scr + 1u) << 2]; u1 = yw1;  u2 = cr_w; u3 = cb_w; }
        else if (yw1 >= cb_w) { q1 = p1b[scr << 2]; q2 = p1b[(scr + 1u) << 2]; u1 = cr_w; u2 = yw1;  u3 = cb_w; }
        else                  { q1 = p1b[scr << 2]; q2 = p1b[(scr + scb) << 2]; u1 = cr_w; u2 = cb_w; u3 = yw1; }
    }

    uint32_t j0 = 8u - u1;
    uint32_t j1 = u1 - u2;
    uint32_t j2 = u2 - u3;
    uint32_t j3 = u3;
    yp[1] = (uint8_t)((q0 * j0 + q1 * j1 + q2 * j2 + q3 * j3 + d1) >> 3);
}

/* ============================================================================
 * CDU Hardware JPEG Encoder Hooks (03_program @ 0x068243C0 callers A & B)
 * Supports BOTH NV16 (4:2:2, fmt_48!=0) and NV12 (4:2:0, fmt_48==0),
 * BOTH Bank 0 cached VA (per-row L1-hot cache sync) and Bank 1 uncached VA,
 * and automatic Pass-2 rate-control deduplication (NEVER double-bakes!).
 * ============================================================================ */

/* Fast 4x-unrolled per-row L1/L2 D-Cache helpers (128 B/iter, avoids 16k dsb stalls) */
static inline void dcache_clean_inv_span(uint32_t addr, uint32_t span) {
    uint32_t p = addr & ~31u;
    uint32_t end = p + span;
    for (; p + 128u <= end; p += 128u) {
        uint32_t p1 = p + 32u, p2 = p + 64u, p3 = p + 96u;
        __asm__ volatile(
            "mcr p15, 0, %0, c7, c14, 1\n\t"
            "mcr p15, 0, %1, c7, c14, 1\n\t"
            "mcr p15, 0, %2, c7, c14, 1\n\t"
            "mcr p15, 0, %3, c7, c14, 1"
            :: "r"(p), "r"(p1), "r"(p2), "r"(p3) : "memory");
    }
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
}

static inline void dcache_clean_span(uint32_t addr, uint32_t span) {
    uint32_t p = addr & ~31u;
    uint32_t end = p + span;
    for (; p + 128u <= end; p += 128u) {
        uint32_t p1 = p + 32u, p2 = p + 64u, p3 = p + 96u;
        __asm__ volatile(
            "mcr p15, 0, %0, c7, c10, 1\n\t"
            "mcr p15, 0, %1, c7, c10, 1\n\t"
            "mcr p15, 0, %2, c7, c10, 1\n\t"
            "mcr p15, 0, %3, c7, c10, 1"
            :: "r"(p), "r"(p1), "r"(p2), "r"(p3) : "memory");
    }
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
}

/* Branchless 3-bit tetrahedron packed vertex offsets: low16 = off1, high16 = off2.
 * code = ((yw>=cbw)<<2) | ((cbw>=crw)<<1) | (yw>=crw) -> 100% bit-exact with scalar! */
static const uint32_t TET_OFF[8] = {
    (306u << 16) | 289u,
    (306u << 16) | 289u,
    (306u << 16) |  17u,
    ( 18u << 16) |  17u,
    (290u << 16) | 289u,
    (290u << 16) |   1u,
    ( 18u << 16) |   1u,
    ( 18u << 16) |   1u,
};

/* Helper: NEON 4-even-pixel gather directly into Q-regs via vld1q_lane_u32 (ZERO stack arrays!)
 * Returns packed 16 bytes: [Y0',Cb0',Cr0',0, Y1',Cb1',Cr1',0, Y2',Cb2',Cr2',0, Y3',Cb3',Cr3',0] */
__attribute__((optimize("O3"), always_inline))
static inline uint8x16_t neon_even4_interp(
    const uint32_t *lut4, const uint16_t *idx, const uint8_t *cd,
    uint8x8_t ek0, uint8x8_t ek1, uint8x8_t ek2, uint8x8_t ek3,
    uint8x8_t tbl_lo, uint8x8_t tbl_hi, uint16x8_t vd0)
{
    uint32x4_t v0 = vdupq_n_u32(0u), v1 = vdupq_n_u32(0u);
    uint32x4_t v2 = vdupq_n_u32(0u), v3 = vdupq_n_u32(0u);
    const uint32_t *p;
    uint32_t off;

    p = lut4 + idx[0]; off = TET_OFF[cd[0]];
    v0 = vld1q_lane_u32(p, v0, 0); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 0);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 0); v3 = vld1q_lane_u32(p + 307u, v3, 0);

    p = lut4 + idx[1]; off = TET_OFF[cd[1]];
    v0 = vld1q_lane_u32(p, v0, 1); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 1);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 1); v3 = vld1q_lane_u32(p + 307u, v3, 1);

    p = lut4 + idx[2]; off = TET_OFF[cd[2]];
    v0 = vld1q_lane_u32(p, v0, 2); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 2);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 2); v3 = vld1q_lane_u32(p + 307u, v3, 2);

    p = lut4 + idx[3]; off = TET_OFF[cd[3]];
    v0 = vld1q_lane_u32(p, v0, 3); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 3);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 3); v3 = vld1q_lane_u32(p + 307u, v3, 3);

    uint8x16_t b0 = vreinterpretq_u8_u32(v0), b1 = vreinterpretq_u8_u32(v1);
    uint8x16_t b2 = vreinterpretq_u8_u32(v2), b3 = vreinterpretq_u8_u32(v3);

    uint16x8_t sl = vmull_u8(vget_low_u8(b0), vtbl1_u8(ek0, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b1), vtbl1_u8(ek1, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b2), vtbl1_u8(ek2, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b3), vtbl1_u8(ek3, tbl_lo));

    uint16x8_t sh = vmull_u8(vget_high_u8(b0), vtbl1_u8(ek0, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b1), vtbl1_u8(ek1, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b2), vtbl1_u8(ek2, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b3), vtbl1_u8(ek3, tbl_hi));

    return vcombine_u8(vshrn_n_u16(vaddq_u16(sl, vd0), 4),
                       vshrn_n_u16(vaddq_u16(sh, vd0), 4));
}

__attribute__((optimize("O3"), hot, noinline))
static void apply_lut17_nv16_strip(uint32_t y_va, uint32_t c_va, uint32_t w,
                                   uint32_t r_start, uint32_t r_end,
                                   uint32_t ys, uint32_t cs,
                                   int y_cached, int c_cached, int use_dith,
                                   uint32_t dith_mul, uint32_t dith_add,
                                   Lut17StripProf *prof) {
    const uint32_t *const lut4 = s_lut_buf->ycbcr;
    const uint8_t  *const luty = s_lut17_y;
    const uint32_t span = (w + 31u) & ~31u;

    static const uint8_t BCAST_01[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };
    static const uint8_t BCAST_23[8] = { 2, 2, 2, 2, 3, 3, 3, 3 };
    const uint8x8_t tbl_01 = vld1_u8(BCAST_01);
    const uint8x8_t tbl_23 = vld1_u8(BCAST_23);

    for (uint32_t row = r_start; row < r_end; ++row) {
        uint32_t t0 = prof ? s5_prof_cyc() : 0u;
        uint32_t y_row_va = y_va + row * ys;
        uint32_t c_row_va = c_va + row * cs;
        if (y_cached) dcache_clean_inv_span(y_row_va, span);
        if (c_cached) dcache_clean_inv_span(c_row_va, span);
        if (y_cached || c_cached) __asm__ volatile("dsb sy" ::: "memory");
        uint32_t t1 = prof ? s5_prof_cyc() : 0u;

        uint8_t *y_row = (uint8_t *)(uintptr_t)y_row_va;
        int8_t  *c_row = (int8_t  *)(uintptr_t)c_row_va;
        uint32_t odd = (row * dith_mul + dith_add) & 1u;
        uint32_t d0 = use_dith ? (odd ? 14u : 2u) : 8u;
        uint32_t d1 = use_dith ? (odd ?  6u : 10u) : 8u;
        const uint16x8_t vd0 = vdupq_n_u16((uint16_t)d0);
        const uint16x8_t vd1 = vdupq_n_u16((uint16_t)d1);

        uint32_t x = 0u;
        for (; x + 16u <= w; x += 16u) {
            __builtin_prefetch(y_row + x + 128u, 1, 0);
            __builtin_prefetch(c_row + x + 128u, 1, 0);

            /* 1. Hardware-deinterleave 16 Y + 16 CbCr bytes in 2 NEON ops */
            uint8x8x2_t vy = vld2_u8(y_row + x);
            uint8x8x2_t vc = vld2_u8((const uint8_t *)(c_row + x));
            uint8x8_t vcb  = veor_u8(vc.val[0], vdup_n_u8(0x80u));
            uint8x8_t vcr  = veor_u8(vc.val[1], vdup_n_u8(0x80u));

            /* 2. Exact 0..16 weights + base UV index in NEON (1-cycle vmov.i8 constants) */
            uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(15u)), vcge_u8(vcb, vdup_n_u8(248u)));
            uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(15u)), vcge_u8(vcr, vdup_n_u8(248u)));
            uint8x8_t m_cb_cr = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
            uint8x8_t cri = vshr_n_u8(vcr, 4);
            uint16x8_t uv_base = vmlal_u8(vmlal_u8(vshll_n_u8(cri, 8), cri, vdup_n_u8(33u)),
                                          vshr_n_u8(vcb, 4), vdup_n_u8(17u));

            /* 3. Phase A: 8 ODD pixels FIRST (direct vld1_lane_u8 from 4.8 KB luty -> zero spills!) */
            uint8x8_t out_y1;
            {
                uint8x8_t y1w = vsub_u8(vand_u8(vy.val[1], vdup_n_u8(15u)), vcge_u8(vy.val[1], vdup_n_u8(248u)));
                uint8x8_t cd1_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y1w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                          vand_u8(vcge_u8(y1w, crw), vdup_n_u8(1u)));
                uint8x8_t o_mx = vmax_u8(y1w, cbw), o_mn = vmin_u8(y1w, cbw);
                uint8x8_t o_w1 = vmax_u8(o_mx, crw), o_t = vmin_u8(o_mx, crw);
                uint8x8_t o_w2 = vmax_u8(o_mn, o_t), o_w3 = vmin_u8(o_mn, o_t);

                uint16_t idx1[8];
                uint8_t  cd1[8];
                vst1q_u16(idx1, vaddw_u8(uv_base, vshr_n_u8(vy.val[1], 4)));
                vst1_u8(cd1, cd1_v);

                uint8x8_t q0 = vdup_n_u8(0u), q1 = vdup_n_u8(0u);
                uint8x8_t q2 = vdup_n_u8(0u), q3 = vdup_n_u8(0u);
                const uint8_t *po;
                uint32_t off;
                #define GATHER_ODD(L) \
                    po = luty + idx1[L]; off = TET_OFF[cd1[L]]; \
                    q0 = vld1_lane_u8(po, q0, L); q1 = vld1_lane_u8(po + (off & 0xFFFFu), q1, L); \
                    q2 = vld1_lane_u8(po + (off >> 16), q2, L); q3 = vld1_lane_u8(po + 307u, q3, L)
                GATHER_ODD(0); GATHER_ODD(1); GATHER_ODD(2); GATHER_ODD(3);
                GATHER_ODD(4); GATHER_ODD(5); GATHER_ODD(6); GATHER_ODD(7);
                #undef GATHER_ODD

                uint16x8_t acc_o = vmull_u8(q0, vsub_u8(vdup_n_u8(16u), o_w1));
                acc_o = vmlal_u8(acc_o, q1, vsub_u8(o_w1, o_w2));
                acc_o = vmlal_u8(acc_o, q2, vsub_u8(o_w2, o_w3));
                acc_o = vmlal_u8(acc_o, q3, o_w3);
                out_y1 = vshrn_n_u16(vaddq_u16(acc_o, vd1), 4);
            }

            /* 4. Phase B: 8 EVEN pixels (4 at a time via vld1q_lane_u32 -> zero stack arrays!) */
            uint8x8_t y0w = vsub_u8(vand_u8(vy.val[0], vdup_n_u8(15u)), vcge_u8(vy.val[0], vdup_n_u8(248u)));
            uint8x8_t cd0_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y0w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                      vand_u8(vcge_u8(y0w, crw), vdup_n_u8(1u)));
            uint8x8_t e_mx = vmax_u8(y0w, cbw), e_mn = vmin_u8(y0w, cbw);
            uint8x8_t e_w1 = vmax_u8(e_mx, crw), e_t = vmin_u8(e_mx, crw);
            uint8x8_t e_w2 = vmax_u8(e_mn, e_t), e_w3 = vmin_u8(e_mn, e_t);
            uint8x8_t ek0  = vsub_u8(vdup_n_u8(16u), e_w1);
            uint8x8_t ek1  = vsub_u8(e_w1, e_w2);
            uint8x8_t ek2  = vsub_u8(e_w2, e_w3);
            uint8x8_t ek3  = e_w3;

            uint16_t idx0[8];
            uint8_t  cd0[8];
            vst1q_u16(idx0, vaddw_u8(uv_base, vshr_n_u8(vy.val[0], 4)));
            vst1_u8(cd0, cd0_v);

            uint8x16_t lo4 = neon_even4_interp(lut4, idx0, cd0, ek0, ek1, ek2, ek3, tbl_01, tbl_23, vd0);
            uint8x16_t hi4 = neon_even4_interp(lut4, idx0 + 4, cd0 + 4,
                                               vext_u8(ek0, ek0, 4), vext_u8(ek1, ek1, 4),
                                               vext_u8(ek2, ek2, 4), vext_u8(ek3, ek3, 4),
                                               tbl_01, tbl_23, vd0);

            /* 5. Extract 8 Y0 / 8 Cb / 8 Cr in 3 single-cycle vuzp ops (zero vtbl4 tables!) */
            uint8x16x2_t u0 = vuzpq_u8(lo4, hi4);  /* val[0]=Y0,Cr0..Y7,Cr7; val[1]=Cb0,0..Cb7,0 */
            uint8x8x2_t ycr = vuzp_u8(vget_low_u8(u0.val[0]), vget_high_u8(u0.val[0]));
            uint8x8x2_t cbz = vuzp_u8(vget_low_u8(u0.val[1]), vget_high_u8(u0.val[1]));

            uint8x8x2_t y_out = {{ ycr.val[0], out_y1 }};
            uint8x8x2_t c_out = {{ veor_u8(cbz.val[0], vdup_n_u8(0x80u)),
                                   veor_u8(ycr.val[1], vdup_n_u8(0x80u)) }};
            vst2_u8(y_row + x, y_out);
            vst2_u8((uint8_t *)(c_row + x), c_out);
        }

        /* Scalar tail for widths not divisible by 16 (e.g. 1620 = 101*16 + 4) */
        for (; x < w; x += 2u) {
            uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
            uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
            const uint32_t *p_uv = lut4 + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
            uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
            uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
            process_pair_ycbcr17(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w,
                                 cb_w >= cr_w, d0, d1, y_row + x, c_row + x);
        }

        uint32_t t2 = prof ? s5_prof_cyc() : 0u;
        if (y_cached) dcache_clean_span(y_row_va, span);
        if (c_cached) dcache_clean_span(c_row_va, span);
        if (prof) {
            uint32_t t3 = s5_prof_cyc();
            prof->cyc_inv += (uint64_t)(uint32_t)(t1 - t0);
            prof->cyc_pix += (uint64_t)(uint32_t)(t2 - t1);
            prof->cyc_cln += (uint64_t)(uint32_t)(t3 - t2);
        }
    }
}

/* Branchless 3-bit tetrahedron vertex offsets for 33^3 (dY=1, dCb=33, dCr=1089, dDiag=1123) */
static const uint32_t TET_OFF33[8] = {
    (1122u << 16) | 1089u,
    (1122u << 16) | 1089u,
    (1122u << 16) |   33u,
    (  34u << 16) |   33u,
    (1090u << 16) | 1089u,
    (1090u << 16) |    1u,
    (  34u << 16) |    1u,
    (  34u << 16) |    1u,
};

__attribute__((optimize("O3"), always_inline))
static inline uint8x16_t neon_even4_interp33(
    const uint32_t *lut4, const uint16_t *idx, const uint8_t *cd,
    uint8x8_t ek0, uint8x8_t ek1, uint8x8_t ek2, uint8x8_t ek3,
    uint8x8_t tbl_lo, uint8x8_t tbl_hi, uint16x8_t vd0)
{
    uint32x4_t v0 = vdupq_n_u32(0u), v1 = vdupq_n_u32(0u);
    uint32x4_t v2 = vdupq_n_u32(0u), v3 = vdupq_n_u32(0u);
    const uint32_t *p;
    uint32_t off;

    p = lut4 + idx[0]; off = TET_OFF33[cd[0]];
    v0 = vld1q_lane_u32(p, v0, 0); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 0);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 0); v3 = vld1q_lane_u32(p + 1123u, v3, 0);

    p = lut4 + idx[1]; off = TET_OFF33[cd[1]];
    v0 = vld1q_lane_u32(p, v0, 1); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 1);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 1); v3 = vld1q_lane_u32(p + 1123u, v3, 1);

    p = lut4 + idx[2]; off = TET_OFF33[cd[2]];
    v0 = vld1q_lane_u32(p, v0, 2); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 2);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 2); v3 = vld1q_lane_u32(p + 1123u, v3, 2);

    p = lut4 + idx[3]; off = TET_OFF33[cd[3]];
    v0 = vld1q_lane_u32(p, v0, 3); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, 3);
    v2 = vld1q_lane_u32(p + (off >> 16), v2, 3); v3 = vld1q_lane_u32(p + 1123u, v3, 3);

    uint8x16_t b0 = vreinterpretq_u8_u32(v0), b1 = vreinterpretq_u8_u32(v1);
    uint8x16_t b2 = vreinterpretq_u8_u32(v2), b3 = vreinterpretq_u8_u32(v3);

    uint16x8_t sl = vmull_u8(vget_low_u8(b0), vtbl1_u8(ek0, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b1), vtbl1_u8(ek1, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b2), vtbl1_u8(ek2, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b3), vtbl1_u8(ek3, tbl_lo));

    uint16x8_t sh = vmull_u8(vget_high_u8(b0), vtbl1_u8(ek0, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b1), vtbl1_u8(ek1, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b2), vtbl1_u8(ek2, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b3), vtbl1_u8(ek3, tbl_hi));

    return vcombine_u8(vshrn_n_u16(vaddq_u16(sl, vd0), 3),
                       vshrn_n_u16(vaddq_u16(sh, vd0), 3));
}

/* True 33^3 NEON 16-pixel NV16 strip kernel:
 * Runs EVEN pixels FIRST so their (cb_i, cr_i) lines warm L1 D-Cache, then ODD pixels read
 * byte-0 (Y') directly from s_lut_buf.ycbcr (zero 35 KB duplicate luty table!). */
__attribute__((optimize("O3"), hot, noinline))
static void apply_lut33_nv16_strip(uint32_t y_va, uint32_t c_va, uint32_t w,
                                   uint32_t r_start, uint32_t r_end,
                                   uint32_t ys, uint32_t cs,
                                   int y_cached, int c_cached, int use_dith,
                                   uint32_t dith_mul, uint32_t dith_add,
                                   Lut17StripProf *prof) {
    const uint32_t *const lut4 = s_lut_buf->ycbcr;
    const uint32_t span = (w + 31u) & ~31u;

    static const uint8_t BCAST_01[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };
    static const uint8_t BCAST_23[8] = { 2, 2, 2, 2, 3, 3, 3, 3 };
    const uint8x8_t tbl_01 = vld1_u8(BCAST_01);
    const uint8x8_t tbl_23 = vld1_u8(BCAST_23);

    for (uint32_t row = r_start; row < r_end; ++row) {
        uint32_t t0 = prof ? s5_prof_cyc() : 0u;
        uint32_t y_row_va = y_va + row * ys;
        uint32_t c_row_va = c_va + row * cs;
        if (y_cached) dcache_clean_inv_span(y_row_va, span);
        if (c_cached) dcache_clean_inv_span(c_row_va, span);
        if (y_cached || c_cached) __asm__ volatile("dsb sy" ::: "memory");
        uint32_t t1 = prof ? s5_prof_cyc() : 0u;

        uint8_t *y_row = (uint8_t *)(uintptr_t)y_row_va;
        int8_t  *c_row = (int8_t  *)(uintptr_t)c_row_va;
        uint32_t odd = (row * dith_mul + dith_add) & 1u;
        uint32_t d0 = use_dith ? (odd ? 7u : 1u) : 4u;
        uint32_t d1 = use_dith ? (odd ? 3u : 5u) : 4u;
        const uint16x8_t vd0 = vdupq_n_u16((uint16_t)d0);
        const uint16x8_t vd1 = vdupq_n_u16((uint16_t)d1);

        uint32_t x = 0u;
        for (; x + 16u <= w; x += 16u) {
            __builtin_prefetch(y_row + x + 128u, 1, 0);
            __builtin_prefetch(c_row + x + 128u, 1, 0);

            uint8x8x2_t vy = vld2_u8(y_row + x);
            uint8x8x2_t vc = vld2_u8((const uint8_t *)(c_row + x));
            uint8x8_t vcb  = veor_u8(vc.val[0], vdup_n_u8(0x80u));
            uint8x8_t vcr  = veor_u8(vc.val[1], vdup_n_u8(0x80u));

            /* Exact 0..8 weights + 33^3 base UV index (cri*1089 + cbi*33 <= 34782, fits u16!) */
            uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(7u)), vcge_u8(vcb, vdup_n_u8(252u)));
            uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(7u)), vcge_u8(vcr, vdup_n_u8(252u)));
            uint8x8_t m_cb_cr = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
            uint8x8_t cri = vshr_n_u8(vcr, 3);
            uint8x8_t cbi = vshr_n_u8(vcb, 3);
            uint16x8_t uv_base = vmlal_u8(vmlal_u8(vshlq_n_u16(vmovl_u8(cri), 10),
                                                   cri, vdup_n_u8(65u)),
                                          cbi, vdup_n_u8(33u));

            /* Phase A: 8 EVEN pixels FIRST (warms L1 lines for adjacent odd pixels!) */
            uint8x8_t y0w = vsub_u8(vand_u8(vy.val[0], vdup_n_u8(7u)), vcge_u8(vy.val[0], vdup_n_u8(252u)));
            uint8x8_t cd0_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y0w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                      vand_u8(vcge_u8(y0w, crw), vdup_n_u8(1u)));
            uint8x8_t e_mx = vmax_u8(y0w, cbw), e_mn = vmin_u8(y0w, cbw);
            uint8x8_t e_w1 = vmax_u8(e_mx, crw), e_t = vmin_u8(e_mx, crw);
            uint8x8_t e_w2 = vmax_u8(e_mn, e_t), e_w3 = vmin_u8(e_mn, e_t);
            uint8x8_t ek0  = vsub_u8(vdup_n_u8(8u), e_w1);
            uint8x8_t ek1  = vsub_u8(e_w1, e_w2);
            uint8x8_t ek2  = vsub_u8(e_w2, e_w3);
            uint8x8_t ek3  = e_w3;

            uint16_t idx0[8];
            uint8_t  cd0[8];
            vst1q_u16(idx0, vaddw_u8(uv_base, vshr_n_u8(vy.val[0], 3)));
            vst1_u8(cd0, cd0_v);

            uint8x16_t lo4 = neon_even4_interp33(lut4, idx0, cd0, ek0, ek1, ek2, ek3, tbl_01, tbl_23, vd0);
            uint8x16_t hi4 = neon_even4_interp33(lut4, idx0 + 4, cd0 + 4,
                                                 vext_u8(ek0, ek0, 4), vext_u8(ek1, ek1, 4),
                                                 vext_u8(ek2, ek2, 4), vext_u8(ek3, ek3, 4),
                                                 tbl_01, tbl_23, vd0);

            /* Phase B: 8 ODD pixels directly reading byte-0 (Y') of L1-warmed lut4! */
            uint8x8_t out_y1;
            {
                uint8x8_t y1w = vsub_u8(vand_u8(vy.val[1], vdup_n_u8(7u)), vcge_u8(vy.val[1], vdup_n_u8(252u)));
                uint8x8_t cd1_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y1w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                          vand_u8(vcge_u8(y1w, crw), vdup_n_u8(1u)));
                uint8x8_t o_mx = vmax_u8(y1w, cbw), o_mn = vmin_u8(y1w, cbw);
                uint8x8_t o_w1 = vmax_u8(o_mx, crw), o_t = vmin_u8(o_mx, crw);
                uint8x8_t o_w2 = vmax_u8(o_mn, o_t), o_w3 = vmin_u8(o_mn, o_t);

                uint16_t idx1[8];
                uint8_t  cd1[8];
                vst1q_u16(idx1, vaddw_u8(uv_base, vshr_n_u8(vy.val[1], 3)));
                vst1_u8(cd1, cd1_v);

                uint8x8_t q0 = vdup_n_u8(0u), q1 = vdup_n_u8(0u);
                uint8x8_t q2 = vdup_n_u8(0u), q3 = vdup_n_u8(0u);
                const uint32_t *po;
                uint32_t off;
                #define GATHER_ODD33(L) \
                    po = lut4 + idx1[L]; off = TET_OFF33[cd1[L]]; \
                    q0 = vld1_lane_u8((const uint8_t *)po, q0, L); \
                    q1 = vld1_lane_u8((const uint8_t *)(po + (off & 0xFFFFu)), q1, L); \
                    q2 = vld1_lane_u8((const uint8_t *)(po + (off >> 16)), q2, L); \
                    q3 = vld1_lane_u8((const uint8_t *)(po + 1123u), q3, L)
                GATHER_ODD33(0); GATHER_ODD33(1); GATHER_ODD33(2); GATHER_ODD33(3);
                GATHER_ODD33(4); GATHER_ODD33(5); GATHER_ODD33(6); GATHER_ODD33(7);
                #undef GATHER_ODD33

                uint16x8_t acc_o = vmull_u8(q0, vsub_u8(vdup_n_u8(8u), o_w1));
                acc_o = vmlal_u8(acc_o, q1, vsub_u8(o_w1, o_w2));
                acc_o = vmlal_u8(acc_o, q2, vsub_u8(o_w2, o_w3));
                acc_o = vmlal_u8(acc_o, q3, o_w3);
                out_y1 = vshrn_n_u16(vaddq_u16(acc_o, vd1), 3);
            }

            uint8x16x2_t u0 = vuzpq_u8(lo4, hi4);
            uint8x8x2_t ycr = vuzp_u8(vget_low_u8(u0.val[0]), vget_high_u8(u0.val[0]));
            uint8x8x2_t cbz = vuzp_u8(vget_low_u8(u0.val[1]), vget_high_u8(u0.val[1]));

            uint8x8x2_t y_out = {{ ycr.val[0], out_y1 }};
            uint8x8x2_t c_out = {{ veor_u8(cbz.val[0], vdup_n_u8(0x80u)),
                                   veor_u8(ycr.val[1], vdup_n_u8(0x80u)) }};
            vst2_u8(y_row + x, y_out);
            vst2_u8((uint8_t *)(c_row + x), c_out);
        }

        /* Scalar tail for widths not divisible by 16 (e.g. 1620 = 101*16 + 4) */
        for (; x < w; x += 2u) {
            uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
            uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
            const uint32_t *p_uv = lut4 + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
            uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
            uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
            process_pair_ycbcr33(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w,
                                 cb_w >= cr_w, d0, d1, y_row + x, c_row + x);
        }

        uint32_t t2 = prof ? s5_prof_cyc() : 0u;
        if (y_cached) dcache_clean_span(y_row_va, span);
        if (c_cached) dcache_clean_span(c_row_va, span);
        if (prof) {
            uint32_t t3 = s5_prof_cyc();
            prof->cyc_inv += (uint64_t)(uint32_t)(t1 - t0);
            prof->cyc_pix += (uint64_t)(uint32_t)(t2 - t1);
            prof->cyc_cln += (uint64_t)(uint32_t)(t3 - t2);
        }
    }
}

static void lut17_smp_strip_cb(void *user_ctx, uint32_t r0, uint32_t r1, uint32_t worker_idx) {
    const S5LutStripCtx *c = (const S5LutStripCtx *)user_ctx;
    Lut17StripProf *prof = (worker_idx == 0u) ? c->main_prof : 0;
    if (c->grid == 33u) {
        apply_lut33_nv16_strip(c->y_va, c->c_va, c->w, r0, r1, c->ys, c->cs,
                               c->y_cached, c->c_cached, c->use_dith,
                               c->dith_mul, c->dith_add, prof);
    } else {
        apply_lut17_nv16_strip(c->y_va, c->c_va, c->w, r0, r1, c->ys, c->cs,
                               c->y_cached, c->c_cached, c->use_dith,
                               c->dith_mul, c->dith_add, prof);
    }
}

static void apply_lut17_nv16(uint32_t y_va, uint32_t c_va, uint32_t w, uint32_t h,
                             uint32_t ys, uint32_t cs, int y_cached, int c_cached, int use_dith,
                             uint32_t dith_mul, uint32_t dith_add,
                             S5ProfSession *out_prof) {
    Lut17StripProf sp = { 0u, 0u, 0u };
    S5LutStripCtx ctx = {
        .y_va = y_va, .c_va = c_va, .w = w, .ys = ys, .cs = cs,
        .y_cached = y_cached, .c_cached = c_cached, .use_dith = use_dith,
        .dith_mul = dith_mul, .dith_add = dith_add, .grid = s_lut_grid,
        .main_prof = &sp,
    };
    S5SmpRunStats st;
    uint32_t cur_core = s5_prof_core_id();
    s5_smp_pool_run(&s_smp, s_smp_en, h, 16u, 64u, lut17_smp_strip_cb, &ctx, &st);

    if (out_prof) {
        out_prof->phase_cyc[PROF_PH_INV]  += sp.cyc_inv;
        out_prof->phase_cyc[PROF_PH_PIX]  += sp.cyc_pix;
        out_prof->phase_cyc[PROF_PH_CLN]  += sp.cyc_cln;
        out_prof->phase_cyc[PROF_PH_WAIT] += st.cyc_wait;
        out_prof->cpu_core      = cur_core;
        out_prof->core_work[0] += st.units_done[0];
        out_prof->core_work[1] += st.units_done[1];
        out_prof->core_work[2] += st.units_done[2];
        out_prof->main_units   += w * st.units_done[0];
        if (st.smp_used || out_prof->smp_used == 0u) {
            out_prof->w_core[0] = st.w_core[0];
            out_prof->w_core[1] = st.w_core[1];
        }
        out_prof->smp_used |= st.smp_used;
    }
}

__attribute__((noinline))
static void apply_lut17_nv12(uint32_t y_va, uint32_t c_va, uint32_t w, uint32_t h,
                             uint32_t ys, uint32_t cs, int y_cached, int c_cached, int use_dith) {
    /* 4:2:0 NV12: 2 Y rows share 1 CbCr row; average output Cb/Cr across the 2 rows */
    uint32_t span = (w + 31u) & ~31u;
    for (uint32_t row = 0u; row + 1u < h; row += 2u) {
        uint32_t y0_va = y_va + row * ys;
        uint32_t y1_va = y_va + (row + 1u) * ys;
        uint32_t cr_va = c_va + (row >> 1) * cs;
        if (y_cached) {
            s_api->dcache_clean_inv(y0_va, span);
            s_api->dcache_clean_inv(y1_va, span);
        }
        if (c_cached) s_api->dcache_clean_inv(cr_va, span);

        uint8_t *y0_row = (uint8_t *)(uintptr_t)y0_va;
        uint8_t *y1_row = (uint8_t *)(uintptr_t)y1_va;
        int8_t  *c_row  = (int8_t  *)(uintptr_t)cr_va;
        const int is33  = (s_lut_grid == 33u);
        uint32_t d0a = is33 ? (use_dith ? 1u : 4u) : (use_dith ? 2u  : 8u);
        uint32_t d1a = is33 ? (use_dith ? 5u : 4u) : (use_dith ? 10u : 8u);
        uint32_t d0b = is33 ? (use_dith ? 7u : 4u) : (use_dith ? 14u : 8u);
        uint32_t d1b = is33 ? (use_dith ? 3u : 4u) : (use_dith ? 6u  : 8u);

        uint32_t x = 0u;
        for (; x + 8u <= w; x += 8u) {
            union { uint32_t u[2]; uint8_t b[8]; } ya, yb;
            union { uint32_t u[2]; int8_t  b[8]; } cb;
            uint32_t *y0w = (uint32_t *)(uintptr_t)(y0_row + x);
            uint32_t *y1w = (uint32_t *)(uintptr_t)(y1_row + x);
            uint32_t *cw  = (uint32_t *)(uintptr_t)(c_row + x);
            ya.u[0] = y0w[0]; ya.u[1] = y0w[1];
            yb.u[0] = y1w[0]; yb.u[1] = y1w[1];
            cb.u[0] = cw[0];  cb.u[1] = cw[1];
            for (uint32_t k = 0u; k < 8u; k += 2u) {
                uint32_t cb_u = (uint32_t)((int32_t)cb.b[k] + 128);
                uint32_t cr_u = (uint32_t)((int32_t)cb.b[k + 1u] + 128);
                int8_t ca[2], cb2[2];
                if (is33) {
                    const uint32_t *p_uv = s_lut_buf->ycbcr + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
                    uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
                    uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
                    process_pair_ycbcr33(p_uv, ya.b[k], ya.b[k + 1u], cb_w, cr_w,
                                         cb_w >= cr_w, d0a, d1a, ya.b + k, ca);
                    process_pair_ycbcr33(p_uv, yb.b[k], yb.b[k + 1u], cb_w, cr_w,
                                         cb_w >= cr_w, d0b, d1b, yb.b + k, cb2);
                } else {
                    const uint32_t *p_uv = s_lut_buf->ycbcr + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
                    uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
                    uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
                    process_pair_ycbcr17(p_uv, ya.b[k], ya.b[k + 1u], cb_w, cr_w,
                                         cb_w >= cr_w, d0a, d1a, ya.b + k, ca);
                    process_pair_ycbcr17(p_uv, yb.b[k], yb.b[k + 1u], cb_w, cr_w,
                                         cb_w >= cr_w, d0b, d1b, yb.b + k, cb2);
                }
                cb.b[k]      = (int8_t)(((int32_t)ca[0] + (int32_t)cb2[0]) >> 1);
                cb.b[k + 1u] = (int8_t)(((int32_t)ca[1] + (int32_t)cb2[1]) >> 1);
            }
            y0w[0] = ya.u[0]; y0w[1] = ya.u[1];
            y1w[0] = yb.u[0]; y1w[1] = yb.u[1];
            cw[0]  = cb.u[0]; cw[1]  = cb.u[1];
        }
        for (; x < w; x += 2u) {
            uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
            uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
            int8_t ca[2], cb2[2];
            if (is33) {
                const uint32_t *p_uv = s_lut_buf->ycbcr + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
                uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
                uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
                process_pair_ycbcr33(p_uv, y0_row[x], y0_row[x + 1u], cb_w, cr_w,
                                     cb_w >= cr_w, d0a, d1a, y0_row + x, ca);
                process_pair_ycbcr33(p_uv, y1_row[x], y1_row[x + 1u], cb_w, cr_w,
                                     cb_w >= cr_w, d0b, d1b, y1_row + x, cb2);
            } else {
                const uint32_t *p_uv = s_lut_buf->ycbcr + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
                uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
                uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
                process_pair_ycbcr17(p_uv, y0_row[x], y0_row[x + 1u], cb_w, cr_w,
                                     cb_w >= cr_w, d0a, d1a, y0_row + x, ca);
                process_pair_ycbcr17(p_uv, y1_row[x], y1_row[x + 1u], cb_w, cr_w,
                                     cb_w >= cr_w, d0b, d1b, y1_row + x, cb2);
            }
            c_row[x]      = (int8_t)(((int32_t)ca[0] + (int32_t)cb2[0]) >> 1);
            c_row[x + 1u] = (int8_t)(((int32_t)ca[1] + (int32_t)cb2[1]) >> 1);
        }

        if (y_cached) {
            s_api->dcache_clean(y0_va, span);
            s_api->dcache_clean(y1_va, span);
        }
        if (c_cached) s_api->dcache_clean(cr_va, span);
    }
}

/* ============================================================================
 * Retro 35mm Film Camera Quartz Red Date/Time Stamp (Pure Integer SDF + Glow)
 * ============================================================================ */

typedef struct {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  min;
    uint8_t  sec;
} S5ClockTime;

/* Read verified DC-S5 V2.9 live camera clock RAM struct (0x08AA047A, 2B-aligned).
 * Uses byte-wise double-read consistency loop (alignment-safe under -mno-unaligned-access). */
static void read_camera_clock(S5ClockTime *out) {
    const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)ADDR_LIVE_CLOCK;
    uint8_t a[7], b[7];
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        for (uint32_t i = 0u; i < 7u; ++i) a[i] = p[i];
        __asm__ volatile("dmb sy" ::: "memory");
        for (uint32_t i = 0u; i < 7u; ++i) b[i] = p[i];
        int same = 1;
        for (uint32_t i = 0u; i < 7u; ++i) {
            if (a[i] != b[i]) { same = 0; break; }
        }
        if (same) break;
    }
    uint16_t yr = (uint16_t)((uint16_t)a[0] | ((uint16_t)a[1] << 8));
    if (yr >= 2000u && yr <= 2099u &&
        a[2] >= 1u && a[2] <= 12u &&
        a[3] >= 1u && a[3] <= 31u &&
        a[4] <= 23u && a[5] <= 59u && a[6] <= 59u) {
        out->year  = yr;
        out->month = a[2];
        out->day   = a[3];
        out->hour  = a[4];
        out->min   = a[5];
        out->sec   = a[6];
    } else {
        out->year  = 2026u;
        out->month = 1u;
        out->day   = 19u;
        out->hour  = 21u;
        out->min   = 34u;
        out->sec   = 0u;
    }
}

static void stamp_put_ch(char *out, uint32_t *pos, uint32_t cap, char c) {
    if (*pos + 1u < cap) {
        out[*pos] = c;
        (*pos)++;
        out[*pos] = '\0';
    }
}

static void stamp_put2(char *out, uint32_t *pos, uint32_t cap, uint32_t v, char pad) {
    uint32_t tens = (v / 10u) % 10u;
    uint32_t ones = v % 10u;
    if (tens == 0u && pad != '0') {
        if (pad != '\0')
            stamp_put_ch(out, pos, cap, pad);
    } else {
        stamp_put_ch(out, pos, cap, (char)('0' + tens));
    }
    stamp_put_ch(out, pos, cap, (char)('0' + ones));
}

static uint32_t format_stamp_text(int32_t fmt, const S5ClockTime *t, char *out, uint32_t cap) {
    uint32_t pos = 0u;
    if (cap == 0u) return 0u;
    out[0] = '\0';
    uint32_t yy = (uint32_t)(t->year % 100u);
    switch (fmt) {
    case 1: /* '26  1 19  (Classic 35mm Contax/Ricoh quartz date back) */
        stamp_put_ch(out, &pos, cap, '\'');
        stamp_put2(out, &pos, cap, yy, '0');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->month, ' ');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->day, ' ');
        break;
    case 2: /* 1 19 '26  (US M D 'YY) */
        stamp_put2(out, &pos, cap, t->month, '\0');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->day, ' ');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put_ch(out, &pos, cap, '\'');
        stamp_put2(out, &pos, cap, yy, '0');
        break;
    case 3: /* 19 21:34  (Day + 24h Time) */
        stamp_put2(out, &pos, cap, t->day, ' ');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->hour, '0');
        stamp_put_ch(out, &pos, cap, ':');
        stamp_put2(out, &pos, cap, t->min, '0');
        break;
    case 4: /* '26 01 19  (Zero-padded 'YY MM DD) */
        stamp_put_ch(out, &pos, cap, '\'');
        stamp_put2(out, &pos, cap, yy, '0');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->month, '0');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->day, '0');
        break;
    case 5: /* 2026.01.19 */
        stamp_put2(out, &pos, cap, (uint32_t)(t->year / 100u), '0');
        stamp_put2(out, &pos, cap, yy, '0');
        stamp_put_ch(out, &pos, cap, '.');
        stamp_put2(out, &pos, cap, t->month, '0');
        stamp_put_ch(out, &pos, cap, '.');
        stamp_put2(out, &pos, cap, t->day, '0');
        break;
    case 6: /* '26 1 19 21:34 */
        stamp_put_ch(out, &pos, cap, '\'');
        stamp_put2(out, &pos, cap, yy, '0');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->month, '\0');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->day, '\0');
        stamp_put_ch(out, &pos, cap, ' ');
        stamp_put2(out, &pos, cap, t->hour, '0');
        stamp_put_ch(out, &pos, cap, ':');
        stamp_put2(out, &pos, cap, t->min, '0');
        break;
    default:
        break;
    }
    return pos;
}

/* Classic 7-segment LED bitmasks: bit0=a(top), 1=b(tr), 2=c(br), 3=d(bot), 4=e(bl), 5=f(tl), 6=g(mid) */
static const uint8_t SEG7_MASK[10] = {
    0x3Fu, /* 0 */
    0x06u, /* 1 (b+c right-aligned, authentic quartz LCD/LED spacing) */
    0x5Bu, /* 2 */
    0x4Fu, /* 3 */
    0x66u, /* 4 */
    0x6Du, /* 5 */
    0x7Du, /* 6 */
    0x07u, /* 7 */
    0x7Fu, /* 8 */
    0x6Fu  /* 9 */
};

static uint32_t glyph_advance_256(char ch) {
    if (ch >= '0' && ch <= '9') return 188u;
    if (ch == '\'')             return 96u;
    if (ch == ':')              return 104u;
    if (ch == '.')              return 96u;
    if (ch == ' ')              return 196u;
    return 120u;
}

typedef struct {
    int16_t gx0;
    int16_t gx1;
    int16_t gy0;
    int16_t gy1;
} S5StampSeg;

#define STAMP_TILE_W       256u
#define STAMP_R_HALO       64u

/* Static .bss stroke & 16B-aligned L1-resident tile exposure accumulators (2,816 B, zero stack!) */
static S5StampSeg s_stamp_segs[96];
static uint16_t   s_stamp_ec[2][STAMP_TILE_W] __attribute__((aligned(16)));
static uint16_t   s_stamp_eh[2][STAMP_TILE_W] __attribute__((aligned(16)));

static uint32_t build_stamp_segs(const char *text, uint32_t len, uint32_t *out_adv256) {
    uint32_t n = 0u;
    int32_t off = 0;
    for (uint32_t i = 0u; i < len; ++i) {
        char ch = text[i];
        if (ch >= '0' && ch <= '9') {
            uint8_t m = SEG7_MASK[ch - '0'];
            #define EMIT_SEG(x0, x1, y0, y1) do { \
                if (n < 96u) { \
                    s_stamp_segs[n].gx0 = (int16_t)(off + (x0)); \
                    s_stamp_segs[n].gx1 = (int16_t)(off + (x1)); \
                    s_stamp_segs[n].gy0 = (int16_t)(y0); \
                    s_stamp_segs[n].gy1 = (int16_t)(y1); \
                    ++n; \
                } \
            } while (0)
            /* Sculpted 35mm quartz 7-segment LED mask: full-span outer horizontal bars (x=38..114)
             * yield smooth rounded outer corners without boxy step-notches at 24MP, while vertical
             * gaps (50..104 / 152..206) produce the authentic crimson mid-waist pinch on 1/0/8. */
            if (m & 0x01u) EMIT_SEG( 38, 114,  24,  24); /* a (top) */
            if (m & 0x02u) EMIT_SEG(130, 130,  50, 104); /* b (tr)  */
            if (m & 0x04u) EMIT_SEG(130, 130, 152, 206); /* c (br)  */
            if (m & 0x08u) EMIT_SEG( 38, 114, 232, 232); /* d (bot) */
            if (m & 0x10u) EMIT_SEG( 22,  22, 152, 206); /* e (bl)  */
            if (m & 0x20u) EMIT_SEG( 22,  22,  50, 104); /* f (tl)  */
            if (m & 0x40u) EMIT_SEG( 42, 110, 128, 128); /* g (mid) */
            #undef EMIT_SEG
        } else if (ch == '\'') {
            if (n < 96u) {
                s_stamp_segs[n].gx0 = (int16_t)(off + 34);
                s_stamp_segs[n].gx1 = (int16_t)(off + 34);
                s_stamp_segs[n].gy0 = 0;
                s_stamp_segs[n].gy1 = 26;
                ++n;
            }
        } else if (ch == ':') {
            if (n + 1u < 96u) {
                s_stamp_segs[n].gx0 = (int16_t)(off + 50);
                s_stamp_segs[n].gx1 = (int16_t)(off + 50);
                s_stamp_segs[n].gy0 = 84;
                s_stamp_segs[n].gy1 = 84;
                ++n;
                s_stamp_segs[n].gx0 = (int16_t)(off + 50);
                s_stamp_segs[n].gx1 = (int16_t)(off + 50);
                s_stamp_segs[n].gy0 = 172;
                s_stamp_segs[n].gy1 = 172;
                ++n;
            }
        } else if (ch == '.') {
            if (n < 96u) {
                s_stamp_segs[n].gx0 = (int16_t)(off + 50);
                s_stamp_segs[n].gx1 = (int16_t)(off + 50);
                s_stamp_segs[n].gy0 = 224;
                s_stamp_segs[n].gy1 = 224;
                ++n;
            }
        }
        off += (int32_t)glyph_advance_256(ch);
    }
    *out_adv256 = (uint32_t)off;
    return n;
}

static inline void stamp_zero_tile_neon(uint16_t *ec_buf, uint16_t *eh_buf, uint32_t tw) {
    uint16x8_t vz = vdupq_n_u16(0u);
    for (uint32_t i = 0u; i < tw; i += 8u) {
        vst1q_u16(ec_buf + i, vz);
        vst1q_u16(eh_buf + i, vz);
    }
}

/* 100% ARMv7-A NEON 8-pixel optical PSF exposure accumulator (ZERO LUTs, ZERO scalar tail):
 *   Core PSF: ((clamp(1023 - d2, 0..1023) >> 2)^3) >> 16  (matches exp(-(d/16.5)^2.25) within ~1%)
 *   Halo PSF: ((clamp(4095 - d2, 0..4095) >> 4)^3) >> 16  (matches exp(-d2/(2*24.5^2)) within ~2%)
 * Lazily zeroes the 16B-aligned L1 tile buffers on first overlapping segment; returns 1 if hit. */
__attribute__((optimize("O3", "no-tree-loop-distribute-patterns")))
static int stamp_accum_tile_row_neon(uint32_t n_segs, int32_t gy, int32_t shear_q16,
                                     uint32_t ox, uint32_t dh, uint32_t step_x_q16,
                                     uint32_t tx0, uint32_t tx1,
                                     uint16_t *ec_buf, uint16_t *eh_buf) {
    uint32_t tw = tx1 - tx0;
    int32_t shear = shear_q16 >> 16;
    int dirty = 0;

    const int16x8_t vzero_s16 = vdupq_n_s16(0);
    const int16x8_t v64_s16   = vdupq_n_s16(64);
    const int16x8_t v1023_s16 = vdupq_n_s16(1023);
    const int16x8_t v4095_s16 = vdupq_n_s16(4095);
    const int32_t   st        = (int32_t)step_x_q16;
    const int32x4_t vstep8    = vdupq_n_s32(st * 8);

    for (uint32_t si = 0u; si < n_segs; ++si) {
        const S5StampSeg *s = &s_stamp_segs[si];
        int32_t dy = (gy < s->gy0) ? (s->gy0 - gy) : ((gy > s->gy1) ? (gy - s->gy1) : 0);
        if ((uint32_t)dy >= STAMP_R_HALO) continue;

        int32_t sx0 = (int32_t)s->gx0 + shear - (int32_t)STAMP_R_HALO;
        int32_t sx1 = (int32_t)s->gx1 + shear + (int32_t)STAMP_R_HALO;
        int32_t px0 = (int32_t)ox + ((sx0 * (int32_t)dh) >> 8) - 2;
        int32_t px1 = (int32_t)ox + (((sx1 * (int32_t)dh) + 255) >> 8) + 2;
        if (px0 < (int32_t)tx0) px0 = (int32_t)tx0;
        if (px1 > (int32_t)tx1) px1 = (int32_t)tx1;
        if (px0 >= px1) continue;

        if (!dirty) {
            stamp_zero_tile_neon(ec_buf, eh_buf, tw);
            dirty = 1;
        }

        uint32_t lx0 = ((uint32_t)px0 - tx0) & ~7u;
        uint32_t lx1 = (((uint32_t)px1 - tx0) + 7u) & ~7u;
        if (lx1 > tw) lx1 = tw;

        const int16x8_t vdy2  = vdupq_n_s16((int16_t)(dy * dy));
        const int16x8_t vsgx0 = vdupq_n_s16(s->gx0);
        const int16x8_t vsgx1 = vdupq_n_s16(s->gx1);

        int32_t g0 = ((int32_t)(tx0 + lx0) - (int32_t)ox) * st + (int32_t)(step_x_q16 >> 1) - shear_q16;
        int32x4_t vg_lo = vdupq_n_s32(g0);
        vg_lo = vsetq_lane_s32(g0 + st,     vg_lo, 1);
        vg_lo = vsetq_lane_s32(g0 + st * 2, vg_lo, 2);
        vg_lo = vsetq_lane_s32(g0 + st * 3, vg_lo, 3);
        int32x4_t vg_hi = vaddq_s32(vg_lo, vdupq_n_s32(st * 4));

        for (uint32_t lx = lx0; lx < lx1; lx += 8u) {
            int16x8_t vg = vcombine_s16(vshrn_n_s32(vg_lo, 16), vshrn_n_s32(vg_hi, 16));
            vg_lo = vaddq_s32(vg_lo, vstep8);
            vg_hi = vaddq_s32(vg_hi, vstep8);

            int16x8_t vdx = vmaxq_s16(vmaxq_s16(vsubq_s16(vsgx0, vg), vsubq_s16(vg, vsgx1)), vzero_s16);
            vdx = vminq_s16(vdx, v64_s16);
            int16x8_t vd2 = vmlaq_s16(vdy2, vdx, vdx);

            uint16x8_t vuc  = vshrq_n_u16(vreinterpretq_u16_s16(vmaxq_s16(vsubq_s16(v1023_s16, vd2), vzero_s16)), 2);
            uint16x8_t vuc2 = vshrq_n_u16(vmulq_u16(vuc, vuc), 8);
            uint16x8_t vuc3 = vshrq_n_u16(vmulq_u16(vuc2, vuc), 8);

            uint16x8_t vuh  = vshrq_n_u16(vreinterpretq_u16_s16(vmaxq_s16(vsubq_s16(v4095_s16, vd2), vzero_s16)), 4);
            uint16x8_t vuh2 = vshrq_n_u16(vmulq_u16(vuh, vuh), 8);
            uint16x8_t vuh3 = vshrq_n_u16(vmulq_u16(vuh2, vuh), 8);

            vst1q_u16(ec_buf + lx, vaddq_u16(vld1q_u16(ec_buf + lx), vuc3));
            vst1q_u16(eh_buf + lx, vaddq_u16(vld1q_u16(eh_buf + lx), vuh3));
        }
    }
    return dirty;
}

/* 100% ARMv7-A NEON 8-pixel photographic film H-D shoulder + BT.601 YCbCr<->RGB + Screen/DIR blend:
 *   - Evaluates 8 pixels simultaneously with ZERO LUT lookups and ZERO scalar branches.
 *   - Packs BT.601 coefficients into 3 D-registers (v*_lane_*) + vshl #6 for *64 to avoid spills.
 *   - Bit-exact pass-through on untouched lanes (ec|eh == 0) via hardware VBSL mask.
 *   - Returns 8 output Y bytes + 4 pairwise-summed Cb/Cr int16x4 lanes for 4:2:2 or 4:2:0 writeback. */
static inline void quartz_blend_8px_neon(uint8x8_t vy_orig, int8x8_t vcb_orig8, int8x8_t vcr_orig8,
                                         uint16x8_t vec, uint16x8_t veh,
                                         uint8x8_t *vy_out, int16x4_t *vcb_pair, int16x4_t *vcr_pair) {
    const uint16x8_t v255_u16 = vdupq_n_u16(255u);
    const uint16x8_t v256_u16 = vdupq_n_u16(256u);
    const int16x8_t  vzero_s  = vdupq_n_s16(0);
    const int16x8_t  v255_s   = vdupq_n_s16(255);

    static const int16_t  COEF_YUV[4] = { 180, 44, 92, 227 };
    static const int16_t  COEF_C[4]   = { -22, -42, -54, -10 };
    static const uint16_t COEF_Y[4]   = { 77u, 150u, 29u, 56u };
    const int16x4_t  vcyuv = vld1_s16(COEF_YUV);
    const int16x4_t  vcc   = vld1_s16(COEF_C);
    const uint16x4_t vcy   = vld1_u16(COEF_Y);

    /* 1. Film H-D shoulder emission curves (R saturates first; G/B steeper toe -> deep red halo!) */
    uint16x8_t ver  = vminq_u16(vaddq_u16(vec, vshrq_n_u16(veh, 2)), vdupq_n_u16(474u));
    uint16x8_t vxr  = vshrq_n_u16(vmulq_n_u16(ver, 138u), 8);
    uint16x8_t vtr  = vsubq_u16(v255_u16, vxr);
    uint16x8_t vtr2 = vshrq_n_u16(vmulq_u16(vtr, vtr), 8);
    uint16x8_t vtr4 = vshrq_n_u16(vmulq_u16(vtr2, vtr2), 8);
    uint16x8_t vemr = vshrq_n_u16(vmulq_n_u16(vsubq_u16(v255_u16, vtr4), 243u), 8);

    uint16x8_t veg  = vminq_u16(vaddq_u16(vec, vshrq_n_u16(veh, 4)), vdupq_n_u16(296u));
    uint16x8_t vsg  = vshrq_n_u16(vmulq_n_u16(veg, 220u), 8);
    uint16x8_t vsg2 = vshrq_n_u16(vmulq_u16(vsg, vsg), 8);
    uint16x8_t vig  = vsubq_u16(v255_u16, vsg2);
    uint16x8_t vemg = vshrq_n_u16(vmulq_n_u16(vsubq_u16(v255_u16, vshrq_n_u16(vmulq_u16(vig, vig), 8)), 49u), 8);

    uint16x8_t veb  = vminq_u16(vec, vdupq_n_u16(314u));
    uint16x8_t vsb  = vshrq_n_u16(vmulq_n_u16(veb, 208u), 8);
    uint16x8_t vsb2 = vshrq_n_u16(vmulq_u16(vsb, vsb), 8);
    uint16x8_t vsb3 = vshrq_n_u16(vmulq_u16(vsb2, vsb), 8);
    uint16x8_t vib  = vsubq_u16(v255_u16, vsb3);
    uint16x8_t vemb = vshrq_n_u16(vmulq_n_u16(vsubq_u16(v255_u16, vshrq_n_u16(vmulq_u16(vib, vib), 8)), 26u), 8);

    /* 2. Fast Q7 BT.601 YCbCr -> RGB (100% int16x8_t, zero 32-bit widening!) */
    int16x8_t vy_s  = vreinterpretq_s16_u16(vmovl_u8(vy_orig));
    int16x8_t vcb_s = vmovl_s8(vcb_orig8);
    int16x8_t vcr_s = vmovl_s8(vcr_orig8);

    int16x8_t vr_s = vaddq_s16(vy_s, vrshrq_n_s16(vmulq_lane_s16(vcr_s, vcyuv, 0), 7));
    int16x8_t vg_s = vsubq_s16(vy_s, vrshrq_n_s16(vmlaq_lane_s16(vmulq_lane_s16(vcb_s, vcyuv, 1), vcr_s, vcyuv, 2), 7));
    int16x8_t vb_s = vaddq_s16(vy_s, vrshrq_n_s16(vmulq_lane_s16(vcb_s, vcyuv, 3), 7));

    uint16x8_t vr = vreinterpretq_u16_s16(vminq_s16(vmaxq_s16(vr_s, vzero_s), v255_s));
    uint16x8_t vg = vreinterpretq_u16_s16(vminq_s16(vmaxq_s16(vg_s, vzero_s), v255_s));
    uint16x8_t vb = vreinterpretq_u16_s16(vminq_s16(vmaxq_s16(vb_s, vzero_s), v255_s));

    /* 3. Photographic Screen blend + gentle DIR red-layer dye suppression on G/B (56/256) */
    uint16x8_t vatt = vsubq_u16(v256_u16, vshrq_n_u16(vmulq_lane_u16(vemr, vcy, 3), 8));
    uint16x8_t vga  = vshrq_n_u16(vmulq_u16(vg, vatt), 8);
    uint16x8_t vba  = vshrq_n_u16(vmulq_u16(vb, vatt), 8);

    uint16x8_t vnr = vaddq_u16(vr,  vshrq_n_u16(vmulq_u16(vsubq_u16(v255_u16, vr),  vemr), 8));
    uint16x8_t vng = vaddq_u16(vga, vshrq_n_u16(vmulq_u16(vsubq_u16(v255_u16, vga), vemg), 8));
    uint16x8_t vnb = vaddq_u16(vba, vshrq_n_u16(vmulq_u16(vsubq_u16(v255_u16, vba), vemb), 8));

    /* 4. Fast Q7/Q8 BT.601 RGB -> YCbCr (exact neutral gray Cb=Cr=0, *64 via shift!) */
    uint16x8_t vy_sum = vmlaq_lane_u16(vmlaq_lane_u16(vmulq_lane_u16(vnr, vcy, 0), vng, vcy, 1), vnb, vcy, 2);
    uint8x8_t  vy_new = vqrshrn_n_u16(vy_sum, 8);

    int16x8_t nr_s = vreinterpretq_s16_u16(vnr);
    int16x8_t ng_s = vreinterpretq_s16_u16(vng);
    int16x8_t nb_s = vreinterpretq_s16_u16(vnb);
    int16x8_t vcb_sum = vmlaq_lane_s16(vmlaq_lane_s16(vshlq_n_s16(nb_s, 6), nr_s, vcc, 0), ng_s, vcc, 1);
    int16x8_t vcr_sum = vmlaq_lane_s16(vmlaq_lane_s16(vshlq_n_s16(nr_s, 6), ng_s, vcc, 2), nb_s, vcc, 3);
    int8x8_t  vcb_new = vqrshrn_n_s16(vcb_sum, 7);
    int8x8_t  vcr_new = vqrshrn_n_s16(vcr_sum, 7);

    /* 5. Bit-exact pass-through on untouched pixels & hardware pairwise chroma sum */
    uint16x8_t vor   = vorrq_u16(vec, veh);
    uint8x8_t  vmask = vmovn_u16(vtstq_u16(vor, vor));
    *vy_out   = vbsl_u8(vmask, vy_new, vy_orig);
    *vcb_pair = vpaddl_s8(vbsl_s8(vmask, vcb_new, vcb_orig8));
    *vcr_pair = vpaddl_s8(vbsl_s8(vmask, vcr_new, vcr_orig8));
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), noinline))
static void apply_quartz_date_stamp(uint32_t y_va, uint32_t c_va,
                                    uint32_t w, uint32_t h,
                                    uint32_t ys, uint32_t cs,
                                    uint32_t fmt_48, int y_cached, int c_cached,
                                    int need_inv) {
    S5ClockTime clk;
    read_camera_clock(&clk);
    char text[20];
    uint32_t len = format_stamp_text(s_stamp_fmt, &clk, text, (uint32_t)sizeof(text));
    if (len == 0u || len > 18u)
        return;

    uint32_t total_adv256 = 0u;
    uint32_t n_segs = build_stamp_segs(text, len, &total_adv256);
    if (n_segs == 0u)
        return;

    /* Reference-calibrated 35mm quartz digit height: Small=2.5%, Medium=3.2% (exact match), Large=4.2% of H */
    static const uint32_t SIZE_PM[3] = { 25u, 32u, 42u };
    uint32_t sz_idx = (s_stamp_size >= 0 && s_stamp_size <= 2) ? (uint32_t)s_stamp_size : 1u;
    uint32_t dh = (h * SIZE_PM[sz_idx]) / 1000u;
    if (dh < 20u)  dh = 20u;
    if (dh > 320u) dh = 320u;

    /* Trim trailing inter-digit kerning on the rightmost character */
    if (total_adv256 > 40u) total_adv256 -= 40u;

    uint32_t text_w   = (total_adv256 * dh + 128u) >> 8;
    uint32_t pad_px   = ((STAMP_R_HALO * dh) >> 8) + 4u;
    /* Authentic 35mm film-gate margins expressed relative to frame height H:
     * On 3:2 (6000x4000 / 1024x682): margin_r = 32.2%*H = 21.5%*W, margin_b = 8.7%*H!
     * Automatically stays proportional on 16:9 / 4:3 and clamps gracefully on narrow/portrait frames. */
    uint32_t margin_r = (h * 322u) / 1000u;
    uint32_t margin_b = (h * 87u)  / 1000u;
    if (text_w + pad_px * 2u + 16u >= w) return;
    if (dh + margin_b + pad_px * 2u + 8u >= h) return;
    uint32_t max_mr = w - text_w - pad_px * 2u - 16u;
    if (margin_r > max_mr) {
        uint32_t fallback_mr = w / 12u;
        margin_r = (fallback_mr < max_mr) ? fallback_mr : max_mr;
    }

    uint32_t ox = w - margin_r - text_w;
    uint32_t oy = h - margin_b - dh;

    uint32_t bx0 = (ox > pad_px) ? (ox - pad_px) : 0u;
    uint32_t bx1 = ox + text_w + pad_px + 2u;
    uint32_t by0 = (oy > pad_px) ? (oy - pad_px) : 0u;
    uint32_t by1 = oy + dh + pad_px + 2u;
    /* Align horizontal bounds to 8px NEON vectors (zero scalar tail loops!) */
    bx0 &= ~7u;
    bx1 = (bx1 + 7u) & ~7u;
    if (bx1 > w) bx1 = w & ~7u;
    by0 &= ~1u;
    by1 = (by1 + 1u) & ~1u;
    if (by1 > h) by1 = h & ~1u;
    if (bx0 >= bx1 || by0 >= by1) return;

    /* Fixed-point X reciprocal (Q16): eliminates ALL inner-loop integer divisions! */
    uint32_t step_x_q16 = (256u << 16) / dh;

    /* Cache-line aligned horizontal span for fast inline per-row D-Cache sync */
    uint32_t ca_off  = bx0 & ~31u;
    uint32_t ca_end  = (bx1 + 31u) & ~31u;
    uint32_t ca_span = ca_end - ca_off;

    if (fmt_48 != 0u) {
        /* NV16 4:2:2: 100% 8-pixel NEON PSF accumulation + 8-pixel NEON film Screen composite */
        for (uint32_t y = by0; y < by1; ++y) {
            int32_t gy        = (((int32_t)y - (int32_t)oy) * 2 + 1) * 128 / (int32_t)dh;
            int32_t shear_q16 = ((256 - gy) * 14) << 8;
            uint32_t y_row_va = y_va + y * ys;
            uint32_t c_row_va = c_va + y * cs;
            uint8_t *y_row    = (uint8_t *)(uintptr_t)y_row_va;
            int8_t  *c_row    = (int8_t  *)(uintptr_t)c_row_va;
            int row_dirty     = 0;

            for (uint32_t tx0 = bx0; tx0 < bx1; tx0 += STAMP_TILE_W) {
                uint32_t tx1 = tx0 + STAMP_TILE_W;
                if (tx1 > bx1) tx1 = bx1;
                if (!stamp_accum_tile_row_neon(n_segs, gy, shear_q16, ox, dh, step_x_q16,
                                               tx0, tx1, s_stamp_ec[0], s_stamp_eh[0]))
                    continue;

                if (!row_dirty) {
                    if (need_inv) {
                        if (y_cached) dcache_clean_inv_span(y_row_va + ca_off, ca_span);
                        if (c_cached) dcache_clean_inv_span(c_row_va + ca_off, ca_span);
                        if (y_cached || c_cached) __asm__ volatile("dsb sy" ::: "memory");
                    }
                    row_dirty = 1;
                }

                uint32_t tw = tx1 - tx0;
                for (uint32_t lx = 0u; lx < tw; lx += 8u) {
                    uint16x8_t vec = vld1q_u16(s_stamp_ec[0] + lx);
                    uint16x8_t veh = vld1q_u16(s_stamp_eh[0] + lx);
                    uint16x8_t vor = vorrq_u16(vec, veh);
                    uint32x2_t v32 = vorr_u32(vreinterpret_u32_u16(vget_low_u16(vor)),
                                              vreinterpret_u32_u16(vget_high_u16(vor)));
                    if ((vget_lane_u32(v32, 0) | vget_lane_u32(v32, 1)) == 0u) continue;

                    uint32_t x = tx0 + lx;
                    int8x8_t vc8 = vld1_s8(c_row + x);
                    int8x8x2_t vuzp = vuzp_s8(vc8, vc8);
                    int8x8_t vcb8 = vzip_s8(vuzp.val[0], vuzp.val[0]).val[0];
                    int8x8_t vcr8 = vzip_s8(vuzp.val[1], vuzp.val[1]).val[0];

                    uint8x8_t vy_out;
                    int16x4_t vcb_p, vcr_p;
                    quartz_blend_8px_neon(vld1_u8(y_row + x), vcb8, vcr8, vec, veh,
                                          &vy_out, &vcb_p, &vcr_p);
                    vst1_u8(y_row + x, vy_out);

                    int16x4_t vcb_h = vshr_n_s16(vcb_p, 1);
                    int16x4_t vcr_h = vshr_n_s16(vcr_p, 1);
                    int8x8_t  vcb4  = vmovn_s16(vcombine_s16(vcb_h, vcb_h));
                    int8x8_t  vcr4  = vmovn_s16(vcombine_s16(vcr_h, vcr_h));
                    vst1_s8(c_row + x, vzip_s8(vcb4, vcr4).val[0]);
                }
            }
            if (row_dirty) {
                if (y_cached) dcache_clean_span(y_row_va + ca_off, ca_span);
                if (c_cached) dcache_clean_span(c_row_va + ca_off, ca_span);
            }
        }
    } else {
        /* NV12 4:2:0: 100% 8x2-pixel NEON PSF accumulation + 8x2-pixel NEON film composite */
        for (uint32_t y = by0; y < by1; y += 2u) {
            int32_t gy0        = (((int32_t)y - (int32_t)oy) * 2 + 1) * 128 / (int32_t)dh;
            int32_t gy1        = (((int32_t)(y + 1u) - (int32_t)oy) * 2 + 1) * 128 / (int32_t)dh;
            int32_t shear0_q16 = ((256 - gy0) * 14) << 8;
            int32_t shear1_q16 = ((256 - gy1) * 14) << 8;
            uint32_t y0_va     = y_va + y * ys;
            uint32_t y1_va     = y0_va + ys;
            uint32_t cr_va     = c_va + (y >> 1) * cs;
            uint8_t *y0_row    = (uint8_t *)(uintptr_t)y0_va;
            uint8_t *y1_row    = (uint8_t *)(uintptr_t)y1_va;
            int8_t  *c_row     = (int8_t  *)(uintptr_t)cr_va;
            int row_dirty      = 0;

            for (uint32_t tx0 = bx0; tx0 < bx1; tx0 += STAMP_TILE_W) {
                uint32_t tx1 = tx0 + STAMP_TILE_W;
                if (tx1 > bx1) tx1 = bx1;
                uint32_t tw = tx1 - tx0;
                int d0 = stamp_accum_tile_row_neon(n_segs, gy0, shear0_q16, ox, dh, step_x_q16,
                                                   tx0, tx1, s_stamp_ec[0], s_stamp_eh[0]);
                int d1 = stamp_accum_tile_row_neon(n_segs, gy1, shear1_q16, ox, dh, step_x_q16,
                                                   tx0, tx1, s_stamp_ec[1], s_stamp_eh[1]);
                if (!d0 && !d1) continue;
                if (!d0) stamp_zero_tile_neon(s_stamp_ec[0], s_stamp_eh[0], tw);
                if (!d1) stamp_zero_tile_neon(s_stamp_ec[1], s_stamp_eh[1], tw);

                if (!row_dirty) {
                    if (need_inv) {
                        if (y_cached) {
                            dcache_clean_inv_span(y0_va + ca_off, ca_span);
                            dcache_clean_inv_span(y1_va + ca_off, ca_span);
                        }
                        if (c_cached) dcache_clean_inv_span(cr_va + ca_off, ca_span);
                        if (y_cached || c_cached) __asm__ volatile("dsb sy" ::: "memory");
                    }
                    row_dirty = 1;
                }

                for (uint32_t lx = 0u; lx < tw; lx += 8u) {
                    uint16x8_t vec0 = vld1q_u16(s_stamp_ec[0] + lx);
                    uint16x8_t veh0 = vld1q_u16(s_stamp_eh[0] + lx);
                    uint16x8_t vec1 = vld1q_u16(s_stamp_ec[1] + lx);
                    uint16x8_t veh1 = vld1q_u16(s_stamp_eh[1] + lx);
                    uint16x8_t vor  = vorrq_u16(vorrq_u16(vec0, veh0), vorrq_u16(vec1, veh1));
                    uint32x2_t v32  = vorr_u32(vreinterpret_u32_u16(vget_low_u16(vor)),
                                               vreinterpret_u32_u16(vget_high_u16(vor)));
                    if ((vget_lane_u32(v32, 0) | vget_lane_u32(v32, 1)) == 0u) continue;

                    uint32_t x = tx0 + lx;
                    int8x8_t vc8 = vld1_s8(c_row + x);
                    int8x8x2_t vuzp = vuzp_s8(vc8, vc8);
                    int8x8_t vcb8 = vzip_s8(vuzp.val[0], vuzp.val[0]).val[0];
                    int8x8_t vcr8 = vzip_s8(vuzp.val[1], vuzp.val[1]).val[0];

                    uint8x8_t vy0_out, vy1_out;
                    int16x4_t vcb0_p, vcr0_p, vcb1_p, vcr1_p;
                    quartz_blend_8px_neon(vld1_u8(y0_row + x), vcb8, vcr8, vec0, veh0,
                                          &vy0_out, &vcb0_p, &vcr0_p);
                    quartz_blend_8px_neon(vld1_u8(y1_row + x), vcb8, vcr8, vec1, veh1,
                                          &vy1_out, &vcb1_p, &vcr1_p);
                    vst1_u8(y0_row + x, vy0_out);
                    vst1_u8(y1_row + x, vy1_out);

                    int16x4_t vcb_q = vrshr_n_s16(vadd_s16(vcb0_p, vcb1_p), 2);
                    int16x4_t vcr_q = vrshr_n_s16(vadd_s16(vcr0_p, vcr1_p), 2);
                    int8x8_t  vcb4  = vmovn_s16(vcombine_s16(vcb_q, vcb_q));
                    int8x8_t  vcr4  = vmovn_s16(vcombine_s16(vcr_q, vcr_q));
                    vst1_s8(c_row + x, vzip_s8(vcb4, vcr4).val[0]);
                }
            }
            if (row_dirty) {
                if (y_cached) {
                    dcache_clean_span(y0_va + ca_off, ca_span);
                    dcache_clean_span(y1_va + ca_off, ca_span);
                }
                if (c_cached) dcache_clean_span(cr_va + ca_off, ca_span);
            }
        }
    }
}

static void lut17_on_photo_pass(void *ctx, S5PhotoPass *pass) {
    (void)ctx;
    if (!pass)
        return;

    if (pass->site == 'A') s_calls_a++;
    else                   s_calls_b++;

    uint32_t slot = s_diag_wr % DIAG_RING_MAX;
    Lut17DiagRec *rec = &s_diag_ring[slot];
    rec->site     = pass->site;
    rec->ch       = pass->ch;
    rec->status   = 0u;
    rec->fmt_48   = pass->is_nv16;
    rec->w        = (uint16_t)pass->w;
    rec->h        = (uint16_t)pass->h;
    rec->ys       = (uint16_t)pass->y_stride;
    rec->cs       = (uint16_t)pass->c_stride;
    rec->y_addr   = pass->y_phys;
    rec->c_addr   = pass->c_phys;
    rec->y_va     = pass->y_va;
    rec->packed   = 0u;
    rec->fmt_44   = 0u;
    rec->grid     = 0u;
    rec->cached   = (uint8_t)((pass->y_cached ? 1u : 0u) | (pass->c_cached ? 2u : 0u));
    rec->y_sample = 0u;
    rec->c_sample = 0u;
    rec->dt_ms    = 0u;

    int do_stamp = (s_stamp_fmt > 0);
    int do_lut   = (s_enabled && s_lut_ready && s_lut_buf != 0 && s_strength > 0);
    if (!s5_photo_style_matches_lut(pass->photo_style, s_all_styles))
        do_lut = 0;

    if (pass->decimated && !do_lut) {
        rec->status = 7u;
        s_last_skip = 7u;
        s_diag_wr++;
        return;
    }

    if (!do_lut && !do_stamp) {
        if (pass->set_exif)
            pass->set_exif(pass, 0);
        uint8_t st = (!s_enabled || !s_lut_ready || s_strength <= 0) ? 1u : 2u;
        rec->status = st;
        s_last_skip = (uint32_t)st;
        s_diag_wr++;
        return;
    }

    /* Capture first 4 raw Y & C bytes (invalidate 1 line first if cached) */
    s5_cdu_row_inv(s_api, pass->y_va, pass->c_va, 32u, pass->y_cached, pass->c_cached);
    rec->y_sample = *(const volatile uint32_t *)(uintptr_t)pass->y_va;
    rec->c_sample = *(const volatile uint32_t *)(uintptr_t)pass->c_va;

    /* Start s5_prof.h hardware profiling session (1ms RTOS tick @ 0x08AB6394 + PMCCNTR + MMU PAR) */
    static const char *const PROF_NAMES[PROF_PH_CNT] = { "inv", "pix", "cln", "wait", "stmp" };
    s5_prof_begin(&s_cur_prof, PROF_NAMES, (uint8_t)PROF_PH_CNT, pass->w, pass->h,
                  pass->y_va, s_lut_buf ? (uint32_t)(uintptr_t)s_lut_buf->ycbcr : 0u);
    s_cur_prof.unit_phase_idx = PROF_PH_PIX;
    s_cur_prof.flags          = rec->cached;

    /* Apply NEON SIMD 17^3/33^3 Direct-YCbCr tetrahedral LUT (+ optional 3-core SMP & 2x2 Bayer) */
    if (do_lut) {
        rec->grid = s_lut_grid;
        int use_dith = (s_dither != 0);
        if (pass->is_nv16) {
            for (uint32_t si = 0u; si < pass->slice_count; ++si) {
                const S5PhotoSlice *sl = &pass->slices[si];
                apply_lut17_nv16(sl->y_va, sl->c_va, pass->w, sl->h, sl->ys, sl->cs,
                                 pass->y_cached, pass->c_cached, use_dith,
                                 sl->dith_mul, sl->dith_add, &s_cur_prof);
            }
        } else {
            const S5PhotoSlice *sl = &pass->slices[0];
            uint32_t tc0 = s5_prof_cyc();
            apply_lut17_nv12(sl->y_va, sl->c_va, pass->w, sl->h, sl->ys, sl->cs,
                             pass->y_cached, pass->c_cached, use_dith);
            s5_prof_add_cyc(&s_cur_prof, PROF_PH_PIX, s5_prof_cyc() - tc0);
        }
    }

    /* Apply Retro 35mm Film Camera Quartz Red Date Stamp AFTER LUT (never on decimated est view) */
    if (do_stamp && !pass->decimated) {
        uint32_t ts0 = s5_prof_cyc();
        apply_quartz_date_stamp(pass->y_va, pass->c_va, pass->w, pass->h,
                                pass->y_stride, pass->c_stride,
                                pass->is_nv16 ? 1u : 0u, pass->y_cached, pass->c_cached,
                                (!do_lut || pass->skip_step > 1u));
        s5_prof_add_cyc(&s_cur_prof, PROF_PH_STMP, s5_prof_cyc() - ts0);
    }

    s5_prof_end(&s_cur_prof);
    rec->dt_ms = s_cur_prof.dt_ms;

    /* Preserve the largest still frame (e.g. 6000x4000) so smaller previews (1920x1280) never clobber it */
    if (!pass->decimated &&
        (s_prof.dim_w == 0u || (pass->w * pass->h) >= (s_prof.dim_w * s_prof.dim_h)))
        s5_prof_copy(&s_prof, &s_cur_prof);

    rec->status = (pass->action == S5_PHOTO_ACT_BAKE_REMAINDER) ? 6u : 0u;
    s_diag_wr++;

    if (!pass->decimated)
        s_jpg_hits++;
    s_last_skip = 0u;
    s_last_w    = pass->w;
    s_last_h    = pass->h;

    if (pass->set_exif) {
        char exif_note[S5_PHOTO_EXIF_NOTE_MAX];
        lut17_format_exif_note(do_lut, do_stamp, exif_note, sizeof(exif_note));
        pass->set_exif(pass, exif_note);
    }

    pass->modified        = 1u;
    pass->touched_partial = do_lut ? 0u : 1u;
}

/* Hot-unload & warm-reboot cleanup: detach Photo effect (drains CDU & drops DAG refcount) ->
 * shutdown SMP workers -> restore LV Slot 1 -> free heap */
static void lut17_on_deinit(void) {
    s_enabled = 0;
    s_lv_sync = 0;
    s_picker_open = 0u;
    s_hud_h = S5_UI_INVALID_HANDLE;
    if (s_api && s_api->struct_size >=
        (uint32_t)(offsetof(S5CoreApi, fn2_unregister) + sizeof(s_api->fn2_unregister)) &&
        s_api->fn2_unregister)
        (void)s_api->fn2_unregister(S5_FN2_OWNER_LUT);
    s5_dmb_sy();

    if (s_act_h != S5_KEY_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_unregister_action) + sizeof(s_api->key_unregister_action)) &&
        s_api->key_unregister_action) {
        (void)s_api->key_unregister_action(s_act_h);
        s_act_h = S5_KEY_INVALID_HANDLE;
    }

    if (s_key_h != S5_KEY_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_unregister) + sizeof(s_api->key_unregister)) &&
        s_api->key_unregister) {
        (void)s_api->key_unregister(s_key_h);
        s_key_h = S5_KEY_INVALID_HANDLE;
    }

    /* 1. Detach from Core Photo Pipeline Service (drains any in-flight CDU pass under Core lock) */
    if (s_photo_h != S5_PHOTO_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, photo_unregister) + sizeof(s_api->photo_unregister)) &&
        s_api->photo_unregister) {
        (void)s_api->photo_unregister(s_photo_h);
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
    }

    /* 2. Shut down SMP worker tasks cleanly before our code/stack memory is zeroed */
    s5_smp_pool_shutdown(&s_smp, s_api);

    /* 3. Restore stock Live View ISP 0xBEEF pointer if previously redirected to s_beef_act */
    sync_liveview_isp();

    /* 4. Release managed DRAM LUT buffer cleanly */
    if (s_lut_buf && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, heap_free) + sizeof(s_api->heap_free)) &&
        s_api->heap_free) {
        s_api->heap_free(s_lut_buf);
        s_lut_buf = 0;
    }
    s_lut_ready = 0u;
}

/* Live View / Playback 3D-LUT hooks inside 0x066AE6EC (via common/s5_lv_lut.h) */
static int lut17_lv_hlg_gate(uint32_t style) {
    return s5_lv_lut_on_hlg_gate(&s_lv, style, lv_lut_should_enable(style), s_next_hlg);
}

static int lut17_lv_style_gate(uint32_t style) {
    return s5_lv_lut_on_style_gate(&s_lv, style, lv_lut_should_enable(style), s_next_style);
}

static void lut17_lv_lut_apply_hook(uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en) {
    uint32_t style = s5_lv_read_photo_style(&s_lv);
    int suppress_pb = (s_enabled && s_lut_ready && s_strength > 0);
    s5_lv_lut_on_apply(&s_lv, slot, lcd_en, hdmi_en,
                       lv_lut_should_enable(style), suppress_pb, s_next_lv_apply);
}

/* Safe manual diagnostic log writer (strict FAT32 8.3: A:\LUT17.LOG, B:\ fallback).
 * NEVER called inside eglSwapBuffers / format_status! Only via explicit button click. */
static int flush_diag_log(void) {
    if (!s_api)
        return -1;
    uint32_t pos = 0u;
    const uint32_t cap = (uint32_t)sizeof(s_log_buf);
    uint32_t dag_ref = 0u;
    uint32_t dag_hits = (s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, photo_get_dag_stats) + sizeof(s_api->photo_get_dag_stats)) &&
                         s_api->photo_get_dag_stats)
                        ? s_api->photo_get_dag_stats(&dag_ref) : 0u;
    str_append(s_log_buf, &pos, cap, "=== LUT17 Core Photo Pipeline + Profiler Log ===\r\n");
    str_append(s_log_buf, &pos, cap, "photo: h=");
    str_append_i32(s_log_buf, &pos, cap, s_photo_h);
    str_append(s_log_buf, &pos, cap, " DAG=");
    str_append_u32(s_log_buf, &pos, cap, dag_ref);
    str_append(s_log_buf, &pos, cap, "/");
    str_append_u32(s_log_buf, &pos, cap, dag_hits);
    str_append(s_log_buf, &pos, cap, " LV=");
    str_append_u32(s_log_buf, &pos, cap, s_id_hlg != S5_HOOK_INVALID_ID ? 1u : 0u);
    str_append_u32(s_log_buf, &pos, cap, s_id_style != S5_HOOK_INVALID_ID ? 1u : 0u);
    str_append_u32(s_log_buf, &pos, cap, s_id_lv_apply != S5_HOOK_INVALID_ID ? 1u : 0u);
    str_append(s_log_buf, &pos, cap, "  calls: A=");
    str_append_u32(s_log_buf, &pos, cap, s_calls_a);
    str_append(s_log_buf, &pos, cap, " B=");
    str_append_u32(s_log_buf, &pos, cap, s_calls_b);
    str_append(s_log_buf, &pos, cap, " baked=");
    str_append_u32(s_log_buf, &pos, cap, s_jpg_hits);
    str_append(s_log_buf, &pos, cap, " grid=");
    str_append_u32(s_log_buf, &pos, cap, (uint32_t)s_lut_grid);
    str_append(s_log_buf, &pos, cap, " lut=");
    str_append(s_log_buf, &pos, cap, s_active_title);
    str_append(s_log_buf, &pos, cap, "\r\n");

    str_append(s_log_buf, &pos, cap, "lv: sync=");
    str_append_u32(s_log_buf, &pos, cap, s_lv_sync ? 1u : 0u);
    str_append(s_log_buf, &pos, cap, " app=");
    str_append_u32(s_log_buf, &pos, cap, (uint32_t)s_lv.applied);
    str_append(s_log_buf, &pos, cap, " pend=");
    str_append_u32(s_log_buf, &pos, cap, (uint32_t)s_lv.pending_dirty);
    str_append(s_log_buf, &pos, cap, " hits=");
    str_append_u32(s_log_buf, &pos, cap, s_lv.apply_hits);
    str_append(s_log_buf, &pos, cap, " def=");
    str_append_u32(s_log_buf, &pos, cap, s_lv.defer_hits);
    str_append(s_log_buf, &pos, cap, " dm=");
    str_append_u32(s_log_buf, &pos, cap, s5_lv_read_disp_mode(&s_lv));
    str_append(s_log_buf, &pos, cap, " sup=");
    str_append_u32(s_log_buf, &pos, cap, s5_lv_read_suppress(&s_lv));
    str_append(s_log_buf, &pos, cap, " sty=");
    str_append_u32(s_log_buf, &pos, cap, s5_lv_read_photo_style(&s_lv));
    str_append(s_log_buf, &pos, cap, " vt=");
    str_append_u32(s_log_buf, &pos, cap, *(const volatile uint32_t *)(uintptr_t)S5_VA_LV_LCD_VA_TYPE);
    str_append(s_log_buf, &pos, cap, "/");
    str_append_u32(s_log_buf, &pos, cap, *(const volatile uint32_t *)(uintptr_t)S5_VA_LV_HDMI_VA_TYPE);
    str_append(s_log_buf, &pos, cap, " p1=");
    str_append_hex32(s_log_buf, &pos, cap, ((const volatile uint32_t *)(uintptr_t)S5_VA_LV_SLOT_PTRS)[1]);
    str_append(s_log_buf, &pos, cap, "\r\n");

    str_append(s_log_buf, &pos, cap, "smp: en=");
    str_append_u32(s_log_buf, &pos, cap, s_smp_en ? 1u : 0u);
    str_append(s_log_buf, &pos, cap, " st=");
    str_append_u32(s_log_buf, &pos, cap, (uint32_t)s_smp.state);
    str_append(s_log_buf, &pos, cap, " wk=");
    str_append_u32(s_log_buf, &pos, cap, (uint32_t)s_smp.workers);
    str_append(s_log_buf, &pos, cap, " tid=");
    str_append_i32(s_log_buf, &pos, cap, s_smp.w_tid[0]);
    str_append(s_log_buf, &pos, cap, ",");
    str_append_i32(s_log_buf, &pos, cap, s_smp.w_tid[1]);
    str_append(s_log_buf, &pos, cap, " aff=");
    str_append_u32(s_log_buf, &pos, cap, s_smp.w_aff[0]);
    str_append(s_log_buf, &pos, cap, ",");
    str_append_u32(s_log_buf, &pos, cap, s_smp.w_aff[1]);
    str_append(s_log_buf, &pos, cap, " pri=");
    str_append_u32(s_log_buf, &pos, cap, s_smp.w_pri);
    str_append(s_log_buf, &pos, cap, " rc=");
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (i > 0u) str_append(s_log_buf, &pos, cap, ",");
        str_append_i32(s_log_buf, &pos, cap, s_smp.w_rc[i]);
    }
    str_append(s_log_buf, &pos, cap, "\r\n");

    s5_prof_format_report(&s_prof, "par_y", "par_lut", s_log_buf, &pos, cap);

    uint32_t total = s_diag_wr;
    uint32_t start = (total > DIAG_RING_MAX) ? (total - DIAG_RING_MAX) : 0u;
    for (uint32_t idx = start; idx < total; ++idx) {
        const Lut17DiagRec *r = &s_diag_ring[idx % DIAG_RING_MAX];
        char sc[2] = { (char)r->site, '\0' };
        str_append(s_log_buf, &pos, cap, "[");
        str_append_u32(s_log_buf, &pos, cap, idx);
        str_append(s_log_buf, &pos, cap, "] ");
        str_append(s_log_buf, &pos, cap, sc);
        str_append(s_log_buf, &pos, cap, " ch=");
        str_append_u32(s_log_buf, &pos, cap, r->ch);
        str_append(s_log_buf, &pos, cap, " ");
        str_append_u32(s_log_buf, &pos, cap, r->w);
        str_append(s_log_buf, &pos, cap, "x");
        str_append_u32(s_log_buf, &pos, cap, r->h);
        str_append(s_log_buf, &pos, cap, " ys=");
        str_append_u32(s_log_buf, &pos, cap, r->ys);
        str_append(s_log_buf, &pos, cap, " y=");
        str_append_hex32(s_log_buf, &pos, cap, r->y_addr);
        str_append(s_log_buf, &pos, cap, " c=");
        str_append_hex32(s_log_buf, &pos, cap, r->c_addr);
        str_append(s_log_buf, &pos, cap, " f48=");
        str_append_u32(s_log_buf, &pos, cap, r->fmt_48);
        str_append(s_log_buf, &pos, cap, " g=");
        str_append_u32(s_log_buf, &pos, cap, r->grid);
        str_append(s_log_buf, &pos, cap, " st=");
        str_append_u32(s_log_buf, &pos, cap, r->status);
        str_append(s_log_buf, &pos, cap, " dt=");
        str_append_u32(s_log_buf, &pos, cap, r->dt_ms);
        str_append(s_log_buf, &pos, cap, "ms y0=");
        str_append_hex32(s_log_buf, &pos, cap, r->y_sample);
        str_append(s_log_buf, &pos, cap, " c0=");
        str_append_hex32(s_log_buf, &pos, cap, r->c_sample);
        str_append(s_log_buf, &pos, cap, "\r\n");
    }

    int rc = s_api->file_write_all("A:\\LUT17.LOG", s_log_buf, pos);
    if (rc != 0)
        rc = s_api->file_write_all("B:\\LUT17.LOG", s_log_buf, pos);
    return rc;
}

/* ============================================================================
 * Declarative DevKit UI Callbacks (Pure-Black Left Rail Control Panel)
 * ============================================================================ */

static const char *const STYLE_LABELS[2] = {
    "仅V-Log/自定",
    "全部照片格调",
};

static const char *const STAMP_SIZE_LABELS[3] = {
    "小",
    "中",
    "大",
};

static const char *const PICKER_KEY_LABELS[5] = {
    "对焦点键",
    "Fn1(删除键)",
    "Fn2(前键)",
    "DISP键",
    "关闭",
};

static int32_t get_i32(void *ctx) { return *(int32_t *)ctx; }

static void lut17_invalidate_hud(void) {
    if (s_hud_h != S5_UI_INVALID_HANDLE && s_api && s_api->ui_invalidate)
        s_api->ui_invalidate();
}

static void set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    s_enabled = v ? 1 : 0;
    lut17_sync_photo_state();
    sync_liveview_isp();
    lut17_invalidate_hud();
}

static void set_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (s_catalog_cnt == 0u) {
        v = 0;
    } else if (v < 0) {
        v = 0;
    } else if (v > (int32_t)s_catalog_cnt) {
        v = (int32_t)s_catalog_cnt;
    }
    s_mode = v;
    s_prof.dim_w = 0u; /* refresh profiler snapshot cleanly when switching 17^3 <-> 33^3 */
    apply_current_mode();
    lut17_invalidate_hud();
    if (s_sd_err != 0u && s_api && s_api->ui_toast) {
        if (s_sd_err == 1u)      s_api->ui_toast("LUT 读取失败", 1600u);
        else if (s_sd_err == 2u) s_api->ui_toast("LUT 文件头或格式异常", 1600u);
        else                     s_api->ui_toast("LUT 校验失败", 1600u);
    } else if (s_sd_err == 0u && s_last_rebaked && s_api && s_api->ui_toast &&
               s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_toast("已烘焙并缓存 LUT", 1200u);
    }
}

static void format_mode(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (s_catalog_cnt == 0u) {
        str_copy(buf, "无可用LUT", max_len);
        return;
    }
    if (s_mode <= 0) {
        str_copy(buf, "关闭 (直通)", max_len);
        return;
    }
    uint32_t idx = (uint32_t)s_mode;
    if (idx > s_catalog_cnt) idx = s_catalog_cnt;
    str_append_u32(buf, &pos, max_len, idx);
    str_append(buf, &pos, max_len, "/");
    str_append_u32(buf, &pos, max_len, s_catalog_cnt);
    str_append(buf, &pos, max_len, " ");
    if (s_sd_err != 0u) {
        str_append(buf, &pos, max_len, "校验失败:");
        str_append_u32(buf, &pos, max_len, (uint32_t)s_sd_err);
    } else {
        str_append(buf, &pos, max_len, (s_loaded_drv == 0u) ? "A:" : "B:");
        if (s_lut_grid == 33u)
            str_append(buf, &pos, max_len, "[33]");
        str_append(buf, &pos, max_len, s_active_title);
    }
}

static void set_strength(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_strength = v;
    if (s_lut_ready && s_lut_buf) {
        lut17_drain_cdu_for_reconfig();
        rebuild_active_lut();
        lut17_sync_photo_state();
        sync_liveview_isp();
    } else {
        apply_current_mode();
    }
    lut17_invalidate_hud();
}

static void set_dither(void *ctx, int32_t v) {
    (void)ctx;
    s_dither = v ? 1 : 0;
    lut17_sync_photo_state();
}

static void set_all_styles(void *ctx, int32_t v) {
    (void)ctx;
    s_all_styles = v ? 1 : 0;
    lut17_sync_photo_state();
    sync_liveview_isp();
}

static void set_lv_sync(void *ctx, int32_t v) {
    (void)ctx;
    s_lv_sync = v ? 1 : 0;
    sync_liveview_isp();
}

static void set_stamp_fmt(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 6) v = 6;
    s_stamp_fmt = v;
    lut17_sync_photo_state();
}

static void format_stamp_fmt(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    if (s_stamp_fmt <= 0) {
        str_copy(buf, "关闭", max_len);
        return;
    }
    S5ClockTime clk;
    read_camera_clock(&clk);
    format_stamp_text(s_stamp_fmt, &clk, buf, max_len);
}

static void set_stamp_size(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 2) v = 2;
    s_stamp_size = v;
    lut17_sync_photo_state();
}

static void set_smp_en(void *ctx, int32_t v) {
    (void)ctx;
    s_smp_en = v ? 1 : 0;
    s_prof.dim_w = 0u; /* reset cached profiler snapshot for clean A/B comparison */
}

static void set_picker_key(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > PICKER_KEY_OFF) v = PICKER_KEY_OFF;
    s_picker_key = v;
    if (s_picker_key == PICKER_KEY_OFF)
        s_picker_open = 0u;

    uint32_t kid = 0u;
    if (s_picker_key == PICKER_KEY_AF_MODE)      kid = S5_KEY_ID_AF_MODE;
    else if (s_picker_key == PICKER_KEY_FN1_DEL) kid = S5_KEY_ID_DELETE;
    else if (s_picker_key == PICKER_KEY_FN2)     kid = S5_KEY_ID_FN2;
    else if (s_picker_key == PICKER_KEY_DISP)    kid = S5_KEY_ID_DISP;

    if (s_act_h != S5_KEY_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_action_set_binding) + sizeof(s_api->key_action_set_binding)) &&
        s_api->key_action_set_binding) {
        (void)s_api->key_action_set_binding(s_act_h, kid, 0u);
    }

    if (s_hud_h != S5_UI_INVALID_HANDLE && s_api && s_api->ui_set_hud_visible)
        (void)s_api->ui_set_hud_visible(s_hud_h, (s_act_h != S5_KEY_INVALID_HANDLE || s_picker_key != PICKER_KEY_OFF) ? 1 : 0);
    if (s_key_h != S5_KEY_INVALID_HANDLE && s_api && s_api->key_set_active)
        (void)s_api->key_set_active(s_key_h, (s_act_h != S5_KEY_INVALID_HANDLE || s_picker_key != PICKER_KEY_OFF) ? 1 : 0);
}

static void format_picker_key(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    if (s_act_h != S5_KEY_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_action_get_binding) + sizeof(s_api->key_action_get_binding)) &&
        s_api->key_action_get_binding) {
        S5KeyBindingInfo bi;
        if (s_api->key_action_get_binding(s_act_h, &bi) == 0) {
            if (bi.key_id == 0u) {
                str_copy(buf, "关闭", max_len);
                return;
            }
            if (bi.hold_key_id == 0u) {
                if (bi.key_id == S5_KEY_ID_AF_MODE) { str_copy(buf, PICKER_KEY_LABELS[0], max_len); return; }
                if (bi.key_id == S5_KEY_ID_DELETE)  { str_copy(buf, PICKER_KEY_LABELS[1], max_len); return; }
                if (bi.key_id == S5_KEY_ID_FN2)     { str_copy(buf, PICKER_KEY_LABELS[2], max_len); return; }
                if (bi.key_id == S5_KEY_ID_DISP)    { str_copy(buf, PICKER_KEY_LABELS[3], max_len); return; }
            }
            if (s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_get_desc) + sizeof(s_api->key_get_desc)) &&
                s_api->key_get_desc) {
                uint32_t pos = 0u;
                buf[0] = '\0';
                if (bi.hold_key_id != 0u) {
                    const S5KeyDesc *hd = s_api->key_get_desc(bi.hold_key_id);
                    str_append(buf, &pos, max_len, (hd && hd->label) ? hd->label : "组合");
                    str_append(buf, &pos, max_len, "+");
                }
                const S5KeyDesc *kd = s_api->key_get_desc(bi.key_id);
                str_append(buf, &pos, max_len, (kd && kd->label) ? kd->label : "已绑定");
                return;
            }
        }
    }
    uint32_t idx = (s_picker_key >= 0 && s_picker_key <= PICKER_KEY_OFF) ? (uint32_t)s_picker_key : 0u;
    str_copy(buf, PICKER_KEY_LABELS[idx], max_len);
}

/* ============================================================================
 * Live View Translucent LUT Selector & Minimal 1-Line Status HUD
 * ============================================================================ */

#define PICKER_VIS_ROWS 6u

static int lut17_is_trigger_key(uint32_t key) {
    if (s_picker_key == PICKER_KEY_AF_MODE) return (key == S5_UI_KEY_AF_MODE || key == S5_UI_KEY_FN3);
    if (s_picker_key == PICKER_KEY_FN1_DEL) return (key == S5_UI_KEY_DELETE);
    if (s_picker_key == PICKER_KEY_FN2)     return (key == S5_UI_KEY_FN2);
    if (s_picker_key == PICKER_KEY_DISP)    return (key == S5_UI_KEY_DISP);
    return 0;
}

static uint32_t lut17_active_picker_row(void) {
    if (!s_enabled || s_mode <= 0)
        return 0u;
    if ((uint32_t)s_mode > s_catalog_cnt)
        return s_catalog_cnt;
    return (uint32_t)s_mode;
}

static void lut17_sync_picker_scroll(uint32_t sel) {
    uint32_t total = 1u + s_catalog_cnt;
    uint32_t sc = (uint32_t)s_picker_scroll;
    if (sel < sc)
        sc = sel;
    else if (sel >= sc + PICKER_VIS_ROWS)
        sc = sel - PICKER_VIS_ROWS + 1u;
    if (total <= PICKER_VIS_ROWS)
        sc = 0u;
    else if (sc > total - PICKER_VIS_ROWS)
        sc = total - PICKER_VIS_ROWS;
    s_picker_scroll = (uint16_t)sc;
}

static void lut17_picker_select_row(uint32_t row) {
    if (row > s_catalog_cnt) row = s_catalog_cnt;
    if (row == 0u) {
        s_mode = 0;
        apply_current_mode();
    } else {
        s_enabled = 1;
        set_mode(0, (int32_t)row);
    }
    lut17_sync_picker_scroll(row);
    if (s_api && s_api->ui_mark_cfg_dirty)
        s_api->ui_mark_cfg_dirty();
    lut17_invalidate_hud();
}

static void lut17_draw_text_trunc(int32_t x, int32_t y, uint8_t style, uint8_t col,
                                  int32_t max_w, int align_right, const char *s) {
    if (!s || !s[0] || max_w <= 0 || !s_api ||
        !s_api->gfx_measure_text || !s_api->gfx_draw_text)
        return;

    int32_t full_w = s_api->gfx_measure_text(style, s);
    if (full_w <= max_w) {
        int32_t dx = align_right ? (x + max_w - full_w) : x;
        s_api->gfx_draw_text(dx, y, style, col, s);
        return;
    }

    char tmp[64];
    uint32_t len = 0u;
    while (s[len] && len + 4u < sizeof(tmp)) {
        tmp[len] = s[len];
        len++;
    }
    while (len > 0u) {
        /* Trim back to UTF-8 codepoint boundary (skip continuation bytes 10xxxxxx) */
        len--;
        while (len > 0u && (((uint8_t)tmp[len] & 0xC0u) == 0x80u))
            len--;
        tmp[len] = '.';
        tmp[len + 1u] = '.';
        tmp[len + 2u] = '.';
        tmp[len + 3u] = '\0';
        int32_t tw = s_api->gfx_measure_text(style, tmp);
        if (tw <= max_w) {
            int32_t dx = align_right ? (x + max_w - tw) : x;
            if (dx < x) dx = x;
            s_api->gfx_draw_text(dx, y, style, col, tmp);
            return;
        }
    }
}

static void lut17_hud_render_badge(int32_t surf_w, int32_t surf_h) {
    if (!s_enabled || !s_lut_ready || s_mode <= 0)
        return;

    char badge[48];
    uint32_t pos = 0u;
    str_append(badge, &pos, sizeof(badge), "LUT | ");
    str_append(badge, &pos, sizeof(badge),
               s_active_title[0] ? s_active_title : "Custom");
    if (s_strength < 100) {
        str_append(badge, &pos, sizeof(badge), "  ");
        str_append_u32(badge, &pos, sizeof(badge), (uint32_t)s_strength);
        str_append(badge, &pos, sizeof(badge), "%");
    }

    int32_t max_tw = surf_w - 96;
    if (max_tw > 380) max_tw = 380;
    if (max_tw < 120) max_tw = 120;
    int32_t tw = s_api->gfx_measure_text(1u, badge);
    if (tw > max_tw) tw = max_tw;

    int32_t pill_h = 34;
    int32_t pill_w = 28 + tw + 12;
    int32_t px = 24;
    int32_t py = (surf_h >= 240) ? (surf_h - 114) : 12;
    if (py < 12) py = 12;

    s_api->gfx_fill_rrect(px - 1, py - 1, pill_w + 2, pill_h + 2, 18, 0xFFFFFF30u);
    s_api->gfx_fill_rrect(px, py, pill_w, pill_h, 17, 0x0B0D12BAu);
    s_api->gfx_fill_rrect(px + 12, py + 13, 8, 8, 4, 0xF0AD14FFu);
    lut17_draw_text_trunc(px + 28, py + 7, 1u, S5_UI_COL_WHITE, max_tw, 0, badge);
}

static void lut17_hud_render_picker(int32_t surf_w, int32_t surf_h) {
    int32_t cw = (surf_w >= 440) ? 376 : (surf_w - 32);
    int32_t ch = 476;
    int32_t cx = 24;
    int32_t cy = (surf_h >= 570) ? 76 : ((surf_h - ch) / 2);
    if (cy < 8) cy = 8;

    /* 1. Smoked dark-glass card + frosted 1px border (pure SRC_OVER blend) */
    s_api->gfx_fill_rrect(cx - 1, cy - 1, cw + 2, ch + 2, 15, 0xFFFFFF32u);
    s_api->gfx_fill_rrect(cx, cy, cw, ch, 14, 0x0B0D12D4u);

    /* 2. Header bar with Lumix Amber accent + active slot counter */
    uint32_t sel = lut17_active_picker_row();
    lut17_sync_picker_scroll(sel);

    s_api->gfx_fill_rrect(cx + 18, cy + 18, 4, 24, 2, 0xF0AD14FFu);
    lut17_draw_text_trunc(cx + 32, cy + 16, 0u, S5_UI_COL_WHITE, cw - 156, 0, "LUT 滤镜");

    char cnt[20];
    uint32_t cpos = 0u;
    uint8_t cnt_col = S5_UI_COL_MUTED;
    if (s_sd_err != 0u) {
        str_copy(cnt, "校验失败", sizeof(cnt));
        cnt_col = S5_UI_COL_AMBER;
    } else if (sel == 0u) {
        str_copy(cnt, "直通", sizeof(cnt));
    } else {
        str_append_u32(cnt, &cpos, sizeof(cnt), sel);
        str_append(cnt, &cpos, sizeof(cnt), "/");
        str_append_u32(cnt, &cpos, sizeof(cnt), s_catalog_cnt);
        cnt_col = S5_UI_COL_AMBER;
    }
    lut17_draw_text_trunc(cx + cw - 138, cy + 20, 1u, cnt_col, 118, 1, cnt);
    s_api->gfx_fill_rrect(cx + 16, cy + 54, cw - 32, 1, 0, 0xFFFFFF24u);

    /* 3. Scrollable LUT catalog rows (6 visible rows) */
    uint32_t total_rows = 1u + s_catalog_cnt;
    int32_t list_y = cy + 62;
    int32_t row_h  = 48;

    for (uint32_t v = 0u; v < PICKER_VIS_ROWS; ++v) {
        uint32_t row = (uint32_t)s_picker_scroll + v;
        if (row >= total_rows)
            break;
        int32_t ry = list_y + (int32_t)v * row_h;
        int is_sel = (row == sel);

        const char *rlabel = (row == 0u)
            ? "关闭 (直通)"
            : (s_catalog[row - 1u].title[0] ? s_catalog[row - 1u].title : s_catalog[row - 1u].fname);
        const char *rtag = (row == 0u)
            ? "OFF"
            : ((s_catalog[row - 1u].grid == 33u) ? "33" : "17");

        if (is_sel)
            s_api->gfx_fill_rrect(cx + 14, ry + 3, cw - 34, row_h - 6, 8, 0xF0AD14F0u);

        uint8_t lcol = is_sel ? S5_UI_COL_DARK : ((row == 0u) ? S5_UI_COL_MUTED : S5_UI_COL_WHITE);
        lut17_draw_text_trunc(cx + 26, ry + 13, 1u, lcol, cw - 108, 0, rlabel);

        int32_t tag_x = cx + cw - 70;
        int32_t tag_y = ry + 11;
        int32_t tag_w = 42;
        int32_t tag_h = 26;
        s_api->gfx_fill_rrect(tag_x, tag_y, tag_w, tag_h, 6,
                              is_sel ? 0x14161A2Eu : 0xFFFFFF18u);
        int32_t tgw = s_api->gfx_measure_text(1u, rtag);
        int32_t tgx = tag_x + ((tgw < tag_w) ? ((tag_w - tgw) / 2) : 2);
        s_api->gfx_draw_text(tgx, ry + 13, 1u,
                             is_sel ? S5_UI_COL_DARK : S5_UI_COL_MUTED, rtag);
    }

    if (total_rows > PICKER_VIS_ROWS) {
        int32_t trk_x = cx + cw - 10;
        int32_t trk_y = list_y + 4;
        int32_t trk_h = (int32_t)PICKER_VIS_ROWS * row_h - 8;
        s_api->gfx_fill_rrect(trk_x, trk_y, 3, trk_h, 1, 0xFFFFFF20u);
        int32_t th = (trk_h * (int32_t)PICKER_VIS_ROWS) / (int32_t)total_rows;
        if (th < 28) th = 28;
        uint32_t max_sc = total_rows - PICKER_VIS_ROWS;
        int32_t ty = trk_y + ((trk_h - th) * (int32_t)s_picker_scroll) / (int32_t)max_sc;
        s_api->gfx_fill_rrect(trk_x, ty, 3, th, 1, 0xF0AD14CCu);
    }

    /* 4. Live Strength Bar (adjustable live via LEFT / RIGHT) */
    s_api->gfx_fill_rrect(cx + 16, cy + 358, cw - 32, 1, 0, 0xFFFFFF24u);
    lut17_draw_text_trunc(cx + 20, cy + 370, 1u, S5_UI_COL_MUTED, 100, 0, "强度");

    int32_t pct = s_strength;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    char pbuf[12];
    uint32_t ppos = 0u;
    str_append_u32(pbuf, &ppos, sizeof(pbuf), (uint32_t)pct);
    str_append(pbuf, &ppos, sizeof(pbuf), "%");
    lut17_draw_text_trunc(cx + cw - 100, cy + 370, 1u,
                          (sel > 0u) ? S5_UI_COL_AMBER : S5_UI_COL_MUTED, 80, 1, pbuf);

    int32_t bar_x = cx + 20;
    int32_t bar_y = cy + 402;
    int32_t bar_w = cw - 40;
    s_api->gfx_fill_rrect(bar_x, bar_y, bar_w, 6, 3, 0xFFFFFF28u);
    int32_t fill_w = (bar_w * pct) / 100;
    if (fill_w > 0) {
        if (fill_w < 6) fill_w = 6;
        s_api->gfx_fill_rrect(bar_x, bar_y, fill_w, 6, 3,
                              (sel > 0u) ? 0xF0AD14FFu : 0xA2A8B299u);
    }
    int32_t knob_x = bar_x + fill_w - 6;
    if (knob_x < bar_x - 2) knob_x = bar_x - 2;
    if (knob_x > bar_x + bar_w - 10) knob_x = bar_x + bar_w - 10;
    s_api->gfx_fill_rrect(knob_x, bar_y - 3, 12, 12, 6, 0xF4F6F9FFu);

    /* 5. Compact Control Footer Hint */
    s_api->gfx_fill_rrect(cx + 16, cy + 422, cw - 32, 1, 0, 0xFFFFFF1Au);
    lut17_draw_text_trunc(cx + 20, cy + 436, 1u, S5_UI_COL_MUTED, cw - 40, 0,
                          "上下/拨轮选  左右强度  快门收起");
}

static int lut17_is_live_shooting(void) {
    if (s_api) {
        if (s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, is_live_shooting_view) +
                                             sizeof(s_api->is_live_shooting_view)) &&
            s_api->is_live_shooting_view) {
            return s_api->is_live_shooting_view();
        }
        if (s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_get_screen_state) +
                                             sizeof(s_api->key_get_screen_state)) &&
            s_api->key_get_screen_state) {
            S5ScreenState st;
            return (s_api->key_get_screen_state(&st) == S5_KEY_SCOPE_LIVEVIEW) ? 1 : 0;
        }
    }
    return (s5_lv_read_disp_mode(&s_lv) != 2u) ? 1 : 0;
}

static int lut17_has_active_picker(void) {
    if (s_act_h != S5_KEY_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_action_get_binding) + sizeof(s_api->key_action_get_binding)) &&
        s_api->key_action_get_binding) {
        S5KeyBindingInfo bi;
        if (s_api->key_action_get_binding(s_act_h, &bi) == 0)
            return (bi.key_id != 0u) ? 1 : 0;
    }
    return (s_picker_key != PICKER_KEY_OFF) ? 1 : 0;
}

static void lut17_hud_render(void *ctx, int32_t surf_w, int32_t surf_h) {
    (void)ctx;
    if (!s_api || !s_api->gfx_fill_rrect || !s_api->gfx_draw_text || !s_api->gfx_measure_text)
        return;
    if (!lut17_is_live_shooting() || !lut17_has_active_picker()) {
        s_picker_open = 0u;
        return;
    }
    if (s_picker_open)
        lut17_hud_render_picker(surf_w, surf_h);
    else
        lut17_hud_render_badge(surf_w, surf_h);
}

static int lut17_hud_on_key(void *ctx, uint32_t key) {
    (void)ctx;
    if (!lut17_has_active_picker()) {
        s_picker_open = 0u;
        return 0;
    }
    if (!lut17_is_live_shooting()) {
        s_picker_open = 0u;
        return 0;
    }

    if (!s_picker_open) {
        if (lut17_is_trigger_key(key)) {
            s_picker_open = 1u;
            lut17_sync_picker_scroll(lut17_active_picker_row());
            return 1;
        }
        return 0;
    }

    /* Expanded picker state: handle navigation / live preview / strength / collapse */
    uint32_t cur = lut17_active_picker_row();
    uint32_t total = 1u + s_catalog_cnt;

    if (key == S5_UI_KEY_UP || key == S5_UI_KEY_DIAL_L) {
        uint32_t next = (cur == 0u) ? (total - 1u) : (cur - 1u);
        lut17_picker_select_row(next);
        return 1;
    }
    if (key == S5_UI_KEY_DOWN || key == S5_UI_KEY_DIAL_R) {
        uint32_t next = (cur + 1u >= total) ? 0u : (cur + 1u);
        lut17_picker_select_row(next);
        return 1;
    }
    if (key == S5_UI_KEY_LEFT) {
        set_strength(0, s_strength - 5);
        if (s_api && s_api->ui_mark_cfg_dirty)
            s_api->ui_mark_cfg_dirty();
        return 1;
    }
    if (key == S5_UI_KEY_RIGHT) {
        set_strength(0, s_strength + 5);
        if (s_api && s_api->ui_mark_cfg_dirty)
            s_api->ui_mark_cfg_dirty();
        return 1;
    }
    if (key == S5_UI_KEY_CENTER || key == S5_UI_KEY_SET || lut17_is_trigger_key(key)) {
        s_picker_open = 0u;
        return 1;
    }

    /* Any other camera action (Half-Shutter S1, Full-Shutter S2, Q.Menu, Play, Delete, Disp, etc.):
     * collapse immediately to the 1-line LUT badge and pass the key straight through to firmware! */
    s_picker_open = 0u;
    if (s_api) {
        if (s_api->ui_invalidate) s_api->ui_invalidate();
        if (s_api->fw_commit_ui)  s_api->fw_commit_ui();
    }
    return 0;
}

static int lut17_on_picker_action(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (!ev || !lut17_is_live_shooting()) {
        s_picker_open = 0u;
        return S5_KEY_PASS;
    }
    if (ev->ev_flags & S5_KEY_EV_PRESS) {
        s_picker_open = s_picker_open ? 0u : 1u;
        if (s_picker_open)
            lut17_sync_picker_scroll(lut17_active_picker_row());
        if (s_api) {
            if (s_api->ui_invalidate) s_api->ui_invalidate();
            if (s_api->fw_commit_ui)  s_api->fw_commit_ui();
        }
        return S5_KEY_CONSUME;
    }
    if (ev->ev_flags & S5_KEY_EV_REPEAT)
        return S5_KEY_CONSUME;
    return S5_KEY_PASS;
}

static int lut17_fn2_short_press(void *ctx) {
    (void)ctx;
    if (!s_enabled || s_catalog_cnt == 0u)
        return 0;
    s_picker_open = 1u;
    lut17_sync_picker_scroll(lut17_active_picker_row());
    if (s_api) {
        if (s_api->ui_invalidate) s_api->ui_invalidate();
        if (s_api->fw_commit_ui) s_api->fw_commit_ui();
    }
    return 1;
}

static void lut17_fn2_owner_changed(void *ctx, int active) {
    (void)ctx;
    if (!active && s_picker_open) {
        s_picker_open = 0u;
        if (s_api && s_api->ui_invalidate)
            s_api->ui_invalidate();
    }
}

static void lut17_install_fn2_handler(const S5CoreApi *api) {
    static const S5Fn2HandlerSpec fn2_spec = {
        .ctx = 0,
        .on_packet = 0,
        .on_short_press = lut17_fn2_short_press,
        .on_owner_changed = lut17_fn2_owner_changed,
    };
    if (api && api->struct_size >=
        (uint32_t)(offsetof(S5CoreApi, fn2_register) + sizeof(api->fn2_register)) &&
        api->fn2_register)
        (void)api->fn2_register(S5_FN2_OWNER_LUT, &fn2_spec);
}

static int lut17_on_phys_key(void *ctx, const S5KeyEvent *ev) {
    if (!ev) return S5_KEY_PASS;
    if (!s_picker_open) {
        if (s_act_h != S5_KEY_INVALID_HANDLE && s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_action_get_binding) + sizeof(s_api->key_action_get_binding)) &&
            s_api->key_action_get_binding) {
            S5KeyBindingInfo bi;
            if (s_api->key_action_get_binding(s_act_h, &bi) == 0 &&
                bi.key_id == S5_KEY_ID_AF_MODE && bi.hold_key_id == 0u &&
                ev->key_id == S5_KEY_ID_AF_MF) {
                return lut17_on_picker_action(ctx, ev);
            }
            return S5_KEY_PASS;
        }
        if (s_picker_key == PICKER_KEY_FN1_DEL && ev->key_id != S5_KEY_ID_DELETE)
            return S5_KEY_PASS;
    }
    if ((ev->ev_flags & S5_KEY_EV_PRESS) == 0u) {
        if (!s_picker_open)
            return S5_KEY_PASS;
        if (lut17_is_trigger_key(ev->ui_key) ||
            ev->ui_key == S5_UI_KEY_CENTER || ev->ui_key == S5_UI_KEY_SET)
            return S5_KEY_CONSUME_ALL;
        if (ev->ui_key != S5_UI_KEY_UP && ev->ui_key != S5_UI_KEY_DOWN &&
            ev->ui_key != S5_UI_KEY_LEFT && ev->ui_key != S5_UI_KEY_RIGHT)
            return S5_KEY_PASS;
    }
    if (ev->ui_key == 0u) {
        if (s_picker_open) {
            s_picker_open = 0u;
            if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
            if (s_api && s_api->fw_commit_ui)  s_api->fw_commit_ui();
        }
        return S5_KEY_PASS;
    }
    if (lut17_hud_on_key(ctx, ev->ui_key)) {
        if (s_api && s_api->fw_commit_ui)
            s_api->fw_commit_ui();
        return S5_KEY_CONSUME_ALL;
    }
    return S5_KEY_PASS;
}

static void on_export_log(void *ctx) {
    (void)ctx;
    if (!s_api) return;
    if (flush_diag_log() == 0)
        s_api->ui_toast("已保存 LUT17.LOG", 1600u);
    else
        s_api->ui_toast("LUT17.LOG 写入失败", 1600u);
}

static void format_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    uint32_t tot = s_calls_a + s_calls_b;
    if (s_photo_h == S5_PHOTO_INVALID_HANDLE) {
        str_append(buf, &pos, max_len, "照片管线注册失败");
    } else if ((!s_enabled || !s_lut_ready) && s_stamp_fmt == 0) {
        str_append(buf, &pos, max_len, "CDU待机");
    } else if (s_jpg_hits > 0u) {
        str_append(buf, &pos, max_len, "已烘:");
        str_append_u32(buf, &pos, max_len, s_jpg_hits);
        if (s_prof.dim_w > 0u) {
            S5ProfSummary ps;
            s5_prof_summarize(&s_prof, &ps);
            str_append(buf, &pos, max_len, "(");
            str_append_u32(buf, &pos, max_len, (uint32_t)s_lut_grid);
            str_append(buf, &pos, max_len, ") ");
            str_append_u32(buf, &pos, max_len, s_prof.dt_ms);
            str_append(buf, &pos, max_len, "ms ");
            str_append_u32(buf, &pos, max_len, ps.active_cores);
            str_append(buf, &pos, max_len, "核");
        } else {
            str_append(buf, &pos, max_len, " ");
            str_append_u32(buf, &pos, max_len, s_last_w);
            str_append(buf, &pos, max_len, "x");
            str_append_u32(buf, &pos, max_len, s_last_h);
        }
    } else if (tot > 0u) {
        str_append(buf, &pos, max_len, "调:");
        str_append_u32(buf, &pos, max_len, tot);
        str_append(buf, &pos, max_len, " 跳:");
        str_append_u32(buf, &pos, max_len, s_last_skip);
    } else {
        str_append(buf, &pos, max_len, "PH:OK 拍:0张");
    }
}

/* ============================================================================
 * Plugin Entry Point (Mandatory .text.s5_plugin_init)
 * ============================================================================ */

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api = api;
    lut17_install_fn2_handler(api);
    s5_lv_lut_init(&s_lv, api, s_beef_act);
    s5_smp_pool_init(&s_smp, s_w_stk, (uint32_t)sizeof(s_w_stk[0]), 4u);

    /* Discover all physically present SD *.S5L files (up to 256, zero missing slots!) */
    scan_sd_luts();
    s_mode = (s_catalog_cnt > 0u) ? 1 : MODE_OFF;
    apply_current_mode();

    /* Attach all 3 Live View LUT BL callsites inside 0x066AE6EC (zero global inline hooks!) */
    if (api->hook_bl(S5_VA_LV_HLG_GATE_CALL, (void *)lut17_lv_hlg_gate,
                     &s_id_hlg, (void **)&s_next_hlg) != S5_HOOK_OK)
        return -2;
    if (api->hook_bl(S5_VA_LV_STYLE_GATE_CALL, (void *)lut17_lv_style_gate,
                     &s_id_style, (void **)&s_next_style) != S5_HOOK_OK)
        return -2;
    if (api->hook_bl(S5_VA_LV_LUT_APPLY_CALL, (void *)lut17_lv_lut_apply_hook,
                     &s_id_lv_apply, (void **)&s_next_lv_apply) != S5_HOOK_OK)
        return -2;

    /* Register with Core Photo Processing Pipeline Service (100% oblivious to CDU & DAG!) */
    if (api->struct_size < (uint32_t)(offsetof(S5CoreApi, photo_register) + sizeof(api->photo_register)) ||
        !api->photo_register)
        return -2;
    static const S5PhotoEffectSpec photo_spec = {
        .plugin_fourcc = FOURCC_LUT17,
        .flags         = S5_PHOTO_FLAG_DECIMATED_NV16 | S5_PHOTO_FLAG_NV12,
        .min_w         = 1024u,
        .min_h         = 512u,
        .ctx           = 0,
        .process       = lut17_on_photo_pass,
        .on_exif       = lut17_on_exif,
    };
    s_photo_h = api->photo_register(&photo_spec);
    if (s_photo_h == S5_PHOTO_INVALID_HANDLE)
        return -2;
    lut17_sync_photo_state();

    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit)) &&
        api->register_deinit) {
        (void)api->register_deinit(lut17_on_deinit);
    }

    /* Register clean L1-only menu tab ("LUT") — hides L2 rail for wide readable layout */
    S5UiHandle l1 = api->ui_add_l1_tab("LUT", FOURCC_LUT17);
    if (l1 < 0)
        return -3;

    static const S5UiItemSpec it_en = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "启用直出LUT",
        .ctx = &s_enabled, .get_val = get_i32, .set_val = set_enabled,
    };
    static S5UiItemSpec it_mode = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 2u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "当前LUT",
        .int_min = 0, .int_max = 0, .int_step = 1, .int_fast_step = 1,
        .ctx = &s_mode, .get_val = get_i32, .set_val = set_mode, .format_val = format_mode,
    };
    it_mode.int_max = (int16_t)s_catalog_cnt;
    it_mode.int_fast_step = (s_catalog_cnt >= 20u) ? 10 : 1;
    static const S5UiItemSpec it_str = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 3u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "LUT强度",
        .int_min = 0, .int_max = 100, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
        .ctx = &s_strength, .get_val = get_i32, .set_val = set_strength,
    };
    static const S5UiItemSpec it_dith = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 4u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "Bayer防断层",
        .ctx = &s_dither, .get_val = get_i32, .set_val = set_dither,
    };
    static const S5UiItemSpec it_sty = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 5u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "生效格调",
        .enum_labels = STYLE_LABELS, .enum_count = 2u,
        .ctx = &s_all_styles, .get_val = get_i32, .set_val = set_all_styles,
    };
    static const S5UiItemSpec it_lv = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 6u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "实时预览",
        .ctx = &s_lv_sync, .get_val = get_i32, .set_val = set_lv_sync,
    };
    static const S5UiItemSpec it_stamp = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 10u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
        .refresh_ms = 1000u,
        .label = "时间水印",
        .int_min = 0, .int_max = 6, .int_step = 1, .int_fast_step = 1,
        .ctx = &s_stamp_fmt, .get_val = get_i32, .set_val = set_stamp_fmt,
        .format_val = format_stamp_fmt,
    };
    static const S5UiItemSpec it_stsz = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 11u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "水印大小",
        .enum_labels = STAMP_SIZE_LABELS, .enum_count = 3u,
        .ctx = &s_stamp_size, .get_val = get_i32, .set_val = set_stamp_size,
    };
    static const S5UiItemSpec it_stat = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 7u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
        .label = "运行状态",
        .format_val = format_status,
    };
    static const S5UiItemSpec it_log = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 8u, .kind = S5_UI_ACTION,
        .flags = 0u,
        .label = "导出诊断日志",
        .on_action = on_export_log,
    };
    static const S5UiItemSpec it_smp = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 9u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "多核SMP加速",
        .ctx = &s_smp_en, .get_val = get_i32, .set_val = set_smp_en,
    };
    static const S5UiItemSpec it_picker = {
        .plugin_fourcc = FOURCC_LUT17, .item_id = 12u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "快捷选择器",
        .enum_labels = PICKER_KEY_LABELS, .enum_count = 5u,
        .ctx = &s_picker_key, .get_val = get_i32, .set_val = set_picker_key,
        .format_val = format_picker_key,
    };

    /* Page 1 (rows 0..5): daily shooting workflow controls */
    if (api->ui_register_item(l1, &it_en)     < 0) return -10;
    if (api->ui_register_item(l1, &it_mode)   < 0) return -11;
    if (api->ui_register_item(l1, &it_str)    < 0) return -12;
    if (api->ui_register_item(l1, &it_lv)     < 0) return -15;
    if (api->ui_register_item(l1, &it_stamp)  < 0) return -19;
    if (api->ui_register_item(l1, &it_stsz)   < 0) return -20;
    /* Page 2 (rows 6..11): advanced rendering, performance, diagnostics & Live Picker hotkey */
    if (api->ui_register_item(l1, &it_sty)    < 0) return -14;
    if (api->ui_register_item(l1, &it_dith)   < 0) return -13;
    if (api->ui_register_item(l1, &it_smp)    < 0) return -18;
    if (api->ui_register_item(l1, &it_stat)   < 0) return -16;
    if (api->ui_register_item(l1, &it_log)    < 0) return -17;
    if (api->ui_register_item(l1, &it_picker) < 0) return -21;

    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_register_action) + sizeof(api->key_register_action)) &&
        api->key_register_action) {
        static const S5KeyActionSpec act_spec = {
            .plugin_fourcc   = FOURCC_LUT17,
            .action_id       = 1u,
            .long_press_ms   = 0u,
            .label           = "LUT 快捷选择器",
            .default_key_id  = S5_KEY_ID_AF_MODE,
            .default_hold_id = 0u,
            .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask         = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT,
            .priority        = 12,
            .ctx             = 0,
            .on_action       = lut17_on_picker_action,
        };
        s_act_h = api->key_register_action(&act_spec);
    }

    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, key_register) + sizeof(api->key_register)) &&
        api->key_register && api->key_set_active) {
        static const S5KeyHookSpec key_spec = {
            .plugin_fourcc = FOURCC_LUT17,
            .key_id        = S5_KEY_ID_ANY,
            .scope_mask    = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask       = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT,
            .priority      = 10,
            .ctx           = 0,
            .on_key        = lut17_on_phys_key,
        };
        s_key_h = api->key_register(&key_spec);
        if (s_key_h != S5_KEY_INVALID_HANDLE)
            (void)api->key_set_active(s_key_h, (s_act_h != S5_KEY_INVALID_HANDLE || s_picker_key != PICKER_KEY_OFF) ? 1 : 0);
    }

    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, ui_register_hud) + sizeof(api->ui_register_hud)) &&
        api->ui_register_hud && api->ui_set_hud_visible) {
        S5UiHudSpec hud_spec = {
            .plugin_fourcc = FOURCC_LUT17,
            .name          = "LUT17_HUD",
            .refresh_ms    = 0u,
            .ctx           = 0,
            .on_render     = lut17_hud_render,
            .on_key        = (s_key_h != S5_KEY_INVALID_HANDLE) ? 0 : lut17_hud_on_key,
        };
        s_hud_h = api->ui_register_hud(&hud_spec);
        if (s_hud_h >= 0)
            (void)api->ui_set_hud_visible(s_hud_h, (s_act_h != S5_KEY_INVALID_HANDLE || s_picker_key != PICKER_KEY_OFF) ? 1 : 0);
    }

    api->log_str("[lut17] initialized (CDU A/B + NEON + 3-Core SMP + PMU Profiler)\n");
    return 0;
}
