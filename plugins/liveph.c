/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 shejicat
 *
 * Live Photo plugin: liveph.s5p (strict FAT32 8.3 name)
 *
 * In-camera Live Photo / Motion Photo for Panasonic LUMIX DC-S5 (MC801 V2.90).
 * Based on Luminol Format Factory (shejicat/Luminol-FormatFactory).
 *
 *  1. HLG Photo (.HSP) -> .HIF / .HEIC lossless HEVC re-mux
 *  2. DC-S5 .RW2 (RawFormat 6) -> DC-S5M2 .RW2 (RawFormat 8 / pana8) streaming transcoder
 *  3. Headless Live Photo (3-second clip + hardware-decoded first frame)
 *      - 3 s native movie limit via the movie max-duration callsite hook (0x068263CE)
 *      - the first frame is decoded on the camera's own hardware path: async 0x065C6316
 *        with video-FBDC 0x8AB1 input -> 0x0A31 10-bit 8+2 split-plane output, rounded to
 *        8 bit and encoded by the bundled integer baseline JPEG encoder
 *        (liveph_inc/jpeg_sw_impl.h)
 *      - per-platform still format: Apple HEIC (MOV IDR -> HEIF) or JPG;
 *        Android JPG or HEIC Motion Photo; target: iOS / Android / both
 *      - compose right after the clip, or defer and "batch compose" from the menu later
 *      - a compose interrupted by photo/recording is aborted, cleaned and re-queued
 *  4. Background uITRON worker + FS open/close BL hooks (0x063E3CA8 / 0x063E3CD8 / 0x063E3DCA)
 *      - outside Luminol's redline regions; zero re-entrancy (worker calls FS directly)
 *      - safe power-off teardown @ 0x0644F9BE waits for active write flush before LPDDR4 sleep
 */


#include <stdint.h>
#ifndef FMTFAC_HOST_TEST
#include "s5_plugin_abi.h"
#endif
#include "fmtfac_shell.h"
#include "liveph_inc/jpeg_sw_impl.h"

#define FOURCC_FMTF                 0x46544D46u /* "FMTF" */

/* ---- Verified MC801 V2.90 Firmware Addresses (03_program.bin) ---- */
#define VA_POWER_OFF_DRAM_SLEEP     0x0644F9BEu /* inline prologue */
#define VA_PHYS_DISPATCH_ALT        0x0663FE34u /* inline LiveView physical key dispatcher (shutter hide + Plan A REC intercept) */
#define VA_REC_LIMIT_BL             0x068263CEu /* BL 0x068261BC: native movie max-duration setter (outside 49 redlines, no v_patch conflict) */
#define VA_FS_OPEN_BL_1             0x063E3CA8u /* BL 0x067DC0D4 (outside 49 redlines) */
#define VA_FS_OPEN_BL_2             0x063E3CD8u /* BL 0x067DC0D4 (outside 49 redlines) */
#define VA_FS_CLOSE_BL              0x063E3DCAu /* BL 0x067DA160 (outside 49 redlines) */

/* Direct Thumb-1/Thumb-2 firmware symbols (called directly -> zero hook recursion!) */
#define FN_FS_PARSE_PATH            0x06426DA7u
#define FN_FS_OPEN                  0x067DC0D5u
#define FN_FS_SEEK                  0x067ADAC9u
#define FN_FS_READ                  0x06432F01u
#define FN_FS_WRITE                 0x067302D5u
#define FN_FS_CLOSE                 0x067DA161u
#define FN_FS_MKDIR                 0x065C6CFDu
#define FN_MOVIE_REC_STOP           0x066B2EE5u /* Async Queue 0x116 CMD_MOVIE_REC_STOP (0xF0040005) */
#define FN_MOVIE_REC_STOP_FULL      0x066B2EF1u /* Full UI/audio/VCL clean movie stop wrapper */
#define FN_SOFT_KEY_INJECT          0x066435A1u /* Official soft-key injector(mask, state: 0=press, 2=release) */
#define FN_IS_MOVIE_DIAL            0x066B968Bu /* Returns 1 on Creative Video / M-Movie dial, 0 on Photo dial */
#define VA_KEY_REMOTE_PRESS         0x07106824u /* Core s5_key_remote_press (same verified path as s5_dev.py) */

#define S5_FS_READ_MODE             0x0001u
#define S5_FS_TRUNC_MODE            0x0200u
#define S5_FS_CREATE_MODE           0x0800u
#define S5_FS_SEEK_SET              1u

/* Verified 3-Core SMP uITRON RTOS addresses (same as lut17.c) */
#define ADDR_RTOS_MAX_TID           0x08AA7FD4u
#define ADDR_RTOS_TCB_TBL           0x08E15798u
#define ADDR_RTOS_TICK_MS           0x08AB6394u /* Verified 1ms monotonic RTOS tick counter (0x068E8090; 0x08AB6398 is ISR depth!) */
#define ADDR_LV_DISP_MODE           0x08AA0CA7u /* Verified u8: 2 = Playback, !=2 = Live View / Recording */
#define ADDR_LV_SCREEN_ID           0x08A9288Cu /* u16: 0x1001 LiveView, 0x3001 single Playback, 0x3003 playing */
#define ADDR_MOVIE_REC_FLAG         0x08AA45A4u /* Verified u8: !=0 while movie recording active (0x066B3552) */
#define ADDR_LIVE_CLOCK             0x08AA047Au /* u16 yr, u8 mon,day,hr,min,sec */
#define ADDR_PHOTO_STYLE            0x08CC1864u /* Verified V2.90 RAM: 0x0A=V-Log, 0x0B=Like2100(HLG) */
#define ADDR_SHUTTER_STATE          0x08AA819Cu /* Verified V2.90 u16: bit0=half-press, bit8=full-press */
#define PHYS_BIT_KEY_PLAY           0x00000020u /* Verified 0x06F10054[0]: physical PLAYBACK button bitmask */
#define PHYS_BIT_KEY_MOVIE          0x00000800u /* Verified 0x06F10054[5]: physical REC button bitmask */
#define PHYS_BIT_KEY_LEFT           0x00000001u
#define PHYS_BIT_KEY_UP             0x00000004u
#define PHYS_BIT_KEY_CENTER         0x00000010u
#define PHYS_BIT_KEY_HALF           0x00000100u
#define PHYS_BIT_SHUTTER_FULL       0x00000200u /* Verified 0x06F10054[4]: SHUTTER_FULL bitmask */
#define PHYS_BIT_SHUTTER_ANY        0x00000300u /* Verified 0x06F10054[4]: SHUTTER_HALF | SHUTTER_FULL */
#define FN_CRE_TSK                  0x063BF4ADu
#define FN_SET_TSK_AFFINITY         0x06479F67u
#define FN_STA_TSK                  0x0647ED1Du
#define FN_WUP_TSK                  0x0674E755u
#define FN_TSLP_TSK                 0x066F2485u

/* Output / Queue / Buffer Constants */
#define PATH_CAP                    96u
#define IO_CHUNK                    65536u  /* 64 KiB power-of-2 cluster-aligned read DMA chunk */
#define IO_OUT_CHUNK                32768u  /* 32 KiB power-of-2 cluster-aligned write DMA chunk */
#define BIG_COPY_CHUNK              196608u /* 128 KiB zero-copy DMA burst for Live Photo, HSP & 64K JPEG APP1 */
#define DMA_BOUNCE_CAP              4096u   /* Bounce buffer for unaligned small reads/writes only */
#define EXIF_BUF_CAP                16384u
#define MAX_HSP_SLICES              64u
#define MAX_IFD_ENTRIES             96u
#define OPEN_FD_SLOTS               16u
#define JOB_QUEUE_CAP               16u

#define JOB_NONE                    0u
#define JOB_HSP                     1u
#define JOB_RW2                     2u
#define JOB_LIVE_AUTO               3u
#define JOB_LIVE_PAIR               4u
#define JOB_LIVE_MANUAL             5u
#define JOB_SCAN_SD                 6u
#define JOB_PREVIEW                 7u
#define JOB_BATCH_IMGS              8u
#define JOB_BATCH_LIVE              9u  /* drain the deferred live-photo pending list */

#define THUMB_W                     208u
#define THUMB_H                     136u
#define THUMB_RGBA_BYTES            (THUMB_W * THUMB_H * 4u) /* 113,152 B (128B aligned via api->heap_alloc!) */
#define THUMB_JPEG_MAX              65536u /* 64 KiB read scratch in s_big_buf[0..65535] */

#define LIVE_PLAT_APPLE             0 /* Apple iOS (.JPG + .MOV) */
#define LIVE_PLAT_ANDROID           1 /* Universal Android / Xiaohongshu (GCamera + ColorOS + HyperOS) */
#define LIVE_PLAT_BOTH              2 /* Apple iOS + Universal Android */
#define LIVE_PLAT_COUNT             3

#define LIVE_COVER_PICK_FRAME       0 /* Default: 0ms-synced HD frame from Playback Save Frame (zero 1-2s snap delay!) */
#define LIVE_COVER_HD_JPG           1 /* Selected/Latest HD SD-card JPG (zero blurry thumbnail fallback!) */
#define LIVE_COVER_COUNT            2
#define LIVE_COVER_DEFAULT          LIVE_COVER_PICK_FRAME

#define MEDIA_LIST_MAX              16u

/* ============================================================================
 * Freestanding Memory & String Primitives (Zero external libc / Zero-FPU)
 * ============================================================================ */

static void ff_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        while (n >= 16u) {
            uint32_t w0 = ((const uint32_t *)s)[0];
            uint32_t w1 = ((const uint32_t *)s)[1];
            uint32_t w2 = ((const uint32_t *)s)[2];
            uint32_t w3 = ((const uint32_t *)s)[3];
            ((uint32_t *)d)[0] = w0;
            ((uint32_t *)d)[1] = w1;
            ((uint32_t *)d)[2] = w2;
            ((uint32_t *)d)[3] = w3;
            d += 16u; s += 16u; n -= 16u;
        }
        while (n >= 4u) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4u; s += 4u; n -= 4u;
        }
    }
    while (n--) *d++ = *s++;
}

static inline uint32_t ff_rbit32(uint32_t v) {
#ifndef FMTFAC_HOST_TEST
    uint32_t r;
    __asm__("rbit %0, %1" : "=r"(r) : "r"(v));
    return r;
#else
    v = ((v & 0x55555555u) << 1) | ((v >> 1) & 0x55555555u);
    v = ((v & 0x33333333u) << 2) | ((v >> 2) & 0x33333333u);
    v = ((v & 0x0F0F0F0Fu) << 4) | ((v >> 4) & 0x0F0F0F0Fu);
    v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    return (v << 16) | (v >> 16);
#endif
}

static void ff_memset(void *dst, uint8_t val, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = val;
}

#ifndef FMTFAC_HOST_TEST
/* Satisfy GCC freestanding struct-copy / zero-init lowering without libgcc/libc */
void *memcpy(void *dst, const void *src, uint32_t n) {
    ff_memcpy(dst, src, n);
    return dst;
}
void *memset(void *dst, int val, uint32_t n) {
    ff_memset(dst, (uint8_t)val, n);
    return dst;
}
#endif

static int ff_memcmp(const void *a, const void *b, uint32_t n) {
    const uint8_t *p = (const uint8_t *)a;
    const uint8_t *q = (const uint8_t *)b;
    for (uint32_t i = 0u; i < n; ++i) {
        if (p[i] != q[i]) return (int)p[i] - (int)q[i];
    }
    return 0;
}

static uint32_t ff_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static void ff_strcpy(char *dst, const char *src, uint32_t cap) {
    if (cap == 0u) return;
    uint32_t i = 0u;
    if (src) {
        while (src[i] && i + 1u < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void ff_strcat(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    if (!s) return;
    while (*s && *pos + 1u < cap)
        dst[(*pos)++] = *s++;
    dst[*pos] = '\0';
}

static void ff_strcat_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char rev[12];
    uint32_t n = 0u;
    if (v == 0u) {
        rev[n++] = '0';
    } else {
        while (v > 0u && n < 12u) {
            rev[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = rev[--n];
    dst[*pos] = '\0';
}

static void ff_strcat_u32_pad(char *dst, uint32_t *pos, uint32_t cap, uint32_t v, uint32_t width) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u && n < 12u) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n < width && *pos + 1u < cap) {
        dst[(*pos)++] = '0';
        width--;
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = tmp[--n];
    dst[*pos] = '\0';
}

static char ff_toupper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static int ff_streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (ff_toupper(*a) != ff_toupper(*b)) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

static void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint64_t rd_be64(const uint8_t *p) {
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static void wr_be64(uint8_t *p, uint64_t v) {
    wr_be32(p, (uint32_t)(v >> 32));
    wr_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

/* ============================================================================
 * Streaming File I/O Layer (DC-S5 Direct Firmware FS / Host stdio Test Bridge)
 * ============================================================================ */

typedef struct {
    void * (*open_r)(const char *path);
    void * (*open_w)(const char *path);
    int    (*seek)(void *h, uint32_t pos);
    uint32_t (*read)(void *h, void *dst, uint32_t len);
    int    (*write)(void *h, const void *src, uint32_t len);
    void   (*close)(void *h);
    void   (*mkdir_p)(const char *dir);
} FmtIo;

/* Shared static .bss workspace (~200 KiB total, 32B DMA-aligned, zero heap!).
 * Union aliases 128 KiB contiguous big_copy over RW2's 137 KiB buffers -> 0 extra RAM! */
static uint8_t  s_dma_buf[DMA_BOUNCE_CAP]  __attribute__((aligned(32)));
static union {
    struct {
        uint8_t  io_copy[IO_CHUNK];
        uint8_t  io_out[IO_OUT_CHUNK];
        uint8_t  rw2_raw[2][8832];
        uint16_t rw2_pix[2][6072];
    } rw2;
    uint8_t big_copy[BIG_COPY_CHUNK];
} s_work __attribute__((aligned(128)));
#define s_io_copy (s_work.rw2.io_copy)
#define s_io_out  (s_work.rw2.io_out)
#define s_rw2_raw (s_work.rw2.rw2_raw)
#define s_rw2_pix (s_work.rw2.rw2_pix)
#define s_big_buf (s_work.big_copy)
static uint8_t  s_exif_buf[EXIF_BUF_CAP]   __attribute__((aligned(32)));
static uint8_t  s_shell_work[FMTFAC_S5M2_SHELL_SIZE] __attribute__((aligned(32)));
static volatile uint32_t s_prog_pct = 0u;
static volatile uint32_t s_abort_flag = 0u;

#ifndef FMTFAC_HOST_TEST
static const S5CoreApi *s_api = 0;

static void fmt_set_progress(uint32_t pct) {
    if (pct > 100u) pct = 100u;
    if (pct != s_prog_pct) {
        s_prog_pct = pct;
        /* Pure RAM flag post to Core 0 OSD compositor (verified 0x0683291C): real-time LiveView HUD! */
        if (s_api) s_api->fw_commit_ui();
    }
}
#else
static void fmt_set_progress(uint32_t pct) {
    s_prog_pct = (pct > 100u) ? 100u : pct;
}
#endif

#ifndef FMTFAC_HOST_TEST
static volatile uint32_t s_stopping;
static volatile uint8_t  s_rec_active;
static volatile uint32_t s_live_bg;   /* background (auto-drain) live compose in progress */
static volatile uint32_t s_preempt;   /* new capture started -> abort compose, retry later */
static volatile uint8_t  s_rec_any           = 0u; /* ANY DCIM video write open (also when s_live_auto=0) */
static volatile uint32_t s_rec_any_fd        = 0u;
static volatile uint32_t s_rec_any_tick      = 0u;
static uint32_t s_autodrain_fail;     /* consecutive auto-drain decode failures (stop after 3) */

/* Gate for Core 1 background SD I/O.
 *   1 = proceed (if a recording was in progress we waited for it to end),
 *   0 = ABORT current compose: a new capture (video write or still photo write) began
 *       while we were mid-conversion (s_preempt set by record_open_fd).
 * Never sleep/continue across a recording: the recorder mutates FAT + renames files,
 * so resuming a half-written fd is unsafe -> abort, clean partial output, retry later. */
static int fmt_wait_rec_idle(void) {
    int waited = 0;
    for (;;) {
        if (s_preempt || s_stopping) return 0;
        if (!(s_rec_active || s_rec_any || (*(const volatile uint8_t *)(uintptr_t)ADDR_MOVIE_REC_FLAG) != 0u))
            break;
        waited = 1;
        if (s_api && s_api->yield_ms) s_api->yield_ms(100u);
    }
    if (waited && s_api && s_api->yield_ms) {
        /* Brief settle breath so VCL recorder finishes closing/renaming .MDT -> .MOV/.MP4 */
        s_api->yield_ms(300u);
    }
    return (s_preempt || s_stopping) ? 0 : 1;
}

typedef uint32_t (*fw_fs_parse_t)(const char *, uint32_t *, const char **, uint16_t *);
typedef uint32_t (*fw_fs_open_t)(uint32_t, uint32_t *, const char *, uint32_t);
typedef uint32_t (*fw_fs_seek_t)(uint32_t, uint32_t, uint32_t);
typedef uint32_t (*fw_fs_rw_t)(uint32_t, void *, uint32_t, uint32_t, uint32_t, uint32_t *);
typedef uint32_t (*fw_fs_close_t)(uint32_t, uint32_t);
typedef int32_t  (*fw_fs_mkdir_t)(const char *);

static void *s5_io_open_r(const char *path) {
    if (!fmt_wait_rec_idle()) return 0;
    uint32_t drv = 0u, fd = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    if (((fw_fs_parse_t)(uintptr_t)FN_FS_PARSE_PATH)(path, &drv, &rel, &flag) != 0u)
        return 0;
    if (((fw_fs_open_t)(uintptr_t)FN_FS_OPEN)(drv, &fd, rel, S5_FS_READ_MODE) != 0u)
        return 0;
    return (void *)(uintptr_t)fd;
}

static void *s5_io_open_w(const char *path) {
    if (!fmt_wait_rec_idle()) return 0;
    uint32_t drv = 0u, fd = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    if (((fw_fs_parse_t)(uintptr_t)FN_FS_PARSE_PATH)(path, &drv, &rel, &flag) != 0u)
        return 0;
    fw_fs_open_t fn_open = (fw_fs_open_t)(uintptr_t)FN_FS_OPEN;
    if (fn_open(drv, &fd, rel, S5_FS_CREATE_MODE) != 0u) {
        if (fn_open(drv, &fd, rel, S5_FS_TRUNC_MODE) != 0u)
            return 0;
    }
    (void)((fw_fs_seek_t)(uintptr_t)FN_FS_SEEK)(fd, 0u, S5_FS_SEEK_SET);
    return (void *)(uintptr_t)fd;
}

static int s5_io_seek(void *h, uint32_t pos) {
    if (!fmt_wait_rec_idle()) return 0;
    return ((fw_fs_seek_t)(uintptr_t)FN_FS_SEEK)((uint32_t)(uintptr_t)h, pos, S5_FS_SEEK_SET) == 0u;
}

static uint32_t s5_io_read(void *h, void *dst, uint32_t len) {
    uint32_t fd = (uint32_t)(uintptr_t)h;
    uint8_t *out = (uint8_t *)dst;
    uint32_t total = 0u;
    fw_fs_rw_t fn_read = (fw_fs_rw_t)(uintptr_t)FN_FS_READ;

    /* Fast path: zero-copy 32B-aligned direct DMA up to 128 KiB bursts */
    if ((((uintptr_t)out | len) & 31u) == 0u) {
        while (total < len) {
            if (!fmt_wait_rec_idle()) return 0;
            uint32_t chunk = (len - total > BIG_COPY_CHUNK) ? BIG_COPY_CHUNK : (len - total);
            uint8_t *p = out + total;
            if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)p, chunk);
            uint32_t stat[2] = { 0u, 0u };
            if (fn_read(fd, p, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u) {
                /* 1x transient retry if camera shutter/recorder briefly held SD bus */
                if (!s_stopping && s_api && s_api->yield_ms) {
                    s_api->yield_ms(150u);
                    if (!fmt_wait_rec_idle()) return 0;
                    stat[0] = 0u; stat[1] = 0u;
                    if (fn_read(fd, p, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u)
                        break;
                } else {
                    break;
                }
            }
            if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)p, (stat[1] + 31u) & ~31u);
            total += stat[1];
            if (stat[1] < chunk) break;
        }
        return total;
    }

    while (total < len) {
        if (!fmt_wait_rec_idle()) return 0;
        uint32_t chunk = (len - total > DMA_BOUNCE_CAP) ? DMA_BOUNCE_CAP : (len - total);
        if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_dma_buf, (chunk + 31u) & ~31u);
        uint32_t stat[2] = { 0u, 0u };
        if (fn_read(fd, s_dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u) {
            if (!s_stopping && s_api && s_api->yield_ms) {
                s_api->yield_ms(150u);
                if (!fmt_wait_rec_idle()) return 0;
                stat[0] = 0u; stat[1] = 0u;
                if (fn_read(fd, s_dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u)
                    break;
            } else {
                break;
            }
        }
        if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_dma_buf, (stat[1] + 31u) & ~31u);
        ff_memcpy(out + total, s_dma_buf, stat[1]);
        total += stat[1];
        if (stat[1] < chunk) break;
    }
    return total;
}

static int s5_io_write(void *h, const void *src, uint32_t len) {
    uint32_t fd = (uint32_t)(uintptr_t)h;
    const uint8_t *in = (const uint8_t *)src;
    uint32_t off = 0u;
    fw_fs_rw_t fn_write = (fw_fs_rw_t)(uintptr_t)FN_FS_WRITE;

    /* Fast path: zero-copy 32B-aligned direct DMA write up to 128 KiB bursts */
    if (((uintptr_t)in & 31u) == 0u) {
        while (off < len) {
            if (!fmt_wait_rec_idle()) return 0;
            uint32_t chunk = (len - off > BIG_COPY_CHUNK) ? BIG_COPY_CHUNK : (len - off);
            const uint8_t *p = in + off;
            if (s_api) s_api->dcache_clean((uint32_t)(uintptr_t)p, (chunk + 31u) & ~31u);
            uint32_t stat[2] = { 0u, 0u };
            if (fn_write(fd, (void *)(uintptr_t)p, 0u, chunk, 0u, stat) != 0u || stat[1] != chunk) {
                if (!s_stopping && s_api && s_api->yield_ms) {
                    s_api->yield_ms(150u);
                    if (!fmt_wait_rec_idle()) return 0;
                    stat[0] = 0u; stat[1] = 0u;
                    if (fn_write(fd, (void *)(uintptr_t)p, 0u, chunk, 0u, stat) != 0u || stat[1] != chunk)
                        return 0;
                } else {
                    return 0;
                }
            }
            off += chunk;
        }
        return 1;
    }

    while (off < len) {
        if (!fmt_wait_rec_idle()) return 0;
        uint32_t chunk = (len - off > DMA_BOUNCE_CAP) ? DMA_BOUNCE_CAP : (len - off);
        ff_memcpy(s_dma_buf, in + off, chunk);
        if (s_api) s_api->dcache_clean((uint32_t)(uintptr_t)s_dma_buf, (chunk + 31u) & ~31u);
        uint32_t stat[2] = { 0u, 0u };
        if (fn_write(fd, s_dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] != chunk) {
            if (!s_stopping && s_api && s_api->yield_ms) {
                s_api->yield_ms(150u);
                if (!fmt_wait_rec_idle()) return 0;
                stat[0] = 0u; stat[1] = 0u;
                if (fn_write(fd, s_dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] != chunk)
                    return 0;
            } else {
                return 0;
            }
        }
        off += chunk;
    }
    return 1;
}

static void s5_io_close(void *h) {
    if (h) (void)((fw_fs_close_t)(uintptr_t)FN_FS_CLOSE)((uint32_t)(uintptr_t)h, 0u);
}

static void s5_io_mkdir(const char *dir) {
    (void)((fw_fs_mkdir_t)(uintptr_t)FN_FS_MKDIR)(dir);
}

static const FmtIo s_s5_io = {
    .open_r  = s5_io_open_r,
    .open_w  = s5_io_open_w,
    .seek    = s5_io_seek,
    .read    = s5_io_read,
    .write   = s5_io_write,
    .close   = s5_io_close,
    .mkdir_p = s5_io_mkdir,
};
#endif

static int io_read_at(const FmtIo *io, void *h, uint32_t off, void *dst, uint32_t len) {
    if (!io->seek(h, off)) return 0;
    return io->read(h, dst, len) == len;
}

static int io_copy_range_prog(
    const FmtIo *io, void *src, uint32_t src_off, void *dst, uint32_t len,
    uint32_t p_start, uint32_t p_span
) {
    if (!io->seek(src, src_off)) return 0;
    uint32_t done = 0u;
    uint32_t rem = len;
    uint32_t last_mb = 0u;
    while (rem > 0u) {
        if (s_abort_flag) return 0;
        uint32_t chunk = (rem > BIG_COPY_CHUNK) ? BIG_COPY_CHUNK : rem;
        if (io->read(src, s_big_buf, chunk) != chunk) return 0;
        if (!io->write(dst, s_big_buf, chunk)) return 0;
        done += chunk;
        rem  -= chunk;
        if (p_span > 0u && len > 0u && (done >> 20) != last_mb) {
            last_mb = done >> 20;
            uint32_t pct = p_start + (((done >> 10) * p_span) / ((len >> 10) | 1u));
            fmt_set_progress(pct);
        }
    }
    return 1;
}

static int io_copy_range(const FmtIo *io, void *src, uint32_t src_off, void *dst, uint32_t len) {
    return io_copy_range_prog(io, src, src_off, dst, len, 0u, 0u);
}

static int io_copy_to_eof_prog(
    const FmtIo *io, void *src, uint32_t src_off, void *dst, uint32_t *out_bytes,
    uint32_t est_bytes, uint32_t p_start, uint32_t p_span
) {
    if (!io->seek(src, src_off)) return 0;
    uint32_t total = 0u;
    uint32_t last_mb = 0u;
    for (;;) {
        if (s_abort_flag) return 0;
        uint32_t got = io->read(src, s_big_buf, BIG_COPY_CHUNK);
        if (got == 0u) break;
        if (!io->write(dst, s_big_buf, got)) return 0;
        total += got;
        if (p_span > 0u && est_bytes > 0u && (total >> 20) != last_mb) {
            last_mb = total >> 20;
            uint32_t frac = (total >= est_bytes) ? p_span : (((total >> 10) * p_span) / ((est_bytes >> 10) | 1u));
            fmt_set_progress(p_start + frac);
        }
    }
    if (out_bytes) *out_bytes = total;
    return 1;
}

static int io_copy_to_eof(const FmtIo *io, void *src, uint32_t src_off, void *dst, uint32_t *out_bytes) {
    return io_copy_to_eof_prog(io, src, src_off, dst, out_bytes, 0u, 0u, 0u);
}

/* ============================================================================
 * Path Helpers (Strict 8.3 Output Naming)
 * ============================================================================ */

static void path_extract_stem(const char *path, char *stem, uint32_t cap) {
    uint32_t len = ff_strlen(path);
    uint32_t base = len;
    while (base > 0u && path[base - 1u] != '\\' && path[base - 1u] != '/' && path[base - 1u] != ':')
        base--;
    uint32_t dot = len;
    for (uint32_t i = len; i > base; --i) {
        if (path[i - 1u] == '.') { dot = i - 1u; break; }
    }
    uint32_t n = 0u;
    for (uint32_t i = base; i < dot && n + 1u < cap && n < 8u; ++i)
        stem[n++] = ff_toupper(path[i]);
    if (n == 0u && cap > 1u) stem[n++] = 'F';
    stem[n] = '\0';
}

static char path_drive_letter(const char *path) {
    if (path && path[0] && path[1] == ':')
        return ff_toupper(path[0]);
    return 'A';
}

static void path_build_out(char drv_ch, const char *folder, const char *stem, const char *ext, char *out, uint32_t cap) {
    uint32_t pos = 0u;
    if (drv_ch && pos + 3u < cap) {
        out[pos++] = drv_ch;
        out[pos++] = ':';
        out[pos++] = '\\';
    }
    ff_strcat(out, &pos, cap, folder);
    ff_strcat(out, &pos, cap, "\\");
    ff_strcat(out, &pos, cap, stem);
    ff_strcat(out, &pos, cap, ext);
}

static void path_build_dir(char drv_ch, const char *folder, char *out, uint32_t cap) {
    uint32_t pos = 0u;
    if (drv_ch && pos + 3u < cap) {
        out[pos++] = drv_ch;
        out[pos++] = ':';
        out[pos++] = '\\';
    }
    ff_strcat(out, &pos, cap, folder);
}

/* ============================================================================
 * MODULE 1: Panasonic HLG Photo (.HSP) -> .HIF / .HEIC Lossless Re-Mux
 * (Bit-exact port of s5lab/crates/hsp/{lib,hevc,heif,exif}.rs, O(1) RAM)
 * ============================================================================ */

typedef struct {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    uint32_t val_off;
    uint32_t byte_len;
    uint8_t  inline_bytes[4];
} TiffEnt;

typedef struct {
    uint32_t file_off;
    uint32_t len;
} NalSlice;

static TiffEnt  s_ifd0_ents[MAX_IFD_ENTRIES];
static TiffEnt  s_exif_ents[MAX_IFD_ENTRIES];
static NalSlice s_hsp_slices[MAX_HSP_SLICES];
static uint8_t  s_hsp_vps[256];
static uint8_t  s_hsp_sps[256];
static uint8_t  s_hsp_pps[256];
static uint8_t  s_hsp_rbsp[256];
static uint8_t  s_hsp_hvcc[512];

static uint32_t tiff_type_size(uint16_t ft) {
    switch (ft) {
        case 1: case 2: case 6: case 7: return 1u;
        case 3: case 8:                 return 2u;
        case 4: case 9: case 11: case 13: return 4u;
        case 5: case 10: case 12:       return 8u;
        default:                        return 1u;
    }
}

static int tiff_read_ifd_stream(const FmtIo *io, void *h, uint32_t ifd_off, TiffEnt *ents, uint32_t max_ents, uint32_t *out_cnt) {
    uint8_t hdr[2];
    if (ifd_off == 0u || !io_read_at(io, h, ifd_off, hdr, 2u))
        return 0;
    uint32_t cnt = rd_le16(hdr);
    if (cnt == 0u || cnt > 1000u) return 0;
    uint32_t take = (cnt > max_ents) ? max_ents : cnt;
    uint8_t raw[12];
    for (uint32_t i = 0u; i < take; ++i) {
        if (!io_read_at(io, h, ifd_off + 2u + i * 12u, raw, 12u))
            return 0;
        ents[i].tag      = rd_le16(raw + 0);
        ents[i].type     = rd_le16(raw + 2);
        ents[i].count    = rd_le32(raw + 4);
        ents[i].val_off  = rd_le32(raw + 8);
        ents[i].byte_len = tiff_type_size(ents[i].type) * ents[i].count;
        ff_memcpy(ents[i].inline_bytes, raw + 8, 4u);
    }
    *out_cnt = take;
    return 1;
}

static const TiffEnt *tiff_find(const TiffEnt *ents, uint32_t cnt, uint16_t tag) {
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (ents[i].tag == tag) return &ents[i];
    }
    return 0;
}

static uint32_t tiff_ent_u32(const TiffEnt *e) {
    if (!e) return 0u;
    if (e->type == 3u) return rd_le16(e->inline_bytes);
    return e->val_off;
}

static int hsp_drop_ifd0(uint16_t tag) {
    switch (tag) {
        case 0x0103: case 0x0111: case 0x0117: case 0x0201: case 0x0202:
        case 0x02BC: case 0x8769: case 0x8825: case 0x9001: case 0x9002:
        case 0x9003: case 0x9004: case 0x9005:
            return 1;
        default:
            return 0;
    }
}

static int hsp_drop_exif(uint16_t tag) {
    switch (tag) {
        case 0x927C: case 0x8825: case 0x8769: case 0xA005:
            return 1;
        default:
            return 0;
    }
}

static void sort_ents_by_tag(TiffEnt *ents, uint32_t cnt) {
    for (uint32_t i = 1u; i < cnt; ++i) {
        TiffEnt key = ents[i];
        uint32_t j = i;
        while (j > 0u && ents[j - 1u].tag > key.tag) {
            ents[j] = ents[j - 1u];
            j--;
        }
        ents[j] = key;
    }
}

static uint32_t hsp_build_exif_tiff(
    const FmtIo *io, void *h,
    const TiffEnt *ifd0, uint32_t n0,
    const TiffEnt *exif, uint32_t n1,
    uint8_t *out, uint32_t cap
) {
    /* Filter IFD0 and ExifIFD in-place into s_ifd0_ents / s_exif_ents copies?
     * Caller passes s_ifd0_ents and s_exif_ents directly; compact in place. */
    TiffEnt *k0 = (TiffEnt *)ifd0;
    TiffEnt *k1 = (TiffEnt *)exif;
    uint32_t m0 = 0u, m1 = 0u;
    for (uint32_t i = 0u; i < n0; ++i) {
        if (!hsp_drop_ifd0(k0[i].tag) && k0[i].byte_len <= 1024u)
            k0[m0++] = k0[i];
    }
    for (uint32_t i = 0u; i < n1; ++i) {
        if (!hsp_drop_exif(k1[i].tag) && k1[i].byte_len <= 1024u)
            k1[m1++] = k1[i];
    }

    const uint32_t ifd0_off = 8u;
    uint32_t header0 = 2u + 12u * (m0 + 1u) + 4u;
    uint32_t vals0 = 0u;
    for (uint32_t i = 0u; i < m0; ++i) {
        if (k0[i].byte_len > 4u)
            vals0 += k0[i].byte_len + (k0[i].byte_len & 1u);
    }
    uint32_t exif_off = ifd0_off + header0 + vals0;

    if (m0 >= MAX_IFD_ENTRIES) return 0u;
    ff_memset(&k0[m0], 0u, sizeof(TiffEnt));
    k0[m0].tag = 0x8769u;
    k0[m0].type = 4u;
    k0[m0].count = 1u;
    k0[m0].val_off = exif_off;
    k0[m0].byte_len = 4u;
    wr_le32(k0[m0].inline_bytes, exif_off);
    m0++;

    sort_ents_by_tag(k0, m0);
    sort_ents_by_tag(k1, m1);

    uint32_t header1 = 2u + 12u * m1 + 4u;
    uint32_t vals1 = 0u;
    for (uint32_t i = 0u; i < m1; ++i) {
        if (k1[i].byte_len > 4u)
            vals1 += k1[i].byte_len + (k1[i].byte_len & 1u);
    }
    uint32_t total = exif_off + header1 + vals1;
    if (total > cap) return 0u;

    /* TIFF Header */
    out[0] = 'I'; out[1] = 'I';
    wr_le16(out + 2, 42u);
    wr_le32(out + 4, ifd0_off);

    /* Emit IFD0 */
    uint32_t pos = ifd0_off;
    uint32_t data_cur = ifd0_off + 2u + 12u * m0 + 4u;
    wr_le16(out + pos, (uint16_t)m0); pos += 2u;
    for (uint32_t i = 0u; i < m0; ++i) {
        wr_le16(out + pos + 0, k0[i].tag);
        wr_le16(out + pos + 2, k0[i].type);
        wr_le32(out + pos + 4, k0[i].count);
        if (k0[i].byte_len <= 4u) {
            ff_memset(out + pos + 8, 0u, 4u);
            ff_memcpy(out + pos + 8, k0[i].inline_bytes, k0[i].byte_len);
        } else {
            wr_le32(out + pos + 8, data_cur);
            if (!io_read_at(io, h, k0[i].val_off, out + data_cur, k0[i].byte_len))
                return 0u;
            data_cur += k0[i].byte_len;
            if (k0[i].byte_len & 1u) out[data_cur++] = 0u;
        }
        pos += 12u;
    }
    wr_le32(out + pos, 0u);

    /* Emit ExifIFD */
    pos = exif_off;
    data_cur = exif_off + header1;
    wr_le16(out + pos, (uint16_t)m1); pos += 2u;
    for (uint32_t i = 0u; i < m1; ++i) {
        wr_le16(out + pos + 0, k1[i].tag);
        wr_le16(out + pos + 2, k1[i].type);
        wr_le32(out + pos + 4, k1[i].count);
        if (k1[i].byte_len <= 4u) {
            ff_memset(out + pos + 8, 0u, 4u);
            ff_memcpy(out + pos + 8, k1[i].inline_bytes, k1[i].byte_len);
        } else {
            wr_le32(out + pos + 8, data_cur);
            if (!io_read_at(io, h, k1[i].val_off, out + data_cur, k1[i].byte_len))
                return 0u;
            data_cur += k1[i].byte_len;
            if (k1[i].byte_len & 1u) out[data_cur++] = 0u;
        }
        pos += 12u;
    }
    wr_le32(out + pos, 0u);
    return total;
}

/* HEVC SPS BitReader */
typedef struct {
    const uint8_t *data;
    uint32_t len;
    uint32_t pos;
    int err;
} HevcBr;

static uint32_t hevc_u(HevcBr *r, uint32_t bits) {
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < bits; ++i) {
        uint32_t bi = r->pos >> 3;
        if (bi >= r->len) { r->err = 1; return 0u; }
        uint32_t b = (r->data[bi] >> (7u - (r->pos & 7u))) & 1u;
        v = (v << 1) | b;
        r->pos++;
    }
    return v;
}

static uint32_t hevc_ue(HevcBr *r) {
    uint32_t zeros = 0u;
    while (!r->err && hevc_u(r, 1u) == 0u) {
        zeros++;
        if (zeros > 31u) { r->err = 1; return 0u; }
    }
    if (r->err) return 0u;
    uint32_t rest = (zeros == 0u) ? 0u : hevc_u(r, zeros);
    return ((1u << zeros) - 1u) + rest;
}

typedef struct {
    uint32_t max_sub_layers_minus1;
    uint32_t temporal_id_nesting;
    uint32_t profile_space;
    uint32_t tier_flag;
    uint32_t profile_idc;
    uint32_t compat_flags;
    uint8_t  constraint[6];
    uint32_t level_idc;
    uint32_t chroma_format_idc;
    uint32_t width;
    uint32_t height;
    uint32_t bit_depth_luma_minus8;
    uint32_t bit_depth_chroma_minus8;
} HevcSpsInfo;

static int hevc_parse_sps(const uint8_t *nal, uint32_t nal_len, HevcSpsInfo *out) {
    if (nal_len < 4u) return 0;
    uint32_t rlen = 0u;
    for (uint32_t i = 2u; i < nal_len && rlen < sizeof(s_hsp_rbsp); ) {
        if (i + 2u < nal_len && nal[i] == 0u && nal[i + 1u] == 0u && nal[i + 2u] == 3u) {
            if (rlen + 2u > sizeof(s_hsp_rbsp)) break;
            s_hsp_rbsp[rlen++] = 0u;
            s_hsp_rbsp[rlen++] = 0u;
            i += 3u;
        } else {
            s_hsp_rbsp[rlen++] = nal[i++];
        }
    }

    HevcBr r = { s_hsp_rbsp, rlen, 0u, 0 };
    ff_memset(out, 0u, sizeof(*out));
    (void)hevc_u(&r, 4u); /* vps_id */
    out->max_sub_layers_minus1 = hevc_u(&r, 3u);
    out->temporal_id_nesting   = hevc_u(&r, 1u);

    out->profile_space = hevc_u(&r, 2u);
    out->tier_flag     = hevc_u(&r, 1u);
    out->profile_idc   = hevc_u(&r, 5u);
    out->compat_flags  = hevc_u(&r, 32u);
    for (uint32_t i = 0u; i < 6u; ++i)
        out->constraint[i] = (uint8_t)hevc_u(&r, 8u);
    out->level_idc = hevc_u(&r, 8u);

    uint8_t sub_p[8] = { 0 }, sub_l[8] = { 0 };
    uint32_t msl = out->max_sub_layers_minus1;
    if (msl > 7u) return 0;
    for (uint32_t i = 0u; i < msl; ++i) {
        sub_p[i] = (uint8_t)hevc_u(&r, 1u);
        sub_l[i] = (uint8_t)hevc_u(&r, 1u);
    }
    if (msl > 0u) {
        for (uint32_t i = msl; i < 8u; ++i) (void)hevc_u(&r, 2u);
    }
    for (uint32_t i = 0u; i < msl; ++i) {
        if (sub_p[i]) {
            (void)hevc_u(&r, 8u);
            (void)hevc_u(&r, 32u);
            (void)hevc_u(&r, 32u);
            (void)hevc_u(&r, 16u);
        }
        if (sub_l[i]) (void)hevc_u(&r, 8u);
    }

    (void)hevc_ue(&r); /* sps_id */
    out->chroma_format_idc = hevc_ue(&r);
    if (out->chroma_format_idc == 3u) (void)hevc_u(&r, 1u);
    out->width  = hevc_ue(&r);
    out->height = hevc_ue(&r);
    if (hevc_u(&r, 1u)) {
        (void)hevc_ue(&r); (void)hevc_ue(&r);
        (void)hevc_ue(&r); (void)hevc_ue(&r);
    }
    out->bit_depth_luma_minus8   = hevc_ue(&r);
    out->bit_depth_chroma_minus8 = hevc_ue(&r);
    return !r.err && out->width > 0u && out->height > 0u;
}

static uint32_t hevc_build_hvcc(
    const uint8_t *vps, uint32_t vps_len,
    const uint8_t *sps, uint32_t sps_len,
    const uint8_t *pps, uint32_t pps_len,
    const HevcSpsInfo *info,
    uint8_t *out, uint32_t cap
) {
    uint32_t need = 23u + 3u * 5u + vps_len + sps_len + pps_len;
    if (need > cap) return 0u;
    uint32_t p = 0u;
    out[p++] = 1u;
    out[p++] = (uint8_t)(((info->profile_space & 3u) << 6) | ((info->tier_flag & 1u) << 5) | (info->profile_idc & 31u));
    wr_be32(out + p, info->compat_flags); p += 4u;
    ff_memcpy(out + p, info->constraint, 6u); p += 6u;
    out[p++] = (uint8_t)info->level_idc;
    out[p++] = 0xF0u; out[p++] = 0x00u;
    out[p++] = 0xFCu;
    out[p++] = (uint8_t)(0xFCu | (info->chroma_format_idc & 3u));
    out[p++] = (uint8_t)(0xF8u | (info->bit_depth_luma_minus8 & 7u));
    out[p++] = (uint8_t)(0xF8u | (info->bit_depth_chroma_minus8 & 7u));
    out[p++] = 0u; out[p++] = 0u;
    uint8_t num_layers = (uint8_t)((info->max_sub_layers_minus1 + 1u) & 7u);
    out[p++] = (uint8_t)(0x0Fu | (num_layers << 3) | ((info->temporal_id_nesting & 1u) << 2));
    out[p++] = 3u;

    const uint8_t *nals[3] = { vps, sps, pps };
    const uint32_t lens[3] = { vps_len, sps_len, pps_len };
    const uint8_t  tids[3] = { 32u, 33u, 34u };
    for (uint32_t i = 0u; i < 3u; ++i) {
        out[p++] = (uint8_t)(0x80u | tids[i]);
        wr_be16(out + p, 1u); p += 2u;
        wr_be16(out + p, (uint16_t)lens[i]); p += 2u;
        ff_memcpy(out + p, nals[i], lens[i]); p += lens[i];
    }
    return p;
}

/* Fast streaming Annex-B scanner: 128 KiB aligned bursts + 32-bit word zero-skip (-O2, bit-exact!) */
__attribute__((optimize("O2")))
static int hsp_scan_annexb_exact(
    const FmtIo *io, void *h, uint32_t stream_off, uint32_t stream_len,
    uint32_t *out_vps_len, uint32_t *out_sps_len, uint32_t *out_pps_len,
    uint32_t *out_slice_cnt
) {
    *out_vps_len = 0u; *out_sps_len = 0u; *out_pps_len = 0u; *out_slice_cnt = 0u;
    if (!io->seek(h, stream_off)) return 0;

    uint32_t vps_off = 0u, vps_len = 0u;
    uint32_t sps_off = 0u, sps_len = 0u;
    uint32_t pps_off = 0u, pps_len = 0u;
    uint32_t scnt = 0u;

    uint32_t cur_off = stream_off;
    uint32_t end_off = (stream_len > 0u) ? (stream_off + stream_len) : 0xFFFFFFFFu;
    int      in_nal = 0;
    uint32_t nal_start = 0u;
    uint8_t  nal_b0 = 0u;
    uint32_t zeros = 0u;

    while (cur_off < end_off) {
        uint32_t want = BIG_COPY_CHUNK;
        if (end_off != 0xFFFFFFFFu && end_off - cur_off < want)
            want = end_off - cur_off;
        uint32_t got = io->read(h, s_big_buf, want);
        if (got == 0u) break;

        uint32_t i = 0u;
        while (i < got) {
            /* Fast 4-byte word skip when no zero streak is active and nal_b0 is already captured */
            if (zeros == 0u && (!in_nal || (cur_off + i) > nal_start) && ((i & 3u) == 0u)) {
                while (i + 4u <= got) {
                    uint32_t w = *(const uint32_t *)(const void *)(s_big_buf + i);
                    if (((w - 0x01010101u) & ~w & 0x80808080u) != 0u) break;
                    i += 4u;
                }
                if (i >= got) break;
            }
            uint8_t b = s_big_buf[i];
            uint32_t pos = cur_off + i;
            i++;
            if (in_nal && pos == nal_start) nal_b0 = b;

            if (b == 0u) {
                zeros++;
            } else if (b == 1u && zeros >= 2u) {
                uint32_t sc_start = (zeros >= 3u) ? (pos - 3u) : (pos - 2u);
                if (in_nal && sc_start > nal_start) {
                    uint32_t nlen = sc_start - nal_start;
                    uint8_t ntype = (nal_b0 >> 1) & 0x3Fu;
                    if (ntype == 32u)      { vps_off = nal_start; vps_len = nlen; }
                    else if (ntype == 33u) { sps_off = nal_start; sps_len = nlen; }
                    else if (ntype == 34u) { pps_off = nal_start; pps_len = nlen; }
                    else if (ntype <= 31u && scnt < MAX_HSP_SLICES) {
                        s_hsp_slices[scnt].file_off = nal_start;
                        s_hsp_slices[scnt].len      = nlen;
                        scnt++;
                    }
                }
                zeros = 0u;
                in_nal = 1;
                nal_start = pos + 1u;
            } else {
                zeros = 0u;
            }
        }
        cur_off += got;
    }

    /* Final NAL up to cur_off */
    if (in_nal && cur_off > nal_start) {
        uint32_t nlen = cur_off - nal_start;
        uint8_t ntype = (nal_b0 >> 1) & 0x3Fu;
        if (ntype == 32u)      { vps_off = nal_start; vps_len = nlen; }
        else if (ntype == 33u) { sps_off = nal_start; sps_len = nlen; }
        else if (ntype == 34u) { pps_off = nal_start; pps_len = nlen; }
        else if (ntype <= 31u && scnt < MAX_HSP_SLICES) {
            s_hsp_slices[scnt].file_off = nal_start;
            s_hsp_slices[scnt].len      = nlen;
            scnt++;
        }
    }

    if (vps_len == 0u || sps_len == 0u || pps_len == 0u || scnt == 0u) return 0;
    if (vps_len > sizeof(s_hsp_vps) || sps_len > sizeof(s_hsp_sps) || pps_len > sizeof(s_hsp_pps)) return 0;
    if (!io_read_at(io, h, vps_off, s_hsp_vps, vps_len)) return 0;
    if (!io_read_at(io, h, sps_off, s_hsp_sps, sps_len)) return 0;
    if (!io_read_at(io, h, pps_off, s_hsp_pps, pps_len)) return 0;

    *out_vps_len = vps_len;
    *out_sps_len = sps_len;
    *out_pps_len = pps_len;
    *out_slice_cnt = scnt;
    return 1;
}

/* Helper to emit ISO-BMFF boxes into a byte buffer */
static uint32_t box_begin(uint8_t *buf, uint32_t pos, const char kind[4]) {
    wr_be32(buf + pos, 0u);
    ff_memcpy(buf + pos + 4u, kind, 4u);
    return pos + 8u;
}

static uint32_t fullbox_begin(uint8_t *buf, uint32_t pos, const char kind[4], uint8_t ver, uint32_t flags) {
    pos = box_begin(buf, pos, kind);
    buf[pos++] = ver;
    buf[pos++] = (uint8_t)((flags >> 16) & 0xFFu);
    buf[pos++] = (uint8_t)((flags >> 8) & 0xFFu);
    buf[pos++] = (uint8_t)(flags & 0xFFu);
    return pos;
}

static void box_end(uint8_t *buf, uint32_t start, uint32_t end) {
    wr_be32(buf + start, end - start);
}

static uint32_t heif_build_header(
    uint8_t *buf, uint32_t cap,
    uint32_t width, uint32_t height, uint32_t bit_depth,
    const uint8_t *hvcc, uint32_t hvcc_len,
    uint32_t image_data_len, uint32_t exif_tiff_len,
    int is_bt709, uint32_t xmp_item_len
) {
    if (cap < 2048u) return 0u;
    uint32_t p = 0u;
    const char *major = (bit_depth <= 8u) ? "heic" : "heix";

    /* ftyp */
    uint32_t s_ftyp = p;
    p = box_begin(buf, p, "ftyp");
    ff_memcpy(buf + p, major, 4u); p += 4u;
    wr_be32(buf + p, 0u); p += 4u;
    ff_memcpy(buf + p, "mif1", 4u); p += 4u;
    ff_memcpy(buf + p, major, 4u); p += 4u;
    if (bit_depth > 8u) {
        ff_memcpy(buf + p, "heic", 4u); p += 4u;
    }
    ff_memcpy(buf + p, "miaf", 4u); p += 4u;
    box_end(buf, s_ftyp, p);

    uint32_t has_exif = (exif_tiff_len > 0u) ? 1u : 0u;
    uint32_t has_xmp = (xmp_item_len > 0u) ? 1u : 0u;
    uint32_t item_cnt = 1u + has_exif + has_xmp;
    uint32_t xmp_id = has_exif ? 3u : 2u;
    uint32_t exif_item_len = has_exif ? (10u + exif_tiff_len) : 0u;

    /* meta (2 passes? No, patch iloc base offsets in-place right after meta completes!) */
    uint32_t s_meta = p;
    p = fullbox_begin(buf, p, "meta", 0u, 0u);

    /* hdlr */
    uint32_t s_hdlr = p;
    p = fullbox_begin(buf, p, "hdlr", 0u, 0u);
    wr_be32(buf + p, 0u); p += 4u;
    ff_memcpy(buf + p, "pict", 4u); p += 4u;
    ff_memset(buf + p, 0u, 13u); p += 13u;
    box_end(buf, s_hdlr, p);

    /* iloc */
    uint32_t s_iloc = p;
    p = fullbox_begin(buf, p, "iloc", 0u, 0u);
    buf[p++] = 0x44u; /* offset=4, length=4 */
    buf[p++] = 0x40u; /* base=4, index=0 */
    wr_be16(buf + p, (uint16_t)item_cnt); p += 2u;

    /* Item 1: primary hvc1 */
    wr_be16(buf + p, 1u); p += 2u;
    wr_be16(buf + p, 0u); p += 2u;
    uint32_t iloc_off1_pos = p;
    wr_be32(buf + p, 0u); p += 4u; /* base_offset patched below */
    wr_be16(buf + p, 1u); p += 2u; /* extent_count */
    wr_be32(buf + p, 0u); p += 4u; /* extent_offset */
    wr_be32(buf + p, image_data_len); p += 4u;

    uint32_t iloc_off2_pos = 0u;
    if (has_exif) {
        wr_be16(buf + p, 2u); p += 2u;
        wr_be16(buf + p, 0u); p += 2u;
        iloc_off2_pos = p;
        wr_be32(buf + p, 0u); p += 4u;
        wr_be16(buf + p, 1u); p += 2u;
        wr_be32(buf + p, 0u); p += 4u;
        wr_be32(buf + p, exif_item_len); p += 4u;
    }
    uint32_t iloc_off3_pos = 0u;
    if (has_xmp) {
        wr_be16(buf + p, (uint16_t)xmp_id); p += 2u;
        wr_be16(buf + p, 0u); p += 2u;
        iloc_off3_pos = p;
        wr_be32(buf + p, 0u); p += 4u;
        wr_be16(buf + p, 1u); p += 2u;
        wr_be32(buf + p, 0u); p += 4u;
        wr_be32(buf + p, xmp_item_len); p += 4u;
    }
    box_end(buf, s_iloc, p);

    /* iinf */
    uint32_t s_iinf = p;
    p = fullbox_begin(buf, p, "iinf", 0u, 0u);
    wr_be16(buf + p, (uint16_t)item_cnt); p += 2u;
    {
        uint32_t s_in = p;
        p = fullbox_begin(buf, p, "infe", 2u, 0u);
        wr_be16(buf + p, 1u); p += 2u;
        wr_be16(buf + p, 0u); p += 2u;
        ff_memcpy(buf + p, "hvc1", 4u); p += 4u;
        buf[p++] = 0u;
        box_end(buf, s_in, p);
    }
    if (has_exif) {
        uint32_t s_in = p;
        p = fullbox_begin(buf, p, "infe", 2u, 0u);
        wr_be16(buf + p, 2u); p += 2u;
        wr_be16(buf + p, 0u); p += 2u;
        ff_memcpy(buf + p, "Exif", 4u); p += 4u;
        buf[p++] = 0u;
        box_end(buf, s_in, p);
    }
    if (has_xmp) {
        uint32_t s_in = p;
        p = fullbox_begin(buf, p, "infe", 2u, 0u);
        wr_be16(buf + p, (uint16_t)xmp_id); p += 2u;
        wr_be16(buf + p, 0u); p += 2u;
        ff_memcpy(buf + p, "mime", 4u); p += 4u;
        buf[p++] = 0u; /* item_name */
        ff_memcpy(buf + p, "application/rdf+xml", 19u); p += 19u;
        buf[p++] = 0u; /* content_type */
        buf[p++] = 0u; /* content_encoding */
        box_end(buf, s_in, p);
    }
    box_end(buf, s_iinf, p);

    /* pitm */
    uint32_t s_pitm = p;
    p = fullbox_begin(buf, p, "pitm", 0u, 0u);
    wr_be16(buf + p, 1u); p += 2u;
    box_end(buf, s_pitm, p);

    /* iprp -> ipco + ipma */
    uint32_t s_iprp = p;
    p = box_begin(buf, p, "iprp");
    {
        uint32_t s_ipco = p;
        p = box_begin(buf, p, "ipco");

        uint32_t s_h = p;
        p = box_begin(buf, p, "hvcC");
        ff_memcpy(buf + p, hvcc, hvcc_len); p += hvcc_len;
        box_end(buf, s_h, p);

        uint32_t s_c = p;
        p = box_begin(buf, p, "colr");
        ff_memcpy(buf + p, "nclx", 4u); p += 4u;
        if (is_bt709) {
            wr_be16(buf + p, 1u); p += 2u; /* BT.709 primaries */
            wr_be16(buf + p, 1u); p += 2u; /* BT.709 transfer */
            wr_be16(buf + p, 1u); p += 2u; /* BT.709 matrix */
        } else {
            wr_be16(buf + p, 9u);  p += 2u; /* BT.2020 */
            wr_be16(buf + p, 18u); p += 2u; /* HLG */
            wr_be16(buf + p, 9u);  p += 2u; /* BT.2020 NCL */
        }
        buf[p++] = 0u;                  /* limited range */
        box_end(buf, s_c, p);

        uint32_t s_is = p;
        p = fullbox_begin(buf, p, "ispe", 0u, 0u);
        wr_be32(buf + p, width);  p += 4u;
        wr_be32(buf + p, height); p += 4u;
        box_end(buf, s_is, p);

        uint32_t s_px = p;
        p = fullbox_begin(buf, p, "pixi", 0u, 0u);
        buf[p++] = 3u;
        buf[p++] = (uint8_t)bit_depth;
        buf[p++] = (uint8_t)bit_depth;
        buf[p++] = (uint8_t)bit_depth;
        box_end(buf, s_px, p);

        if (!is_bt709) {
            /* clli (Content Light Level Information: 1000 nits MaxCLL, 400 nits MaxFALL -> HDR display hint) */
            uint32_t s_cl = p;
            p = box_begin(buf, p, "clli");
            wr_be16(buf + p, 1000u); p += 2u;
            wr_be16(buf + p,  400u); p += 2u;
            box_end(buf, s_cl, p);
        }

        box_end(buf, s_ipco, p);

        uint32_t s_ipma = p;
        p = fullbox_begin(buf, p, "ipma", 0u, 0u);
        wr_be32(buf + p, 1u); p += 4u;
        wr_be16(buf + p, 1u); p += 2u;
        buf[p++] = is_bt709 ? 4u : 5u;
        buf[p++] = 0x81u; buf[p++] = 0x02u; buf[p++] = 0x03u; buf[p++] = 0x04u;
        if (!is_bt709) buf[p++] = 0x05u;
        box_end(buf, s_ipma, p);
    }
    box_end(buf, s_iprp, p);

    /* iref (cdsc) */
    if (has_exif || has_xmp) {
        uint32_t s_iref = p;
        p = fullbox_begin(buf, p, "iref", 0u, 0u);
        if (has_exif) {
            uint32_t s_cdsc = p;
            p = box_begin(buf, p, "cdsc");
            wr_be16(buf + p, 2u); p += 2u;
            wr_be16(buf + p, 1u); p += 2u;
            wr_be16(buf + p, 1u); p += 2u;
            box_end(buf, s_cdsc, p);
        }
        if (has_xmp) {
            uint32_t s_cdsc = p;
            p = box_begin(buf, p, "cdsc");
            wr_be16(buf + p, (uint16_t)xmp_id); p += 2u;
            wr_be16(buf + p, 1u); p += 2u;
            wr_be16(buf + p, 1u); p += 2u;
            box_end(buf, s_cdsc, p);
        }
        box_end(buf, s_iref, p);
    }

    box_end(buf, s_meta, p);

    /* mdat header */
    uint32_t data_start = p + 8u;
    wr_be32(buf + iloc_off1_pos, data_start);
    if (has_exif)
        wr_be32(buf + iloc_off2_pos, data_start + image_data_len);
    if (has_xmp)
        wr_be32(buf + iloc_off3_pos, data_start + image_data_len + exif_item_len);

    uint32_t mdat_total = 8u + image_data_len + exif_item_len + xmp_item_len;
    wr_be32(buf + p, mdat_total);
    ff_memcpy(buf + p + 4u, "mdat", 4u);
    p += 8u;
    return p;
}

static int fmt_convert_hsp(const FmtIo *io, const char *src_path, const char *out_path, const char *fallback_path, char *actual_out, uint32_t out_cap) {
    void *in_h = io->open_r(src_path);
    if (!in_h) return -1;

    uint8_t thdr[8];
    if (!io_read_at(io, in_h, 0u, thdr, 8u) ||
        thdr[0] != 'I' || thdr[1] != 'I' || thdr[2] != '*' || thdr[3] != 0u) {
        io->close(in_h);
        return -2;
    }
    uint32_t ifd0_off = rd_le32(thdr + 4);
    uint32_t n0 = 0u, n1 = 0u;
    if (!tiff_read_ifd_stream(io, in_h, ifd0_off, s_ifd0_ents, MAX_IFD_ENTRIES, &n0)) {
        io->close(in_h);
        return -3;
    }
    const TiffEnt *e_off  = tiff_find(s_ifd0_ents, n0, 0x0111u);
    const TiffEnt *e_len  = tiff_find(s_ifd0_ents, n0, 0x9005u);
    const TiffEnt *e_exif = tiff_find(s_ifd0_ents, n0, 0x8769u);
    if (!e_off) {
        io->close(in_h);
        return -4;
    }
    uint32_t stream_off = tiff_ent_u32(e_off);
    uint32_t stream_len = e_len ? tiff_ent_u32(e_len) : 0u;

    uint32_t exif_tiff_len = 0u;
    if (e_exif) {
        uint32_t exif_off = tiff_ent_u32(e_exif);
        if (tiff_read_ifd_stream(io, in_h, exif_off, s_exif_ents, MAX_IFD_ENTRIES, &n1)) {
            exif_tiff_len = hsp_build_exif_tiff(io, in_h, s_ifd0_ents, n0, s_exif_ents, n1,
                                                s_exif_buf + 10u, EXIF_BUF_CAP - 10u);
        }
    }
    s_prog_pct = 15u;

    uint32_t vps_len = 0u, sps_len = 0u, pps_len = 0u, slice_cnt = 0u;
    if (!hsp_scan_annexb_exact(io, in_h, stream_off, stream_len, &vps_len, &sps_len, &pps_len, &slice_cnt)) {
        io->close(in_h);
        return -5;
    }
    s_prog_pct = 35u;

    HevcSpsInfo sps_info;
    if (!hevc_parse_sps(s_hsp_sps, sps_len, &sps_info)) {
        io->close(in_h);
        return -6;
    }
    uint32_t bit_depth = sps_info.bit_depth_luma_minus8 + 8u;
    if (sps_info.chroma_format_idc != 1u || (bit_depth != 10u && bit_depth != 12u)) {
        io->close(in_h);
        return -7;
    }

    uint32_t hvcc_len = hevc_build_hvcc(s_hsp_vps, vps_len, s_hsp_sps, sps_len, s_hsp_pps, pps_len,
                                        &sps_info, s_hsp_hvcc, sizeof(s_hsp_hvcc));
    if (hvcc_len == 0u) {
        io->close(in_h);
        return -8;
    }

    uint32_t img_len = 0u;
    for (uint32_t i = 0u; i < slice_cnt; ++i)
        img_len += 4u + s_hsp_slices[i].len;

    uint32_t hdr_len = heif_build_header(s_io_out, IO_CHUNK, sps_info.width, sps_info.height, bit_depth,
                                         s_hsp_hvcc, hvcc_len, img_len, exif_tiff_len, 0, 0u);
    if (hdr_len == 0u) {
        io->close(in_h);
        return -9;
    }

    const char *used_path = out_path;
    void *out_h = io->open_w(out_path);
    if (!out_h && fallback_path) {
        used_path = fallback_path;
        out_h = io->open_w(fallback_path);
    }
    if (!out_h) {
        io->close(in_h);
        return -10;
    }

    int ok = io->write(out_h, s_io_out, hdr_len);
    fmt_set_progress(25u);
    for (uint32_t i = 0u; ok && !s_abort_flag && i < slice_cnt; ++i) {
        uint8_t lbe[4];
        wr_be32(lbe, s_hsp_slices[i].len);
        ok = io->write(out_h, lbe, 4u) &&
             io_copy_range(io, in_h, s_hsp_slices[i].file_off, out_h, s_hsp_slices[i].len);
        fmt_set_progress(25u + ((i + 1u) * 70u) / slice_cnt);
    }
    if (ok && !s_abort_flag && exif_tiff_len > 0u) {
        /* Prefix 10-byte HEIF Exif header directly in s_exif_buf[0..9] for single contiguous DMA write */
        s_exif_buf[0] = 0u; s_exif_buf[1] = 0u; s_exif_buf[2] = 0u; s_exif_buf[3] = 6u;
        s_exif_buf[4] = 'E'; s_exif_buf[5] = 'x'; s_exif_buf[6] = 'i'; s_exif_buf[7] = 'f';
        s_exif_buf[8] = 0u; s_exif_buf[9] = 0u;
        ok = io->write(out_h, s_exif_buf, 10u + exif_tiff_len);
    }
    if (s_abort_flag) ok = 0;
    fmt_set_progress(100u);

    io->close(out_h);
    io->close(in_h);
    if (ok && actual_out) ff_strcpy(actual_out, used_path, out_cap);
    return ok ? 0 : -11;
}

/* ============================================================================
 * MODULE 2: Streaming DC-S5 .RW2 (RawFormat 6) -> DC-S5M2 .RW2 (RawFormat 8)
 * (2-pass streaming pana6 -> pana8, ~80 KiB RAM, zero 48 MB frame buffer!)
 * ============================================================================ */

/* Full-spec JPEG APP1 EXIF/MakerNote/XMP identity patcher for preview JPEGs (supports up to 65,535B APP1!):
 *   - Walks ALL JPEG segments up to SOS (handles APP0 JFIF or other markers before APP1 Exif!)
 *   - Uses 128 KiB s_big_buf so 20-45 KiB real DC-S5 APP1 (MakerNote + 160x120 thumbnail) NEVER falls back!
 *   - Zeroes old "DC-S5\0" string in-place after repointing IFD0[0x0110] -> "DC-S5M2\0" (0 residual DC-S5!)
 *   - Patches all 4 Panasonic MakerNote dialect stamps (0x0026="0420", 0x8000="0160", 0x8002=2, 0x8008=0)
 *   - Also scrubs any APP1 XMP segment containing "DC-S5" -> "DC-S5M2" */
static void patch_panasonic_makernote(uint8_t *tiff, uint32_t tiff_len, uint32_t mn_off, uint32_t mn_len) {
    if (mn_off + 14u > tiff_len || mn_len < 14u) return;
    if (ff_memcmp(tiff + mn_off, "Panasonic\0\0\0", 12u) != 0) return;
    uint32_t m_ifd = mn_off + 12u;
    uint32_t nm = rd_le16(tiff + m_ifd);
    for (uint32_t j = 0u; j < nm && m_ifd + 2u + (j + 1u) * 12u <= tiff_len; ++j) {
        uint8_t *me = tiff + m_ifd + 2u + j * 12u;
        uint16_t mt = rd_le16(me);
        if (mt == 0x0026u)      ff_memcpy(me + 8, "0420", 4u);
        else if (mt == 0x8000u) ff_memcpy(me + 8, "0160", 4u);
        else if (mt == 0x8002u) wr_le16(me + 8, 2u);
        else if (mt == 0x8008u) wr_le16(me + 8, 0u);
    }
}

static int jpeg_copy_patch_s5m2(
    const FmtIo *io, void *src_h, uint32_t src_off, uint32_t src_len,
    void *dst_h, uint32_t *out_written
) {
    uint8_t soi[2];
    if ((src_len > 0u && src_len < 64u) || !io_read_at(io, src_h, src_off, soi, 2u) || soi[0] != 0xFFu || soi[1] != 0xD8u)
        return 0;

    if (!io->write(dst_h, soi, 2u)) return 0;
    uint32_t written = 2u;
    uint32_t pos = 2u;
    uint32_t lim = (src_len > 0u) ? src_len : 0x7FFFFFFFu;

    /* Walk JPEG segments up to SOS (0xDA), patching APP1 Exif & APP1 XMP while copying others */
    while (pos + 4u <= lim) {
        uint8_t mh[4];
        if (!io_read_at(io, src_h, src_off + pos, mh, 4u) || mh[0] != 0xFFu)
            break;
        uint8_t marker = mh[1];
        if (marker == 0xFFu) {
            if (!io->write(dst_h, mh, 1u)) return 0;
            written++; pos++;
            continue;
        }
        if ((marker >= 0xD0u && marker <= 0xD9u) || marker == 0x01u) {
            if (!io->write(dst_h, mh, 2u)) return 0;
            written += 2u; pos += 2u;
            continue;
        }
        if (marker == 0xDAu) break; /* SOS: stream-copy rest of JPEG verbatim! */

        uint32_t seg_len = rd_be16(mh + 2);
        if (seg_len < 2u || pos + 2u + seg_len > lim) break;

        if (marker == 0xE1u && seg_len >= 16u && seg_len + 16u <= BIG_COPY_CHUNK) {
            uint8_t sig[30];
            uint32_t sig_want = (seg_len - 2u < 30u) ? (seg_len - 2u) : 30u;
            if (!io_read_at(io, src_h, src_off + pos + 4u, sig, sig_want)) return 0;

            if (sig_want >= 6u && ff_memcmp(sig, "Exif\0\0", 6u) == 0) {
                uint32_t tiff_len = seg_len - 8u;
                uint8_t *tbuf = s_big_buf;
                if (!io_read_at(io, src_h, src_off + pos + 10u, tbuf, tiff_len)) return 0;

                if (tiff_len >= 16u && tbuf[0] == 'I' && tbuf[1] == 'I' && rd_le16(tbuf + 2) == 42u) {
                    uint32_t ifd0 = rd_le32(tbuf + 4);
                    uint32_t exif_ifd = 0u;
                    if (ifd0 + 2u <= tiff_len) {
                        uint32_t n0 = rd_le16(tbuf + ifd0);
                        for (uint32_t i = 0u; i < n0 && ifd0 + 2u + (i + 1u) * 12u <= tiff_len; ++i) {
                            uint8_t *e = tbuf + ifd0 + 2u + i * 12u;
                            uint16_t tag = rd_le16(e);
                            if (tag == 0x0110u && tiff_len + 8u + 8u <= 65535u) {
                                /* Zero old model string bytes so ZERO residual "DC-S5" survives! */
                                uint32_t old_cnt = rd_le32(e + 4);
                                uint32_t old_off = rd_le32(e + 8);
                                if (old_cnt > 4u && old_off + old_cnt <= tiff_len)
                                    ff_memset(tbuf + old_off, 0u, old_cnt);
                                /* Point IFD0[0x0110] to newly appended "DC-S5M2\0" at end of TIFF */
                                wr_le16(e + 2, 2u); /* ASCII */
                                wr_le32(e + 4, 8u); /* "DC-S5M2\0" */
                                wr_le32(e + 8, tiff_len);
                                ff_memcpy(tbuf + tiff_len, "DC-S5M2\0", 8u);
                                tiff_len += 8u;
                            } else if (tag == 0x8769u) {
                                exif_ifd = rd_le32(e + 8);
                            } else if (tag == 0x927Cu) {
                                patch_panasonic_makernote(tbuf, tiff_len, rd_le32(e + 8), rd_le32(e + 4));
                            }
                        }
                    }
                    if (exif_ifd > 0u && exif_ifd + 2u <= tiff_len) {
                        uint32_t n1 = rd_le16(tbuf + exif_ifd);
                        for (uint32_t i = 0u; i < n1 && exif_ifd + 2u + (i + 1u) * 12u <= tiff_len; ++i) {
                            uint8_t *e = tbuf + exif_ifd + 2u + i * 12u;
                            if (rd_le16(e) == 0x927Cu) {
                                patch_panasonic_makernote(tbuf, tiff_len, rd_le32(e + 8), rd_le32(e + 4));
                                break;
                            }
                        }
                    }
                }
                uint8_t ahdr[10];
                ahdr[0] = 0xFFu; ahdr[1] = 0xE1u;
                wr_be16(ahdr + 2, (uint16_t)(tiff_len + 8u));
                ff_memcpy(ahdr + 4, "Exif\0\0", 6u);
                if (!io->write(dst_h, ahdr, 10u) || !io->write(dst_h, tbuf, tiff_len)) return 0;
                written += 10u + tiff_len;
                pos += 2u + seg_len;
                continue;
            }

            if (sig_want >= 29u && ff_memcmp(sig, "http://ns.adobe.com/xap/1.0/\0", 29u) == 0 &&
                seg_len <= 60000u) {
                /* Scrub any residual "DC-S5" (not followed by "M2") inside APP1 XMP */
                uint32_t xlen = seg_len - 2u;
                uint8_t *xin  = s_big_buf;
                uint8_t *xout = s_big_buf + 65536u;
                if (!io_read_at(io, src_h, src_off + pos + 4u, xin, xlen)) return 0;
                uint32_t op = 0u;
                for (uint32_t i = 0u; i < xlen && op + 8u < 65530u; ) {
                    if (i + 5u <= xlen && ff_memcmp(xin + i, "DC-S5", 5u) == 0 &&
                        !(i + 7u <= xlen && xin[i + 5] == 'M' && xin[i + 6] == '2')) {
                        ff_memcpy(xout + op, "DC-S5M2", 7u);
                        op += 7u; i += 5u;
                    } else {
                        xout[op++] = xin[i++];
                    }
                }
                uint8_t xhdr[4];
                xhdr[0] = 0xFFu; xhdr[1] = 0xE1u;
                wr_be16(xhdr + 2, (uint16_t)(op + 2u));
                if (!io->write(dst_h, xhdr, 4u) || !io->write(dst_h, xout, op)) return 0;
                written += 4u + op;
                pos += 2u + seg_len;
                continue;
            }
        }

        /* Copy non-target segment verbatim */
        if (!io_copy_range(io, src_h, src_off + pos, dst_h, 2u + seg_len)) return 0;
        written += 2u + seg_len;
        pos += 2u + seg_len;
    }

    if (src_len > 0u) {
        if (pos < src_len) {
            if (!io_copy_range(io, src_h, src_off + pos, dst_h, src_len - pos)) return 0;
            written += src_len - pos;
        }
    } else {
        uint32_t rem = 0u;
        if (!io_copy_to_eof(io, src_h, src_off + pos, dst_h, &rem)) return 0;
        written += rem;
    }
    *out_written = written;
    return (written >= 64u) ? 1 : 0;
}

static int rw2_is_structural(uint16_t tag) {
    switch (tag) {
        case 0x0001: case 0x0002: case 0x0003: case 0x0004: case 0x0005: case 0x0006: case 0x0007:
        case 0x000A: case 0x002D: case 0x002E: case 0x002F: case 0x0030: case 0x0031: case 0x0032:
        case 0x0039: case 0x003A: case 0x003B: case 0x0040: case 0x0041:
        case 0x0044: case 0x0045: case 0x0046: case 0x0047: case 0x0048:
        case 0x010F: case 0x0110: case 0x0118: case 0x0119: case 0x011B:
        case 0x011C: case 0x0126: case 0x0127: /* Preserve S5M2 native Gamma (1125) & 0x0126 (1)! */
        case 0x013B: case 0x02BC: case 0x8298: case 0x8769:
            return 1;
        default:
            return 0;
    }
}

static void rw2_transplant_ifd(
    const FmtIo *io, void *src_h,
    const TiffEnt *src_ents, uint32_t src_cnt,
    uint8_t *shell, uint32_t shell_ifd_off, int is_exif
) {
    uint32_t dst_cnt = rd_le16(shell + shell_ifd_off);
    for (uint32_t i = 0u; i < dst_cnt; ++i) {
        uint8_t *de = shell + shell_ifd_off + 2u + i * 12u;
        uint16_t tag = rd_le16(de + 0);
        if (!is_exif && rw2_is_structural(tag)) continue;
        if (tag == 0x8769u || tag == 0xA005u) continue;
        const TiffEnt *se = tiff_find(src_ents, src_cnt, tag);
        if (!se) continue;

        uint16_t d_type = rd_le16(de + 2);
        uint32_t d_cnt  = rd_le32(de + 4);
        uint32_t d_off  = rd_le32(de + 8);
        uint32_t d_sz   = tiff_type_size(d_type) * d_cnt;

        if (se->byte_len <= 4u && d_sz <= 4u) {
            wr_le16(de + 2, se->type);
            wr_le32(de + 4, se->count);
            ff_memset(de + 8, 0u, 4u);
            ff_memcpy(de + 8, se->inline_bytes, se->byte_len);
        } else if (se->byte_len > 4u && d_sz >= se->byte_len && d_off + d_sz <= FMTFAC_S5M2_SHELL_SIZE) {
            wr_le16(de + 2, se->type);
            wr_le32(de + 4, se->count);
            ff_memset(shell + d_off, 0u, d_sz);
            (void)io_read_at(io, src_h, se->val_off, shell + d_off, se->byte_len);
        }
    }
}

/* Decode a column block range [blk_start, blk_end) of Panasonic RawFormat 6 (14-bit: 11 pix/16B, 12-bit: 14 pix/16B).
 * Optimized: zero modulo/div, shift instead of mul, stripe-scoped decoding (2x less work!), -O2 hot loop. */
__attribute__((optimize("O2")))
static void pana6_decode_row_range(
    const uint8_t *raw_row, uint32_t blk_start, uint32_t blk_end,
    uint32_t pix_per_blk, uint16_t *out_row
) {
    uint32_t col = blk_start * pix_per_blk;
    for (uint32_t blk = blk_start; blk < blk_end; ++blk) {
        const uint8_t *p = raw_row + blk * 16u;
        uint32_t f[14];
        /* Reverse byte indexing w(i) = p[15 - i] matching pana6.rs:42-56 */
        f[0]  = ((uint32_t)p[15] << 6) | ((uint32_t)p[14] >> 2);
        f[1]  = ((((uint32_t)p[14] & 3u) << 12) | ((uint32_t)p[13] << 4) | ((uint32_t)p[12] >> 4)) & 0x3FFFu;
        f[2]  = ((uint32_t)p[12] >> 2) & 3u;
        f[3]  = (((uint32_t)p[12] & 3u) << 8) | (uint32_t)p[11];
        f[4]  = ((uint32_t)p[10] << 2) | ((uint32_t)p[9] >> 6);
        f[5]  = (((uint32_t)p[9] & 0x3Fu) << 4) | ((uint32_t)p[8] >> 4);
        f[6]  = ((uint32_t)p[8] >> 2) & 3u;
        f[7]  = (((uint32_t)p[8] & 3u) << 8) | (uint32_t)p[7];
        f[8]  = (((uint32_t)p[6] << 2) & 0x3FCu) | ((uint32_t)p[5] >> 6);
        f[9]  = (((uint32_t)p[5] << 4) | ((uint32_t)p[4] >> 4)) & 0x3FFu;
        f[10] = ((uint32_t)p[4] >> 2) & 3u;
        f[11] = (((uint32_t)p[4] & 3u) << 8) | (uint32_t)p[3];
        f[12] = ((((uint32_t)p[2] << 2) & 0x3FCu) | ((uint32_t)p[1] >> 6)) & 0x3FFu;
        f[13] = (((uint32_t)p[1] << 4) | ((uint32_t)p[0] >> 4)) & 0x3FFu;

        uint32_t cur = 0u;
        uint32_t oddeven[2] = { 0u, 0u };
        uint32_t nonzero[2] = { 0u, 0u };
        uint32_t shift = 0u;
        uint32_t pixel_base = 0u;
        uint32_t rem3 = 0u;

        for (uint32_t pix = 0u; pix < pix_per_blk; ++pix) {
            if (rem3 == 2u) {
                uint32_t base = f[cur++];
                if (base == 3u) base = 4u;
                pixel_base = 0x200u << base;
                shift = base;
                rem3 = 0u;
            } else {
                rem3++;
            }
            uint32_t ep = f[cur++];
            uint32_t lane = pix & 1u;
            if (oddeven[lane] != 0u) {
                ep <<= shift;
                if (pixel_base < 0x2000u && nonzero[lane] > pixel_base)
                    ep += nonzero[lane] - pixel_base;
                nonzero[lane] = ep;
            } else {
                oddeven[lane] = ep;
                if (ep != 0u) nonzero[lane] = ep;
                else ep = nonzero[lane];
            }
            out_row[col++] = (ep >= 15u) ? (uint16_t)(ep - 15u) : 0x3FFFu;
        }
    }
}

/* Sequential 64 KiB buffered RAW source reader (replaces 8,016 seek+read syscalls with ~1,076 sequential reads!) */
typedef struct {
    const FmtIo *io;
    void        *h;
    uint32_t     file_pos;
    uint32_t     buf_len;
    int          err;
} Rw2SrcStream;

static void rw2_src_init(Rw2SrcStream *st, const FmtIo *io, void *h, uint32_t start_off) {
    st->io = io;
    st->h = h;
    st->file_pos = start_off;
    st->buf_len = 0u;
    st->err = !io->seek(h, start_off);
}

static const uint8_t *rw2_src_get_row(Rw2SrcStream *st, uint32_t want_off, uint32_t row_bytes, uint8_t *scratch) {
    if (st->err) return 0;
    if (want_off >= st->file_pos && want_off + row_bytes <= st->file_pos + st->buf_len) {
        return s_io_copy + (want_off - st->file_pos);
    }
    if (want_off < st->file_pos) {
        if (!st->io->seek(st->h, want_off)) { st->err = 1; return 0; }
        st->file_pos = want_off;
        st->buf_len = st->io->read(st->h, s_io_copy, IO_CHUNK);
        if (st->buf_len < row_bytes) { st->err = 1; return 0; }
        return s_io_copy;
    }
    uint32_t buf_end = st->file_pos + st->buf_len;
    if (want_off < buf_end) {
        uint32_t tail = buf_end - want_off;
        ff_memcpy(scratch, s_io_copy + (want_off - st->file_pos), tail);
        uint32_t got = st->io->read(st->h, s_io_copy, IO_CHUNK);
        st->file_pos = buf_end;
        st->buf_len = got;
        uint32_t need = row_bytes - tail;
        if (got < need) { st->err = 1; return 0; }
        ff_memcpy(scratch + tail, s_io_copy, need);
        return scratch;
    }
    if (want_off > buf_end) {
        if (!st->io->seek(st->h, want_off)) { st->err = 1; return 0; }
        st->file_pos = want_off;
    } else {
        st->file_pos = buf_end;
    }
    st->buf_len = st->io->read(st->h, s_io_copy, IO_CHUNK);
    if (st->buf_len < row_bytes) { st->err = 1; return 0; }
    return s_io_copy;
}

/* Streaming 64-bit LSB-first pana8 BitWriter (1-cycle ARMv7 RBIT + 32-bit word flush, bit-identical to pana8.rs!) */
typedef struct {
    const FmtIo *io;
    void        *dst;
    uint8_t     *buf;
    uint32_t     buf_pos;
    uint32_t     total_bytes;
    uint64_t     bitbuf;
    uint32_t     bitcnt;
    int          err;
} Pana8Bw;

static void bw_flush(Pana8Bw *bw) {
    if (bw->buf_pos > 0u && !bw->err) {
        if (!bw->io->write(bw->dst, bw->buf, bw->buf_pos))
            bw->err = 1;
        bw->total_bytes += bw->buf_pos;
        bw->buf_pos = 0u;
    }
}

static uint32_t bw_finish(Pana8Bw *bw) {
    while (bw->bitcnt >= 8u) {
        bw->buf[bw->buf_pos++] = (uint8_t)bw->bitbuf;
        bw->bitbuf >>= 8;
        bw->bitcnt -= 8u;
        if (bw->buf_pos == IO_OUT_CHUNK) bw_flush(bw);
    }
    if (bw->bitcnt > 0u) {
        bw->buf[bw->buf_pos++] = (uint8_t)bw->bitbuf;
        bw->bitbuf = 0u;
        bw->bitcnt = 0u;
        if (bw->buf_pos == IO_OUT_CHUNK) bw_flush(bw);
    }
    bw_flush(bw);
    /* Pad to 8-byte boundary + 8 zero lookahead bytes */
    uint32_t pad = (8u - (bw->total_bytes & 7u)) & 7u;
    uint8_t zeros[16];
    ff_memset(zeros, 0u, 16u);
    if (!bw->err) {
        if (!bw->io->write(bw->dst, zeros, pad + 8u)) bw->err = 1;
        bw->total_bytes += pad + 8u;
    }
    return bw->total_bytes;
}

static volatile uint8_t s_last_rw2_was_hsp = 0u;

/* Hot inner stripe encoder compiled at -O2: pure 32-bit bit accumulator (zero 64-bit shifts!) + 1-cycle RBIT */
__attribute__((optimize("O2"), noinline))
static uint32_t rw2_encode_stripe(
    const FmtIo *io, void *src_h, void *dst_h,
    uint32_t si, uint32_t raw_off, uint32_t row_bytes,
    uint32_t src_top, uint32_t src_lft, uint32_t blocks_per_row, uint32_t pix_per_blk,
    const uint8_t *h_len, const uint32_t *h_rev, int *out_err
) {
    static const uint32_t S_LEFT[2]  = { 0u, 3136u };
    static const uint32_t S_WIDTH[2] = { 3136u, 2872u };
    uint32_t s_left = S_LEFT[si];
    uint32_t s_end  = s_left + S_WIDTH[si];

    /* Decode ONLY the source column blocks required by this stripe (~50% per stripe -> 1.0x total!) */
    uint32_t col_min = (si == 0u) ? src_lft : (src_lft + 3132u);
    uint32_t col_max = (si == 0u) ? (src_lft + 3131u) : (src_lft + 5999u);
    uint32_t blk_start = col_min / pix_per_blk;
    uint32_t blk_end   = (col_max / pix_per_blk) + 1u;
    if (blk_end > blocks_per_row) blk_end = blocks_per_row;
    uint32_t copy_col0 = blk_start * pix_per_blk;
    uint32_t copy_cnt  = (blk_end - blk_start) * pix_per_blk;

    Rw2SrcStream rst;
    rw2_src_init(&rst, io, src_h, raw_off + src_top * row_bytes);

    Pana8Bw bw;
    ff_memset(&bw, 0u, sizeof(bw));
    bw.io  = io;
    bw.dst = dst_h;
    bw.buf = s_io_out;

    uint32_t acc = 0u;
    uint32_t cnt = 0u;
    uint32_t buf_pos = 0u;
    uint8_t *out_buf = s_io_out;

    int32_t row_start[4] = { 0, 0, 0, 0 };
    uint32_t cached_sy[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };

#define P8_PUSH_BITS(VAL_, NB_) do { \
    uint32_t _v = (VAL_); \
    uint32_t _nb = (NB_); \
    acc |= (_v << cnt); \
    uint32_t _nc = cnt + _nb; \
    if (_nc >= 32u) { \
        *(uint32_t *)(void *)(out_buf + buf_pos) = acc; \
        buf_pos += 4u; \
        uint32_t _rem = _nc - 32u; \
        acc = (_rem != 0u) ? (_v >> (32u - cnt)) : 0u; \
        cnt = _rem; \
        if (buf_pos == IO_OUT_CHUNK) { \
            bw.buf_pos = buf_pos; \
            bw_flush(&bw); \
            buf_pos = 0u; \
        } \
    } else { \
        cnt = _nc; \
    } \
} while (0)

#define P8_ENCODE_DELTA(D_) do { \
    int32_t _d = (D_); \
    uint32_t _mag = (_d < 0) ? (uint32_t)(-_d) : (uint32_t)_d; \
    uint32_t _cat = (_mag == 0u) ? 0u : (32u - (uint32_t)__builtin_clz(_mag)); \
    if (_cat > 16u) _cat = 16u; \
    P8_PUSH_BITS(h_rev[_cat], h_len[_cat]); \
    if (_cat > 0u) { \
        uint32_t _pay = (_d < 0) ? (uint32_t)(_d + ((1 << _cat) - 1)) : (uint32_t)_d; \
        uint32_t _prev = ff_rbit32(_pay) >> (32u - _cat); \
        P8_PUSH_BITS(_prev, _cat); \
    } \
} while (0)

    for (uint32_t y = 0u; y < 4008u && !bw.err && !rst.err && !s_abort_flag; y += 2u) {
        if ((y & 127u) == 0u) {
            uint32_t p = (si == 0u) ? (5u + (y * 45u) / 4008u) : (50u + (y * 48u) / 4008u);
            fmt_set_progress(p);
        }
        uint32_t by0 = (y < 4u) ? 4u : ((y > 4003u) ? 4003u : y);
        uint32_t by1 = (y + 1u < 4u) ? 4u : ((y + 1u > 4003u) ? 4003u : (y + 1u));
        uint32_t sy[2] = { src_top + (by0 - 4u), src_top + (by1 - 4u) };

        for (uint32_t k = 0u; k < 2u; ++k) {
            if (sy[k] != cached_sy[k]) {
                if (k == 1u && sy[1] == sy[0]) {
                    ff_memcpy(s_rw2_pix[1] + copy_col0, s_rw2_pix[0] + copy_col0, copy_cnt * 2u);
                } else {
                    const uint8_t *raw_p = rw2_src_get_row(&rst, raw_off + sy[k] * row_bytes, row_bytes, s_rw2_raw[k]);
                    if (!raw_p) { bw.err = 1; break; }
                    pana6_decode_row_range(raw_p, blk_start, blk_end, pix_per_blk, s_rw2_pix[k]);
                }
                cached_sy[k] = sy[k];
            }
        }
        if (bw.err || rst.err) break;

        int32_t p0 = row_start[0], p1 = row_start[1], p2 = row_start[2], p3 = row_start[3];
        const uint16_t *r0 = s_rw2_pix[0];
        const uint16_t *r1 = s_rw2_pix[1];

        for (uint32_t x = s_left; x < s_end; x += 2u) {
            uint32_t sx0, sx1;
            if (__builtin_expect(x >= 4u && x <= 6002u, 1)) {
                sx0 = src_lft + (x - 4u);
                sx1 = sx0 + 1u;
            } else {
                uint32_t bx0 = (x < 4u) ? 4u : ((x > 6003u) ? 6003u : x);
                uint32_t bx1 = (x + 1u < 4u) ? 4u : ((x + 1u > 6003u) ? 6003u : (x + 1u));
                sx0 = src_lft + (bx0 - 4u);
                sx1 = src_lft + (bx1 - 4u);
            }

            int32_t v0 = (int32_t)r0[sx0];
            int32_t v1 = (int32_t)r1[sx0];
            int32_t v2 = (int32_t)r0[sx1];
            int32_t v3 = (int32_t)r1[sx1];

            int32_t d0 = v0 - p0, d1 = v1 - p1, d2 = v2 - p2, d3 = v3 - p3;
            p0 = v0; p1 = v1; p2 = v2; p3 = v3;
            if (__builtin_expect(x == s_left, 0)) {
                row_start[0] = v0; row_start[1] = v1; row_start[2] = v2; row_start[3] = v3;
            }

            P8_ENCODE_DELTA(d0);
            P8_ENCODE_DELTA(d1);
            P8_ENCODE_DELTA(d2);
            P8_ENCODE_DELTA(d3);
            if (__builtin_expect(bw.err, 0)) break;
        }
    }

#undef P8_ENCODE_DELTA
#undef P8_PUSH_BITS

    bw.buf_pos = buf_pos;
    bw.bitbuf  = (uint64_t)acc;
    bw.bitcnt  = cnt;
    if (rst.err) bw.err = 1;
    uint32_t len = bw_finish(&bw);
    *out_err = bw.err;
    return len;
}

static int fmt_convert_rw2_s5m2(
    const FmtIo *io, const char *src_path, const char *companion_jpg,
    const char *dst_path, int use_companion_jpg
) {
    void *src_h = io->open_r(src_path);
    if (!src_h) return -1;

    uint8_t thdr[8];
    if (!io_read_at(io, src_h, 0u, thdr, 8u) ||
        thdr[0] != 'I' || thdr[1] != 'I' || (thdr[2] != 'U' && thdr[2] != '*')) {
        io->close(src_h);
        return -2;
    }
    uint32_t ifd0_off = rd_le32(thdr + 4);
    uint32_t n0 = 0u, n1 = 0u;
    if (!tiff_read_ifd_stream(io, src_h, ifd0_off, s_ifd0_ents, MAX_IFD_ENTRIES, &n0)) {
        io->close(src_h);
        return -3;
    }

    uint32_t raw_w   = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0002u));
    uint32_t raw_h   = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0003u));
    uint32_t src_top = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0004u));
    uint32_t src_lft = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0005u));
    uint32_t src_bot = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0006u));
    uint32_t src_rgt = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0007u));
    uint32_t bits    = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x000Au));
    uint32_t raw_fmt = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x002Du));
    uint32_t raw_off = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0118u));
    if (bits == 0u) bits = 14u;

    /* Validate DC-S5 RawFormat 6 geometry (6072x4016, crop 6000x4000) */
    uint32_t pix_per_blk = (bits == 12u) ? 14u : 11u;
    if (raw_fmt == 8u || raw_w == 0u || raw_h == 0u || raw_w > 6072u || (raw_w % pix_per_blk) != 0u || raw_off == 0u) {
        io->close(src_h);
        return -4;
    }
    if (src_rgt <= src_lft || src_bot <= src_top ||
        (src_rgt - src_lft) != 6000u || (src_bot - src_top) != 4000u) {
        io->close(src_h);
        return -5;
    }
    uint32_t blocks_per_row = raw_w / pix_per_blk;
    uint32_t row_bytes = blocks_per_row * 16u;
    if (row_bytes > sizeof(s_rw2_raw[0])) {
        io->close(src_h);
        return -6;
    }

    const TiffEnt *e_small = tiff_find(s_ifd0_ents, n0, 0x002Eu);
    const TiffEnt *e_full  = tiff_find(s_ifd0_ents, n0, 0x0127u);
    const TiffEnt *e_exif  = tiff_find(s_ifd0_ents, n0, 0x8769u);
    uint32_t src_0126      = tiff_ent_u32(tiff_find(s_ifd0_ents, n0, 0x0126u));
    s_last_rw2_was_hsp     = (src_0126 == 2u) ? 1u : 0u;

    /* Copy audited 6 KiB S5M2 container skeleton & transplant shooting metadata */
    ff_memcpy(s_shell_work, FMTFAC_S5M2_SHELL, FMTFAC_S5M2_SHELL_SIZE);
    rw2_transplant_ifd(io, src_h, s_ifd0_ents, n0, s_shell_work, 24u, 0);
    if (e_exif) {
        if (tiff_read_ifd_stream(io, src_h, tiff_ent_u32(e_exif), s_exif_ents, MAX_IFD_ENTRIES, &n1))
            rw2_transplant_ifd(io, src_h, s_exif_ents, n1, s_shell_work, 3800u, 1);
    }

    /* Open output S5M2 RW2 */
    void *dst_h = io->open_w(dst_path);
    if (!dst_h) {
        io->close(src_h);
        return -7;
    }
    if (!io->write(dst_h, s_shell_work, FMTFAC_S5M2_SHELL_SIZE)) {
        io->close(dst_h); io->close(src_h);
        return -8;
    }
    uint32_t cursor = FMTFAC_S5M2_SHELL_SIZE;

    /* Write PREVIEW_SMALL (0x002E) with patched APP1 EXIF */
    uint32_t small_off = 0u, small_len = 0u;
    if (e_small && e_small->byte_len >= 64u) {
        small_off = cursor;
        if (!jpeg_copy_patch_s5m2(io, src_h, e_small->val_off, e_small->byte_len, dst_h, &small_len)) {
            io->close(dst_h); io->close(src_h);
            return -9;
        }
        cursor += small_len;
        if (cursor & 1u) { uint8_t z = 0u; (void)io->write(dst_h, &z, 1u); cursor++; }
    }

    /* Write PREVIEW_FULL (0x0127): prefer companion camera-encoded .JPG in 1 single pass (zero double-read!) */
    uint32_t full_off = 0u, full_len = 0u;
    if (use_companion_jpg && companion_jpg && companion_jpg[0]) {
        void *jpg_h = io->open_r(companion_jpg);
        if (jpg_h) {
            full_off = cursor;
            if (jpeg_copy_patch_s5m2(io, jpg_h, 0u, 0u, dst_h, &full_len) && full_len >= 64u) {
                cursor += full_len;
                if (cursor & 1u) { uint8_t z = 0u; (void)io->write(dst_h, &z, 1u); cursor++; }
            } else {
                full_off = 0u; full_len = 0u;
            }
            io->close(jpg_h);
        }
    }
    if (full_len == 0u && e_full && e_full->byte_len >= 64u) {
        full_off = cursor;
        if (jpeg_copy_patch_s5m2(io, src_h, e_full->val_off, e_full->byte_len, dst_h, &full_len)) {
            cursor += full_len;
            if (cursor & 1u) { uint8_t z = 0u; (void)io->write(dst_h, &z, 1u); cursor++; }
        } else {
            full_off = 0u; full_len = 0u;
        }
    }
    if (full_len == 0u && small_len > 0u) {
        /* Reuse patched small preview so LUMIX Lab always sees a valid 0x0127 JPEG */
        full_off = small_off;
        full_len = small_len;
    }

    /* 16-byte align before stripe 0 */
    uint32_t align_pad = (16u - (cursor & 15u)) & 15u;
    if (align_pad > 0u) {
        uint8_t z[16]; ff_memset(z, 0u, 16u);
        if (!io->write(dst_h, z, align_pad)) { io->close(dst_h); io->close(src_h); return -10; }
        cursor += align_pad;
    }

    /* Load 17-entry Huffman table from S5M2 shell @ 848 (0x0040) & pre-reverse for 1-cycle RBIT streaming */
    uint8_t  h_len[17];
    uint32_t h_rev[17];
    for (uint32_t i = 0u; i < 17u; ++i) {
        uint32_t v = rd_le32(s_shell_work + 848u + 2u + i * 4u);
        uint8_t  hl = (uint8_t)(v & 0xFFFFu);
        uint32_t hc = (uint32_t)(v >> 16);
        h_len[i] = hl;
        h_rev[i] = (hl > 0u) ? (ff_rbit32(hc) >> (32u - hl)) : 0u;
    }

    /* Fast Streaming pana6 -> pana8 (Stripe 0: left=0 w=3136, Stripe 1: left=3136 w=2872) */
    uint32_t stripe_off[2] = { 0u, 0u };
    uint32_t stripe_len[2] = { 0u, 0u };

    for (uint32_t si = 0u; si < 2u; ++si) {
        stripe_off[si] = cursor;
        int serr = 0;
        stripe_len[si] = rw2_encode_stripe(
            io, src_h, dst_h, si, raw_off, row_bytes,
            src_top, src_lft, blocks_per_row, pix_per_blk,
            h_len, h_rev, &serr);
        if (serr || s_abort_flag) {
            io->close(dst_h); io->close(src_h);
            return -11;
        }
        cursor += stripe_len[si];
    }
    fmt_set_progress(100u);

    /* Patch final offsets & bitcounts into S5M2 6 KiB header */
    uint32_t ifd_cnt = rd_le16(s_shell_work + 24u);
    for (uint32_t i = 0u; i < ifd_cnt; ++i) {
        uint8_t *e = s_shell_work + 26u + i * 12u;
        uint16_t tag = rd_le16(e);
        if (tag == 0x002Eu) { wr_le32(e + 4, small_len); wr_le32(e + 8, small_off); }
        else if (tag == 0x0127u) { wr_le32(e + 4, full_len); wr_le32(e + 8, full_off); }
        else if (tag == 0x0118u) { wr_le32(e + 8, stripe_off[0]); }
    }
    /* 0x0044 STRIPE_OFFSETS @ 954, 0x0046 STRIPE_BITCOUNTS @ 1054 */
    wr_le32(s_shell_work + 954u + 2u + 0u, stripe_off[0]);
    wr_le32(s_shell_work + 954u + 2u + 4u, stripe_off[1]);
    wr_le32(s_shell_work + 1054u + 2u + 0u, stripe_len[0] * 8u);
    wr_le32(s_shell_work + 1054u + 2u + 4u, stripe_len[1] * 8u);

    int ok = io->seek(dst_h, 0u) && io->write(dst_h, s_shell_work, FMTFAC_S5M2_SHELL_SIZE);
    io->close(dst_h);
    io->close(src_h);
    return ok ? 0 : -12;
}

/* ============================================================================
 * MODULE 3: Video (.MP4 / .MOV) -> Live Photo / Motion Photo (Zero Video Re-Encode)
 *   - Cover source: embedded PANA/udta JPEG OR paired/selected frame .JPG
 *   - Platform 0: Apple iOS Native Live Photo (.JPG + .MOV UUID + still-image-time)
 *   - Platform 1: Android / Xiaohongshu Motion Photo (single .JPG + XMP + appended MP4)
 *   - Platform 2: Both simultaneously
 * ============================================================================ */

/* Walk JPEG marker segments from soi_off to SOS (0xDA), then locate true EOI (FF D9) in scan data.
 * Fixes Panasonic .MP4 thumbnails whose DQT/DHT tables contain literal 0xFF 0xD9 bytes! */
static uint32_t mp4_measure_jpeg_at(const FmtIo *io, void *vid_h, uint32_t soi_off, uint32_t max_end) {
    uint32_t p = soi_off + 2u;
    int got_sof = 0, got_sos = 0;
    for (uint32_t seg = 0u; seg < 64u && p + 4u <= max_end; ++seg) {
        uint8_t hdr[4];
        if (!io_read_at(io, vid_h, p, hdr, 4u)) return 0u;
        if (hdr[0] != 0xFFu) return 0u;
        uint8_t mk = hdr[1];
        if (mk == 0xFFu) { p++; continue; }
        if (mk == 0xD9u) return (p + 2u) - soi_off;
        if (mk == 0xD8u || (mk >= 0xD0u && mk <= 0xD7u) || mk == 0x01u) { p += 2u; continue; }
        uint32_t slen = rd_be16(hdr + 2);
        if (slen < 2u || p + 2u + slen > max_end) return 0u;
        if (mk == 0xC0u || mk == 0xC2u) got_sof = 1;
        p += 2u + slen;
        if (mk == 0xDAu) { got_sos = 1; break; }
    }
    if (!got_sof || !got_sos) return 0u;

    /* Scan entropy-coded data after SOS for FF D9 (skipping stuffed FF 00!) */
    uint32_t cur = p;
    uint8_t prev = 0u;
    while (cur < max_end) {
        uint32_t want = (max_end - cur > 4096u) ? 4096u : (max_end - cur);
        if (!io_read_at(io, vid_h, cur, s_exif_buf, want)) return 0u;
        for (uint32_t i = 0u; i < want; ++i) {
            uint8_t b = s_exif_buf[i];
            if (prev == 0xFFu) {
                if (b == 0xD9u) {
                    return (cur + i + 1u) - soi_off;
                }
                if (b == 0x00u) { prev = 0u; continue; } /* stuffed literal 0xFF */
            }
            prev = b;
        }
        cur += want;
    }
    return 0u;
}

/* Scan non-mdat top-level MP4/MOV boxes for Panasonic embedded thumbnail JPEG */
static int mp4_find_embedded_jpeg(const FmtIo *io, void *vid_h, uint32_t *out_off, uint32_t *out_len) {
    *out_off = 0u; *out_len = 0u;
    uint32_t pos = 0u;
    uint8_t bhdr[16];
    for (uint32_t box_i = 0u; box_i < 64u; ++box_i) {
        if (!io->seek(vid_h, pos)) break;
        uint32_t g = io->read(vid_h, bhdr, 16u);
        if (g < 8u) break;
        uint32_t sz32 = rd_be32(bhdr);
        uint32_t hdr_sz = 8u;
        uint64_t bsz = sz32;
        if (sz32 == 1u && g == 16u) {
            bsz = ((uint64_t)rd_be32(bhdr + 8) << 32) | (uint64_t)rd_be32(bhdr + 12);
            hdr_sz = 16u;
        }
        if (bsz < hdr_sz || bsz > 0x7FFFFFFFu) break;

        /* Skip mdat; scan moov / uuid / meta / free / PANA / udta up to 512 KiB */
        if (ff_memcmp(bhdr + 4, "mdat", 4u) != 0 && bsz <= 524288u) {
            uint32_t scan_end = pos + (uint32_t)bsz;
            uint32_t cur = pos + hdr_sz;
            while (cur + 4u < scan_end) {
                uint32_t want = (scan_end - cur > IO_CHUNK) ? IO_CHUNK : (scan_end - cur);
                if (!io_read_at(io, vid_h, cur, s_io_copy, want)) break;
                for (uint32_t i = 0u; i + 3u < want; ++i) {
                    if (s_io_copy[i] == 0xFFu && s_io_copy[i + 1u] == 0xD8u && s_io_copy[i + 2u] == 0xFFu) {
                        uint8_t m = s_io_copy[i + 3u];
                        if ((m >= 0xE0u && m <= 0xEFu) || m == 0xDBu || m == 0xC4u || m == 0xC0u || m == 0xFEu) {
                            uint32_t soi_off = cur + i;
                            uint32_t jlen = mp4_measure_jpeg_at(io, vid_h, soi_off, scan_end);
                            if (jlen >= 1024u) {
                                *out_off = soi_off;
                                *out_len = jlen;
                                return 1;
                            }
                        }
                    }
                }
                if (want > 4u && cur + want < scan_end) cur += want - 3u;
                else cur += want;
            }
        }
        pos += (uint32_t)bsz;
    }
    return 0;
}

/* Fixed-size 1536-byte Universal Android + ColorOS 14/15/16 Motion Photo XMP APP1 packet
 * Byte-matched to genuine OPPO Find N3 ColorOS 16 Live Photo (pure MotionPhoto v2 + OpCamera v2,
 * NO <?xpacket?> wrapper, NO conflicting legacy MicroVideo v1 tags, NO MotionPhotoFeatureFlag!). */
#define XMP_APP1_PAYLOAD_LEN 1536u

static void build_motion_xmp_app1(uint8_t *out, uint32_t mp4_bytes, int platform) {
    (void)platform;
    /* FF E1 [len_be16 = 2 + 29 + 1280] "http://ns.adobe.com/xap/1.0/\0" [1280 B XMP packet] */
    out[0] = 0xFFu; out[1] = 0xE1u;
    wr_be16(out + 2, (uint16_t)(2u + 29u + XMP_APP1_PAYLOAD_LEN));
    ff_memcpy(out + 4, "http://ns.adobe.com/xap/1.0/\0", 29u);

    char *x = (char *)(out + 33u);
    uint32_t pos = 0u;
    ff_strcat(x, &pos, XMP_APP1_PAYLOAD_LEN,
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"Adobe XMP Core 5.1.0-jc003\">\n"
        "  <rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
        "    <rdf:Description rdf:about=\"\"\n"
        "        xmlns:GCamera=\"http://ns.google.com/photos/1.0/camera/\"\n"
        "        xmlns:OpCamera=\"http://ns.oplus.com/photos/1.0/camera/\"\n"
        "        xmlns:Container=\"http://ns.google.com/photos/1.0/container/\"\n"
        "        xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\"\n"
        "      GCamera:MotionPhoto=\"1\"\n"
        "      GCamera:MotionPhotoVersion=\"1\"\n"
        "      GCamera:MotionPhotoPresentationTimestampUs=\"33333\"\n"
        "      OpCamera:MotionPhotoPrimaryPresentationTimestampUs=\"33333\"\n"
        "      OpCamera:MotionPhotoOwner=\"oplus\"\n"
        "      OpCamera:OLivePhotoVersion=\"2\"\n"
        "      OpCamera:VideoLength=\"");
    ff_strcat_u32(x, &pos, XMP_APP1_PAYLOAD_LEN, mp4_bytes);
    ff_strcat(x, &pos, XMP_APP1_PAYLOAD_LEN,
        "\">\n"
        "      <Container:Directory>\n"
        "        <rdf:Seq>\n"
        "          <rdf:li rdf:parseType=\"Resource\">\n"
        "            <Container:Item\n"
        "              Item:Mime=\"image/jpeg\"\n"
        "              Item:Semantic=\"Primary\"\n"
        "              Item:Length=\"0\"\n"
        "              Item:Padding=\"0\"/>\n"
        "          </rdf:li>\n"
        "          <rdf:li rdf:parseType=\"Resource\">\n"
        "            <Container:Item\n"
        "              Item:Mime=\"video/mp4\"\n"
        "              Item:Semantic=\"MotionPhoto\"\n"
        "              Item:Length=\"");
    ff_strcat_u32(x, &pos, XMP_APP1_PAYLOAD_LEN, mp4_bytes);
    ff_strcat(x, &pos, XMP_APP1_PAYLOAD_LEN,
        "\"/>\n"
        "          </rdf:li>\n"
        "        </rdf:Seq>\n"
        "      </Container:Directory>\n"
        "    </rdf:Description>\n"
        "  </rdf:RDF>\n"
        "</x:xmpmeta>\n");
    while (pos < XMP_APP1_PAYLOAD_LEN) x[pos++] = ' ';
}

/* XMP metadata item for an Android HEIC Motion Photo.  Padding is the 8-byte
 * size+type header of the top-level `mpvd` box that follows the HEIC image;
 * the video bytes live inside that box (Android Motion Photo format 1.0,
 * ISOBMFF-image-specific behavior). */
#define MOTION_XMP_HEIC_LEN 1536u
static uint8_t s_live_xmp[MOTION_XMP_HEIC_LEN] __attribute__((aligned(32)));

static uint32_t build_motion_xmp_heic_xml(uint8_t *out, uint32_t cap, uint32_t mp4_bytes) {
    char *x = (char *)out;
    uint32_t pos = 0u;
    if (cap < 512u) return 0u;
    ff_strcat(x, &pos, cap,
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"Adobe XMP Core 5.1.0-jc003\">\n"
        "  <rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
        "    <rdf:Description rdf:about=\"\"\n"
        "        xmlns:Camera=\"http://ns.google.com/photos/1.0/camera/\"\n"
        "        xmlns:Container=\"http://ns.google.com/photos/1.0/container/\"\n"
        "        xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\"\n"
        "      Camera:MotionPhoto=\"1\"\n"
        "      Camera:MotionPhotoVersion=\"1\"\n"
        "      Camera:MotionPhotoPresentationTimestampUs=\"0\"\n"
        "      Container:Version=\"1\">\n"
        "      <Container:Directory>\n"
        "        <rdf:Seq>\n"
        "          <rdf:li rdf:parseType=\"Resource\">\n"
        "            <Container:Item\n"
        "              Item:Mime=\"image/heic\"\n"
        "              Item:Semantic=\"Primary\"\n"
        "              Item:Length=\"0\"\n"
        "              Item:Padding=\"8\"/>\n"
        "          </rdf:li>\n"
        "          <rdf:li rdf:parseType=\"Resource\">\n"
        "            <Container:Item\n"
        "              Item:Mime=\"video/mp4\"\n"
        "              Item:Semantic=\"MotionPhoto\"\n"
        "              Item:Length=\"");
    ff_strcat_u32(x, &pos, cap, mp4_bytes);
    ff_strcat(x, &pos, cap,
        "\"/>\n"
        "          </rdf:li>\n"
        "        </rdf:Seq>\n"
        "      </Container:Directory>\n"
        "    </rdf:Description>\n"
        "  </rdf:RDF>\n"
        "</x:xmpmeta>\n");
    if (pos >= cap) return 0u;
    while (pos < cap) x[pos++] = ' ';
    return cap;
}

/* Build a minimal valid APP1 Exif segment carrying lowercase UserComment="ASCII\0\0\0oplus_8388608" (cnt=21, verified on ColorOS 16!) */
static uint32_t build_oppo_minimal_exif(uint8_t *out) {
    /* TIFF LE: hdr(8) + IFD0(2+12+4=18 @ 8) + ExifIFD(2+12+4=18 @ 26) + UserComment(21+1pad=22 @ 44) = 66B */
    static const uint8_t k_uc[22] = {
        'A','S','C','I','I',0,0,0,
        'o','p','l','u','s','_','8','3','8','8','6','0','8',0
    };
    uint32_t tiff_len = 66u;
    out[0] = 0xFFu; out[1] = 0xE1u;
    wr_be16(out + 2, (uint16_t)(8u + tiff_len));
    ff_memcpy(out + 4, "Exif\0\0", 6u);
    uint8_t *t = out + 10u;
    t[0] = 'I'; t[1] = 'I'; wr_le16(t + 2, 42u); wr_le32(t + 4, 8u);
    /* IFD0 @ 8: 1 entry -> ExifIFD (0x8769) @ 26 */
    wr_le16(t + 8, 1u);
    wr_le16(t + 10, 0x8769u); wr_le16(t + 12, 4u); wr_le32(t + 14, 1u); wr_le32(t + 18, 26u);
    wr_le32(t + 22, 0u);
    /* ExifIFD @ 26: 1 entry -> UserComment (0x9286) @ 44 */
    wr_le16(t + 26, 1u);
    wr_le16(t + 28, 0x9286u); wr_le16(t + 30, 7u); wr_le32(t + 32, 21u); wr_le32(t + 36, 44u);
    wr_le32(t + 40, 0u);
    ff_memcpy(t + 44, k_uc, 22u);
    return 10u + tiff_len;
}

/* Inject ColorOS 14/15/16 whitelist EXIF UserComment (lowercase "ASCII\0\0\0oplus_8388608", cnt=21, verified on Find N3 ColorOS 16!) */
static uint32_t patch_oppo_exif_usercomment(uint8_t *tbuf, uint32_t tiff_len, uint32_t cap) {
    static const uint8_t k_uc[22] = {
        'A','S','C','I','I',0,0,0,
        'o','p','l','u','s','_','8','3','8','8','6','0','8',0
    };
    if (tiff_len < 16u || tbuf[0] != 'I' || tbuf[1] != 'I' || rd_le16(tbuf + 2) != 42u)
        return tiff_len;
    uint32_t ifd0 = rd_le32(tbuf + 4);
    if (ifd0 + 2u > tiff_len) return tiff_len;
    uint32_t c0 = rd_le16(tbuf + ifd0);
    if (ifd0 + 2u + c0 * 12u > tiff_len) return tiff_len;

    uint32_t exif_ent_pos = 0u, exif_off = 0u;
    for (uint32_t i = 0u; i < c0; ++i) {
        uint32_t ep = ifd0 + 2u + i * 12u;
        if (rd_le16(tbuf + ep) == 0x8769u) {
            exif_ent_pos = ep;
            exif_off = rd_le32(tbuf + ep + 8u);
            break;
        }
    }
    if (!exif_off || exif_off + 2u > tiff_len) return tiff_len;
    uint32_t ce = rd_le16(tbuf + exif_off);
    if (exif_off + 2u + ce * 12u > tiff_len) return tiff_len;

    /* Case 1: UserComment (0x9286) already exists -> point it to appended "ASCII\0\0\0oplus_8388608" */
    for (uint32_t i = 0u; i < ce; ++i) {
        uint32_t ep = exif_off + 2u + i * 12u;
        if (rd_le16(tbuf + ep) == 0x9286u) {
            uint32_t uc_off = (tiff_len + 1u) & ~1u;
            if (uc_off + 22u <= cap) {
                if (uc_off > tiff_len) tbuf[tiff_len] = 0u;
                ff_memcpy(tbuf + uc_off, k_uc, 22u);
                wr_le16(tbuf + ep + 2u, 7u);
                wr_le32(tbuf + ep + 4u, 21u);
                wr_le32(tbuf + ep + 8u, uc_off);
                return uc_off + 22u;
            }
            return tiff_len;
        }
    }

    /* Case 2: Relocate ExifIFD to end of TIFF with +1 entry for 0x9286 (keeps all MakerNote offsets untouched!) */
    uint32_t new_exif = (tiff_len + 1u) & ~1u;
    uint32_t new_ifd_sz = 2u + (ce + 1u) * 12u + 4u;
    uint32_t uc_off = new_exif + new_ifd_sz;
    if (uc_off + 22u > cap) return tiff_len;

    if (new_exif > tiff_len) tbuf[tiff_len] = 0u;
    wr_le16(tbuf + new_exif, (uint16_t)(ce + 1u));
    uint32_t dst_p = new_exif + 2u;
    int inserted = 0;
    for (uint32_t i = 0u; i < ce; ++i) {
        const uint8_t *se = tbuf + exif_off + 2u + i * 12u;
        uint16_t tag = rd_le16(se);
        if (!inserted && tag > 0x9286u) {
            wr_le16(tbuf + dst_p + 0u, 0x9286u);
            wr_le16(tbuf + dst_p + 2u, 7u);
            wr_le32(tbuf + dst_p + 4u, 21u);
            wr_le32(tbuf + dst_p + 8u, uc_off);
            dst_p += 12u;
            inserted = 1;
        }
        ff_memcpy(tbuf + dst_p, se, 12u);
        dst_p += 12u;
    }
    if (!inserted) {
        wr_le16(tbuf + dst_p + 0u, 0x9286u);
        wr_le16(tbuf + dst_p + 2u, 7u);
        wr_le32(tbuf + dst_p + 4u, 21u);
        wr_le32(tbuf + dst_p + 8u, uc_off);
        dst_p += 12u;
    }
    wr_le32(tbuf + dst_p, 0u);
    ff_memcpy(tbuf + uc_off, k_uc, 22u);
    wr_le32(tbuf + exif_ent_pos + 8u, new_exif);
    return uc_off + 22u;
}

/* Check whether a QuickTime trak box inside moov uses an Android-incompatible sample format
 * (Panasonic .MOV uses 'twos' big-endian LPCM audio + 'tmcd' timecode which Android MPEG4Extractor rejects!) */
static int mp4_trak_is_qt_incompatible(const FmtIo *io, void *vid_h, uint32_t trak_off, uint32_t trak_sz) {
    uint32_t end = trak_off + trak_sz;
    uint32_t cur = trak_off + 8u;
    while (cur < end) {
        uint32_t want = (end - cur > IO_CHUNK) ? IO_CHUNK : (end - cur);
        if (!io_read_at(io, vid_h, cur, s_io_copy, want)) break;
        for (uint32_t i = 0u; i + 20u <= want; ++i) {
            if (s_io_copy[i] == 's' && s_io_copy[i + 1] == 't' &&
                s_io_copy[i + 2] == 's' && s_io_copy[i + 3] == 'd') {
                const uint8_t *cc = s_io_copy + i + 16u;
                if (ff_memcmp(cc, "twos", 4u) == 0 || ff_memcmp(cc, "sowt", 4u) == 0 ||
                    ff_memcmp(cc, "lpcm", 4u) == 0 || ff_memcmp(cc, "in24", 4u) == 0 ||
                    ff_memcmp(cc, "in32", 4u) == 0 || ff_memcmp(cc, "fl32", 4u) == 0 ||
                    ff_memcmp(cc, "tmcd", 4u) == 0)
                    return 1;
                return 0;
            }
        }
        if (want >= 20u) {
            uint32_t back = (cur + want < end) ? 20u : 0u;
            cur += want - back;
        } else {
            cur += want;
        }
    }
    return 0;
}

/* Write a zero-filled 'free' box of exact byte length `sz` (>= 8) */
static int io_write_free_box(const FmtIo *io, void *dst_h, uint32_t sz) {
    if (sz < 8u) return 0;
    uint8_t hdr[8];
    wr_be32(hdr + 0, sz);
    ff_memcpy(hdr + 4, "free", 4u);
    if (!io->write(dst_h, hdr, 8u)) return 0;
    uint32_t rem = sz - 8u;
    if (rem > 0u) {
        uint32_t zlen = (rem < IO_CHUNK) ? rem : IO_CHUNK;
        ff_memset(s_io_copy, 0u, zlen);
        while (rem > 0u) {
            uint32_t w = (rem < zlen) ? rem : zlen;
            if (!io->write(dst_h, s_io_copy, w)) return 0;
            rem -= w;
        }
    }
    return 1;
}

/* Copy a cover JPEG body from start_off and trim any Panasonic trailing padding AFTER final FF D9 (EOI)!
 * Android Motion Photo parsers expect MP4 'ftyp' immediately after JPEG EOI (0 bytes gap). */
static int io_copy_jpeg_clean_eoi(const FmtIo *io, void *cov_h, uint32_t start_off, uint32_t cov_end, void *dst_h) {
    if (cov_end > 0u) {
        uint32_t end_off = cov_end;
        uint32_t span = (cov_end > start_off) ? (cov_end - start_off) : 0u;
        uint32_t tail_sz = (span > 512u) ? 512u : span;
        if (tail_sz >= 2u && io_read_at(io, cov_h, cov_end - tail_sz, s_io_copy, tail_sz)) {
            for (int32_t i = (int32_t)tail_sz - 2; i >= 0; --i) {
                if (s_io_copy[i] == 0xFFu && s_io_copy[i + 1] == 0xD9u) {
                    end_off = (cov_end - tail_sz) + (uint32_t)i + 2u;
                    break;
                }
            }
        }
        return (end_off > start_off) ? io_copy_range(io, cov_h, start_off, dst_h, end_off - start_off) : 1;
    }

    /* Standalone SD-card .JPG: hold back last 1024 B so we trim Panasonic ~261B post-EOI padding in 1 pass! */
    if (!io->seek(cov_h, start_off)) return 0;
    uint32_t hold = 0u;
    const uint32_t HOLD_CAP = 1024u;
    for (;;) {
        uint32_t g = io->read(cov_h, s_big_buf + hold, BIG_COPY_CHUNK - hold);
        uint32_t tot = hold + g;
        if (g == 0u) {
            uint32_t emit = tot;
            for (int32_t i = (int32_t)tot - 2; i >= 0; --i) {
                if (s_big_buf[i] == 0xFFu && s_big_buf[i + 1] == 0xD9u) {
                    emit = (uint32_t)i + 2u;
                    break;
                }
            }
            if (emit > 0u && !io->write(dst_h, s_big_buf, emit)) return 0;
            return 1;
        }
        if (tot > HOLD_CAP) {
            uint32_t flush_n = tot - HOLD_CAP;
            if (!io->write(dst_h, s_big_buf, flush_n)) return 0;
            ff_memcpy(s_big_buf, s_big_buf + flush_n, HOLD_CAP);
            hold = HOLD_CAP;
        } else {
            hold = tot;
        }
    }
}

/* Helper: relocate all stco (32-bit) and co64 (64-bit) chunk offsets inside an in-memory moov buffer by `delta`.
 * Iterative small fixed stack -> zero recursion, tiny stack footprint! */
static void mp4_moov_patch_chunk_offsets(uint8_t *buf, uint32_t moov_len, int64_t delta) {
    uint32_t stk_s[16], stk_e[16];
    uint32_t sp = 0u;
    stk_s[sp] = 8u;
    stk_e[sp] = moov_len;
    sp++;

    while (sp > 0u) {
        sp--;
        uint32_t p = stk_s[sp];
        uint32_t end = stk_e[sp];
        while (p + 8u <= end) {
            uint32_t sz = rd_be32(buf + p);
            if (sz < 8u || p + sz > end) break;
            const uint8_t *bt = buf + p + 4u;
            if (ff_memcmp(bt, "stco", 4u) == 0 && sz >= 16u) {
                uint32_t cnt = rd_be32(buf + p + 12u);
                uint32_t max_c = (sz - 16u) / 4u;
                if (cnt > max_c) cnt = max_c;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t off = p + 16u + i * 4u;
                    int64_t nv = (int64_t)rd_be32(buf + off) + delta;
                    if (nv >= 0 && nv <= 0xFFFFFFFFLL)
                        wr_be32(buf + off, (uint32_t)nv);
                }
            } else if (ff_memcmp(bt, "co64", 4u) == 0 && sz >= 16u) {
                uint32_t cnt = rd_be32(buf + p + 12u);
                uint32_t max_c = (sz - 16u) / 8u;
                if (cnt > max_c) cnt = max_c;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t off = p + 16u + i * 8u;
                    int64_t nv = (int64_t)rd_be64(buf + off) + delta;
                    if (nv >= 0)
                        wr_be64(buf + off, (uint64_t)nv);
                }
            } else if ((ff_memcmp(bt, "trak", 4u) == 0 || ff_memcmp(bt, "mdia", 4u) == 0 ||
                        ff_memcmp(bt, "minf", 4u) == 0 || ff_memcmp(bt, "stbl", 4u) == 0) &&
                       sp < 16u) {
                stk_s[sp] = p + 8u;
                stk_e[sp] = p + sz;
                sp++;
            }
            p += sz;
        }
    }
}

/* Inspect an in-memory 'trak' box: returns 1 if QuickTime-incompatible (LPCM/tmcd), else 0;
 * also extracts actual [width, height] from video stsd ('hvc1'/'hev1'/'avc1'/'mp4v') for OPPO lpex! */
static int mp4_trak_mem_inspect(const uint8_t *tb, uint32_t tsz, uint32_t *out_w, uint32_t *out_h) {
    for (uint32_t i = 8u; i + 24u <= tsz; ++i) {
        if (tb[i] == 's' && tb[i + 1] == 't' && tb[i + 2] == 's' && tb[i + 3] == 'd') {
            const uint8_t *cc = tb + i + 16u;
            if (ff_memcmp(cc, "twos", 4u) == 0 || ff_memcmp(cc, "sowt", 4u) == 0 ||
                ff_memcmp(cc, "lpcm", 4u) == 0 || ff_memcmp(cc, "in24", 4u) == 0 ||
                ff_memcmp(cc, "in32", 4u) == 0 || ff_memcmp(cc, "fl32", 4u) == 0 ||
                ff_memcmp(cc, "tmcd", 4u) == 0)
                return 1;
            if ((ff_memcmp(cc, "hvc1", 4u) == 0 || ff_memcmp(cc, "hev1", 4u) == 0 ||
                 ff_memcmp(cc, "avc1", 4u) == 0 || ff_memcmp(cc, "mp4v", 4u) == 0) &&
                i + 48u <= tsz) {
                uint32_t w = rd_be16(tb + i + 44u);
                uint32_t h = rd_be16(tb + i + 46u);
                if (w >= 160u && w <= 8192u && h >= 90u && h <= 8192u) {
                    *out_w = w;
                    *out_h = h;
                }
            }
            return 0;
        }
    }
    return 0;
}

/* Stream-copy MP4/MOV video for Android + OPPO ColorOS 16 Motion Photo:
 *   Primary path (ColorOS 16 FastStart + Native lpex, 0 extra RAM via 128 KiB s_big_buf):
 *     1) Emits exact ColorOS 16 24-byte ftyp ('mp42\0\0\0\0isommp42')
 *     2) Rebuilds clean 'moov' BEFORE 'mdat' (stripping Panasonic 131KB udta/fake FF D9 + QT LPCM/tmcd)
 *     3) Injects ColorOS 16 native 'moov/lpex' (OppoMotionVideoExt JSON with actual [W, H])
 *     4) Relocates all stco/co64 chunk offsets accurately -> streams 'mdat' in 128 KiB chunks!
 *   Fallback path: zero-shift in-place sanitizer if moov > 124 KiB or multi-mdat. */
static int io_copy_mp4_sanitized(const FmtIo *io, void *vid_h, void *dst_h, uint32_t *out_vid_bytes) {
    uint32_t pos = 0u;
    uint8_t  bhdr[16];
    uint32_t moov_off = 0u, moov_sz = 0u, moov_hsz = 0u;
    uint32_t mdat_off = 0u, mdat_sz = 0u, mdat_cnt = 0u;

    for (uint32_t box_i = 0u; box_i < 64u && !s_abort_flag; ++box_i) {
        if (!io->seek(vid_h, pos)) break;
        uint32_t g = io->read(vid_h, bhdr, 16u);
        if (g < 8u) break;
        uint32_t sz32 = rd_be32(bhdr);
        uint32_t hsz  = 8u;
        uint64_t bsz  = sz32;
        if (sz32 == 1u && g == 16u) {
            bsz = rd_be64(bhdr + 8);
            hsz = 16u;
        } else if (sz32 == 0u) {
            break;
        }
        if (bsz < hsz || bsz > 0x7FFFFFFFu) break;
        uint32_t bsz32 = (uint32_t)bsz;

        if (ff_memcmp(bhdr + 4, "moov", 4u) == 0) {
            moov_off = pos; moov_sz = bsz32; moov_hsz = hsz;
        } else if (ff_memcmp(bhdr + 4, "mdat", 4u) == 0) {
            mdat_off = pos; mdat_sz = bsz32; mdat_cnt++;
        }
        pos += bsz32;
    }

    /* FastStart + ColorOS 16 native moov/lpex path */
    if (!s_abort_flag && moov_sz >= 16u && moov_hsz == 8u && mdat_cnt == 1u && mdat_sz > 8u &&
        (uint64_t)mdat_off + (uint64_t)mdat_sz <= 0x7FFFFFFFu) {
        uint32_t mp = 8u;
        uint32_t vid_w = 1920u, vid_h_px = 1080u;
        int fast_ok = 1;
        uint32_t cpos = moov_off + 8u;
        uint32_t cend = moov_off + moov_sz;

        while (cpos + 8u <= cend && fast_ok && !s_abort_flag) {
            uint8_t chdr[8];
            if (!io_read_at(io, vid_h, cpos, chdr, 8u)) { fast_ok = 0; break; }
            uint32_t csz = rd_be32(chdr);
            if (csz < 8u || cpos + csz > cend) { fast_ok = 0; break; }

            if (ff_memcmp(chdr + 4, "udta", 4u) == 0 || ff_memcmp(chdr + 4, "lpex", 4u) == 0) {
                /* Drop Panasonic 131KB udta (fake FF D9!) and any stale lpex */
                cpos += csz;
                continue;
            }
            if (mp + csz > BIG_COPY_CHUNK - 512u) { fast_ok = 0; break; }
            if (!io_read_at(io, vid_h, cpos, s_big_buf + mp, csz)) { fast_ok = 0; break; }

            if (ff_memcmp(chdr + 4, "trak", 4u) == 0) {
                if (mp4_trak_mem_inspect(s_big_buf + mp, csz, &vid_w, &vid_h_px)) {
                    /* Drop incompatible QuickTime LPCM/tmcd track */
                    cpos += csz;
                    continue;
                }
            }
            mp += csz;
            cpos += csz;
        }

        if (fast_ok && !s_abort_flag && mp > 8u && mp + 320u <= BIG_COPY_CHUNK) {
            /* Append genuine ColorOS 16 native moov/lpex box */
            uint32_t lp_start = mp;
            mp += 8u;
            uint32_t lpos = 0u;
            char *lstr = (char *)(s_big_buf + mp);
            uint32_t lcap = BIG_COPY_CHUNK - mp;
            ff_strcat(lstr, &lpos, lcap,
                "LivePhotoExtension{\"coverFramePts\":33333,\"desc\":\"OppoMotionVideoExt\","
                "\"matrixCount\":0,\"photoCropFactor\":0.0,\"photoEisCropFactor\":[1.0,1.0],"
                "\"version\":1,\"videoOrientation\":0,\"videoSize\":[");
            ff_strcat_u32(lstr, &lpos, lcap, vid_w);
            ff_strcat(lstr, &lpos, lcap, ",");
            ff_strcat_u32(lstr, &lpos, lcap, vid_h_px);
            ff_strcat(lstr, &lpos, lcap, "]}");
            mp += lpos;
            wr_be32(s_big_buf + lp_start, mp - lp_start);
            ff_memcpy(s_big_buf + lp_start + 4u, "lpex", 4u);

            /* Finalize moov header & relocate all stco/co64 chunk offsets to new mdat position (24 + mp) */
            wr_be32(s_big_buf, mp);
            ff_memcpy(s_big_buf + 4u, "moov", 4u);
            int64_t delta = (int64_t)(24u + mp) - (int64_t)mdat_off;
            mp4_moov_patch_chunk_offsets(s_big_buf, mp, delta);

            static const uint8_t k_ftyp24[24] = {
                0x00u,0x00u,0x00u,0x18u, 'f','t','y','p',
                'm','p','4','2', 0x00u,0x00u,0x00u,0x00u,
                'i','s','o','m', 'm','p','4','2'
            };
            if (!io->write(dst_h, k_ftyp24, 24u)) return 0;
            if (!io->write(dst_h, s_big_buf, mp)) return 0;
            /* s_big_buf is now completely flushed -> safe to stream mdat through s_big_buf! */
            if (!io_copy_range_prog(io, vid_h, mdat_off, dst_h, mdat_sz, 20u, 75u)) return 0;
            *out_vid_bytes = 24u + mp + mdat_sz;
            return !s_abort_flag ? 1 : 0;
        }
    }

    /* Fallback: zero-shift in-place streaming sanitizer */
    pos = 0u;
    uint32_t total = 0u;
    for (uint32_t box_i = 0u; box_i < 64u && !s_abort_flag; ++box_i) {
        if (!io->seek(vid_h, pos)) break;
        uint32_t g = io->read(vid_h, bhdr, 16u);
        if (g < 8u) break;
        uint32_t sz32 = rd_be32(bhdr);
        uint32_t hsz  = 8u;
        uint64_t bsz  = sz32;
        if (sz32 == 1u && g == 16u) {
            bsz = rd_be64(bhdr + 8);
            hsz = 16u;
        } else if (sz32 == 0u) {
            uint32_t rem = 0u;
            if (!io_copy_to_eof_prog(io, vid_h, pos, dst_h, &rem, 25u * 1024u * 1024u, 20u, 75u))
                return 0;
            total += rem;
            *out_vid_bytes = total;
            return 1;
        }
        if (bsz < hsz || bsz > 0x7FFFFFFFu) {
            uint32_t rem = 0u;
            if (!io_copy_to_eof_prog(io, vid_h, pos, dst_h, &rem, 25u * 1024u * 1024u, 20u, 75u))
                return 0;
            total += rem;
            *out_vid_bytes = total;
            return 1;
        }
        uint32_t bsz32 = (uint32_t)bsz;

        if (ff_memcmp(bhdr + 4, "ftyp", 4u) == 0 && bsz32 >= 24u && bsz32 <= 64u) {
            uint8_t ftyp[64];
            if (!io_read_at(io, vid_h, pos, ftyp, bsz32)) return 0;
            ff_memcpy(ftyp + 8,  "mp42", 4u);
            wr_be32(ftyp + 12, 0u);
            ff_memcpy(ftyp + 16, "isom", 4u);
            ff_memcpy(ftyp + 20, "mp42", 4u);
            if (!io->write(dst_h, ftyp, bsz32)) return 0;
            total += bsz32;
        } else if (ff_memcmp(bhdr + 4, "moov", 4u) == 0 && hsz == 8u && bsz32 >= 16u) {
            if (!io->write(dst_h, bhdr, 8u)) return 0;
            uint32_t cpos = pos + 8u;
            uint32_t cend = pos + bsz32;
            while (cpos + 8u <= cend && !s_abort_flag) {
                uint8_t chdr[8];
                if (!io_read_at(io, vid_h, cpos, chdr, 8u)) return 0;
                uint32_t csz = rd_be32(chdr);
                if (csz < 8u || cpos + csz > cend) {
                    if (!io_copy_range(io, vid_h, cpos, dst_h, cend - cpos)) return 0;
                    cpos = cend;
                    break;
                }
                if ((ff_memcmp(chdr + 4, "trak", 4u) == 0 && mp4_trak_is_qt_incompatible(io, vid_h, cpos, csz)) ||
                    ff_memcmp(chdr + 4, "udta", 4u) == 0) {
                    if (!io_write_free_box(io, dst_h, csz)) return 0;
                } else {
                    if (!io_copy_range(io, vid_h, cpos, dst_h, csz)) return 0;
                }
                cpos += csz;
            }
            if (cpos < cend && !io_copy_range(io, vid_h, cpos, dst_h, cend - cpos)) return 0;
            total += bsz32;
        } else if (ff_memcmp(bhdr + 4, "meta", 4u) == 0 && hsz == 8u && bsz32 >= 8u) {
            if (!io_write_free_box(io, dst_h, bsz32)) return 0;
            total += bsz32;
        } else if (ff_memcmp(bhdr + 4, "mdat", 4u) == 0) {
            if (!io_copy_range_prog(io, vid_h, pos, dst_h, bsz32, 20u, 75u)) return 0;
            total += bsz32;
        } else {
            if (!io_copy_range(io, vid_h, pos, dst_h, bsz32)) return 0;
            total += bsz32;
        }
        pos += bsz32;
    }

    *out_vid_bytes = total;
    return (!s_abort_flag && total > 0u) ? 1 : 0;
}

static int fmt_live_android(
    const FmtIo *io, void *cov_h, uint32_t cov_off, uint32_t cov_len,
    void *vid_h, const char *out_jpg_path, int platform
) {
    uint8_t soi[2];
    if (!io_read_at(io, cov_h, cov_off, soi, 2u) || soi[0] != 0xFFu || soi[1] != 0xD8u)
        return -1;

    void *dst_h = io->open_w(out_jpg_path);
    if (!dst_h) return -2;

    /* 1. Write SOI, then copy leading APP0 / APP1-Exif FIRST (Android galleries require EXIF before XMP!) */
    int ok = io->write(dst_h, soi, 2u);
    uint32_t out_pos = 2u;
    uint32_t src_pos = 2u;
    uint32_t src_end = (cov_len > 0u) ? cov_len : 0x7FFFFFFFu;
    int wrote_xmp = 0;
    int wrote_oppo_exif = 0;
    uint32_t xmp_file_off = 0u;

    for (uint32_t seg_i = 0u; ok && seg_i < 64u && src_pos + 4u <= src_end; ++seg_i) {
        uint8_t shdr[4];
        if (!io_read_at(io, cov_h, cov_off + src_pos, shdr, 4u) || shdr[0] != 0xFFu)
            break;
        uint8_t mk = shdr[1];
        if (mk == 0xDAu || mk == 0xD9u) break; /* SOS or EOI -> stop header walk */
        uint32_t seg_len = rd_be16(shdr + 2);
        if (seg_len < 2u || src_pos + 2u + seg_len > src_end) break;

        if (mk == 0xE0u) {
            /* APP0 JFIF -> always before XMP */
            ok = io_copy_range(io, cov_h, cov_off + src_pos, dst_h, 2u + seg_len);
            out_pos += 2u + seg_len;
            src_pos += 2u + seg_len;
            continue;
        }
        if (mk == 0xE1u && seg_len >= 8u) {
            uint8_t sig[30];
            uint32_t sig_n = (seg_len - 2u < 29u) ? (seg_len - 2u) : 29u;
            if (!io_read_at(io, cov_h, cov_off + src_pos + 4u, sig, sig_n)) { ok = 0; break; }

            if (sig_n >= 6u && ff_memcmp(sig, "Exif\0\0", 6u) == 0) {
                if (seg_len >= 16u && seg_len <= 64000u) {
                    uint32_t tlen = seg_len - 8u;
                    if (io_read_at(io, cov_h, cov_off + src_pos + 10u, s_big_buf, tlen)) {
                        uint32_t new_tlen = patch_oppo_exif_usercomment(s_big_buf, tlen, 65500u);
                        uint8_t ahdr[10];
                        ahdr[0] = 0xFFu; ahdr[1] = 0xE1u;
                        wr_be16(ahdr + 2, (uint16_t)(8u + new_tlen));
                        ff_memcpy(ahdr + 4, "Exif\0\0", 6u);
                        ok = io->write(dst_h, ahdr, 10u) && io->write(dst_h, s_big_buf, new_tlen);
                        out_pos += 10u + new_tlen;
                        wrote_oppo_exif = 1;
                    } else {
                        ok = 0;
                    }
                } else {
                    ok = io_copy_range(io, cov_h, cov_off + src_pos, dst_h, 2u + seg_len);
                    out_pos += 2u + seg_len;
                }
                src_pos += 2u + seg_len;
                continue;
            }
            if (sig_n >= 29u && ff_memcmp(sig, "http://ns.adobe.com/xap/1.0/\0", 29u) == 0) {
                /* Skip any old cover XMP to avoid duplicate conflicting MotionPhoto XMP packets */
                src_pos += 2u + seg_len;
                continue;
            }
        }

        /* First non-APP0/APP1-Exif segment reached -> inject universal Exif (if missing) + MotionPhoto XMP HERE! */
        if (!wrote_xmp) {
            if (!wrote_oppo_exif) {
                uint32_t elen = build_oppo_minimal_exif(s_exif_buf);
                ok = ok && io->write(dst_h, s_exif_buf, elen);
                out_pos += elen;
                wrote_oppo_exif = 1;
            }
            xmp_file_off = out_pos;
            build_motion_xmp_app1(s_exif_buf, 0u, platform);
            ok = ok && io->write(dst_h, s_exif_buf, 33u + XMP_APP1_PAYLOAD_LEN);
            out_pos += 33u + XMP_APP1_PAYLOAD_LEN;
            wrote_xmp = 1;
        }
        ok = ok && io_copy_range(io, cov_h, cov_off + src_pos, dst_h, 2u + seg_len);
        out_pos += 2u + seg_len;
        src_pos += 2u + seg_len;
    }

    if (ok && !wrote_xmp) {
        if (!wrote_oppo_exif) {
            uint32_t elen = build_oppo_minimal_exif(s_exif_buf);
            ok = io->write(dst_h, s_exif_buf, elen);
            out_pos += elen;
        }
        xmp_file_off = out_pos;
        build_motion_xmp_app1(s_exif_buf, 0u, platform);
        ok = ok && io->write(dst_h, s_exif_buf, 33u + XMP_APP1_PAYLOAD_LEN);
        out_pos += 33u + XMP_APP1_PAYLOAD_LEN;
        wrote_xmp = 1;
    }

    /* 2. Copy remaining JPEG body trimmed cleanly at final FF D9 (EOI) */
    if (ok) {
        ok = io_copy_jpeg_clean_eoi(io, cov_h, cov_off + src_pos,
                                    (cov_len > 0u) ? (cov_off + cov_len) : 0u, dst_h);
    }

    /* 3. Append video stream sanitized for Android (zero-shift ftyp qt->mp42 + strip twos/tmcd traks -> free) */
    uint32_t vid_bytes = 0u;
    if (ok)
        ok = io_copy_mp4_sanitized(io, vid_h, dst_h, &vid_bytes);

    /* 4. Patch exact appended MP4 byte length into APP1 XMP at xmp_file_off */
    if (ok && vid_bytes > 0u && wrote_xmp) {
        build_motion_xmp_app1(s_exif_buf, vid_bytes, platform);
        ok = io->seek(dst_h, xmp_file_off) && io->write(dst_h, s_exif_buf, 33u + XMP_APP1_PAYLOAD_LEN);
    }
    io->close(dst_h);
    return ok ? 0 : -3;
}

/* Build compact Apple iOS MakerNote containing ContentIdentifier (Tag 0x0011) */
static uint32_t build_apple_makernote(uint8_t *out, const char *uuid_str) {
    uint32_t ulen = ff_strlen(uuid_str) + 1u; /* include NUL */
    /* "Apple iOS\0\0\1" (12 B) + "MM" (2 B) + cnt=1 (2 B) + entry(12 B) + next=0 (4 B) + uuid */
    ff_memcpy(out + 0, "Apple iOS\0\x00\x01", 12u);
    out[12] = 'M'; out[13] = 'M';
    wr_be16(out + 14, 1u);
    wr_be16(out + 16, 0x0011u); /* Apple ContentIdentifier */
    wr_be16(out + 18, 2u);      /* ASCII */
    wr_be32(out + 20, ulen);
    wr_be32(out + 24, 32u);     /* offset relative to Apple MakerNote start (12+2+2+12+4 = 32) */
    wr_be32(out + 28, 0u);
    ff_memcpy(out + 32, uuid_str, ulen);
    uint32_t total = 32u + ulen;
    if (total & 1u) out[total++] = 0u;
    return total;
}

/* ---- Lossless 2880x1920 first-frame still for Apple Live Photo ----
 * The camera movie's first HEVC sample is an IDR picture and is already
 * length-prefixed.  Put the byte-identical sample into a one-item HEIF with
 * the movie's hvcC property; no video decoder or JPEG re-encode is needed.
 * The synthetic EXIF contains the same Apple ContentIdentifier MakerNote as
 * the JPEG cover path.  Colour is BT.709/SDR (from the S5 movie). */

static int heif_mp4_box_at(const FmtIo *io, void *h, uint32_t pos, uint32_t end,
                           char kind[4], uint32_t *out_sz, uint32_t *out_hdr) {
    uint8_t b[16];
    if (pos + 8u > end || !io_read_at(io, h, pos, b, 8u)) return 0;
    uint32_t sz = rd_be32(b);
    uint32_t hdr = 8u;
    if (sz == 1u) {
        if (pos + 16u > end || !io_read_at(io, h, pos + 8u, b + 8u, 8u)) return 0;
        uint64_t s64 = rd_be64(b + 8u);
        if (s64 > 0xFFFFFFFFu) return 0;
        sz = (uint32_t)s64;
        hdr = 16u;
    } else if (sz == 0u) {
        sz = end - pos;
    }
    if (sz < hdr || sz > end - pos) return 0;
    ff_memcpy(kind, b + 4u, 4u);
    *out_sz = sz; *out_hdr = hdr;
    return 1;
}

static int heif_mp4_find_child(const FmtIo *io, void *h, uint32_t parent_off,
                               uint32_t parent_sz, uint32_t parent_hdr,
                               const char kind[4], uint32_t *out_off, uint32_t *out_sz,
                               uint32_t *out_hdr) {
    uint32_t p = parent_off + parent_hdr;
    uint32_t e = parent_off + parent_sz;
    while (p + 8u <= e) {
        char k[4];
        uint32_t sz = 0u, hdr = 0u;
        if (!heif_mp4_box_at(io, h, p, e, k, &sz, &hdr)) return 0;
        if (ff_memcmp(k, kind, 4u) == 0) {
            if (out_off) *out_off = p;
            if (out_sz) *out_sz = sz;
            if (out_hdr) *out_hdr = hdr;
            return 1;
        }
        p += sz;
    }
    return 0;
}

static int heif_mp4_read_u32(const FmtIo *io, void *h, uint32_t off, uint32_t *out) {
    uint8_t b[4];
    if (!io_read_at(io, h, off, b, 4u)) return 0;
    *out = rd_be32(b);
    return 1;
}

static int heif_mp4_find_video_stbl(const FmtIo *io, void *h,
                                    uint32_t moov_off, uint32_t moov_sz, uint32_t moov_hdr,
                                    uint32_t *out_stbl_off, uint32_t *out_stbl_sz,
                                    uint32_t *out_stbl_hdr) {
    uint32_t p = moov_off + moov_hdr;
    uint32_t e = moov_off + moov_sz;
    while (p + 8u <= e) {
        char k[4];
        uint32_t sz = 0u, hdr = 0u;
        if (!heif_mp4_box_at(io, h, p, e, k, &sz, &hdr)) break;
        if (ff_memcmp(k, "trak", 4u) == 0) {
            uint32_t mdia_off=0u, mdia_sz=0u, mdia_hdr=0u;
            if (heif_mp4_find_child(io, h, p, sz, hdr, "mdia",
                                    &mdia_off, &mdia_sz, &mdia_hdr)) {
                uint32_t hdl_off=0u, hdl_sz=0u, hdl_hdr=0u;
                if (heif_mp4_find_child(io, h, mdia_off, mdia_sz, mdia_hdr, "hdlr",
                                        &hdl_off, &hdl_sz, &hdl_hdr) &&
                    hdl_sz >= 20u) {
                    char ht[4];
                    if (io_read_at(io, h, hdl_off + 16u, ht, 4u) &&
                        ff_memcmp(ht, "vide", 4u) == 0) {
                        uint32_t minf_off=0u, minf_sz=0u, minf_hdr=0u;
                        if (heif_mp4_find_child(io, h, mdia_off, mdia_sz, mdia_hdr, "minf",
                                                &minf_off, &minf_sz, &minf_hdr)) {
                            uint32_t stbl_off=0u, stbl_sz=0u, stbl_hdr=0u;
                            if (heif_mp4_find_child(io, h, minf_off, minf_sz, minf_hdr,
                                                    "stbl", &stbl_off, &stbl_sz, &stbl_hdr)) {
                                *out_stbl_off = stbl_off;
                                *out_stbl_sz = stbl_sz;
                                *out_stbl_hdr = stbl_hdr;
                                return 1;
                            }
                        }
                    }
                }
            }
        }
        p += sz;
    }
    return 0;
}

static int heif_extract_sps_from_hvcc(const uint8_t *hvcc, uint32_t len,
                                      uint32_t *out_off, uint32_t *out_len) {
    if (len < 24u) return 0;
    uint32_t p = 22u;
    uint32_t narr = hvcc[p++];
    for (uint32_t i = 0u; i < narr; ++i) {
        if (p + 3u > len) return 0;
        uint32_t typ = hvcc[p] & 0x3Fu;
        uint32_t cnt = rd_be16(hvcc + p + 1u);
        p += 3u;
        for (uint32_t j = 0u; j < cnt; ++j) {
            if (p + 2u > len) return 0;
            uint32_t l = rd_be16(hvcc + p);
            p += 2u;
            if (l == 0u || p + l > len) return 0;
            if (typ == 33u) {
                *out_off = p;
                *out_len = l;
                return 1;
            }
            p += l;
        }
    }
    return 0;
}

__attribute__((noinline))
static int fmt_live_apple_heif(const FmtIo *io, void *vid_h, const char *uuid_str,
                               const char *out_heif_path,
                               const uint8_t *xmp_data, uint32_t xmp_len,
                               uint32_t *out_xmp_off) {
    if (xmp_len && !xmp_data) return -24;
    uint32_t moov_off=0u, moov_sz=0u, moov_hdr=0u;
    uint32_t p = 0u;
    for (uint32_t i = 0u; i < 64u; ++i) {
        char k[4];
        uint32_t sz = 0u, hdr = 0u;
        if (!heif_mp4_box_at(io, vid_h, p, 0xFFFFFFF0u, k, &sz, &hdr)) break;
        if (ff_memcmp(k, "moov", 4u) == 0) {
            moov_off = p; moov_sz = sz; moov_hdr = hdr;
            break;
        }
        p += sz;
    }
    if (!moov_sz) return -1;

    uint32_t stbl_off=0u, stbl_sz=0u, stbl_hdr=0u;
    if (!heif_mp4_find_video_stbl(io, vid_h, moov_off, moov_sz, moov_hdr,
                                  &stbl_off, &stbl_sz, &stbl_hdr))
        return -2;

    uint32_t stsz_off=0u, stsz_sz=0u, stsz_hdr=0u;
    if (!heif_mp4_find_child(io, vid_h, stbl_off, stbl_sz, stbl_hdr, "stsz",
                             &stsz_off, &stsz_sz, &stsz_hdr) || stsz_sz < 20u)
        return -3;
    uint32_t ssz_const=0u, sample_cnt=0u;
    if (!heif_mp4_read_u32(io, vid_h, stsz_off + 12u, &ssz_const) ||
        !heif_mp4_read_u32(io, vid_h, stsz_off + 16u, &sample_cnt) ||
        sample_cnt == 0u)
        return -4;
    uint32_t sample_sz = ssz_const;
    if (sample_sz == 0u) {
        if (stsz_sz < 24u || !heif_mp4_read_u32(io, vid_h, stsz_off + 20u, &sample_sz))
            return -5;
    }
    if (sample_sz < 32u || sample_sz > 0x10000000u) return -6;

    uint32_t stsc_off=0u, stsc_sz=0u, stsc_hdr=0u;
    if (!heif_mp4_find_child(io, vid_h, stbl_off, stbl_sz, stbl_hdr, "stsc",
                             &stsc_off, &stsc_sz, &stsc_hdr) || stsc_sz < 28u)
        return -7;
    uint32_t stsc_cnt=0u, first_chunk=0u;
    if (!heif_mp4_read_u32(io, vid_h, stsc_off + 12u, &stsc_cnt) || stsc_cnt == 0u ||
        !heif_mp4_read_u32(io, vid_h, stsc_off + 16u, &first_chunk) || first_chunk != 1u)
        return -8;

    uint32_t stss_off=0u, stss_sz=0u, stss_hdr=0u;
    if (heif_mp4_find_child(io, vid_h, stbl_off, stbl_sz, stbl_hdr, "stss",
                            &stss_off, &stss_sz, &stss_hdr)) {
        uint32_t scnt=0u, sp1=0u;
        if (stss_sz < 20u ||
            !heif_mp4_read_u32(io, vid_h, stss_off + 12u, &scnt) ||
            scnt == 0u ||
            !heif_mp4_read_u32(io, vid_h, stss_off + 16u, &sp1) || sp1 != 1u)
            return -9;
    }

    uint32_t co_find_off=0u, co_find_sz=0u, co_find_hdr=0u;
    uint32_t sample_off=0u;
    if (heif_mp4_find_child(io, vid_h, stbl_off, stbl_sz, stbl_hdr, "co64",
                            &co_find_off, &co_find_sz, &co_find_hdr) && co_find_sz >= 24u) {
        uint8_t b[8];
        uint32_t n=0u;
        if (!heif_mp4_read_u32(io, vid_h, co_find_off + 12u, &n) || n == 0u ||
            !io_read_at(io, vid_h, co_find_off + 16u, b, 8u))
            return -10;
        uint64_t off64 = rd_be64(b);
        if (off64 > 0xFFFFFF00u) return -11;
        sample_off = (uint32_t)off64;
    } else if (heif_mp4_find_child(io, vid_h, stbl_off, stbl_sz, stbl_hdr, "stco",
                                   &co_find_off, &co_find_sz, &co_find_hdr) && co_find_sz >= 20u) {
        uint32_t n=0u;
        if (!heif_mp4_read_u32(io, vid_h, co_find_off + 12u, &n) || n == 0u ||
            !heif_mp4_read_u32(io, vid_h, co_find_off + 16u, &sample_off))
            return -12;
    } else {
        return -13;
    }
    if (sample_off < 16u || sample_off > 0xFFFFFF00u - sample_sz) return -14;

    uint32_t stsd_off=0u, stsd_sz=0u, stsd_hdr=0u;
    if (!heif_mp4_find_child(io, vid_h, stbl_off, stbl_sz, stbl_hdr, "stsd",
                             &stsd_off, &stsd_sz, &stsd_hdr) || stsd_sz < 16u)
        return -15;
    if (stsd_sz > BIG_COPY_CHUNK || !io_read_at(io, vid_h, stsd_off, s_big_buf, stsd_sz))
        return -16;
    uint32_t hvcc_off = 0xFFFFFFFFu, hvcc_len = 0u;
    for (uint32_t i = 4u; i + 8u <= stsd_sz; ++i) {
        if (ff_memcmp(s_big_buf + i, "hvcC", 4u) == 0) {
            uint32_t bsz = rd_be32(s_big_buf + i - 4u);
            if (bsz > 8u && bsz <= 512u && i + 4u + (bsz - 8u) <= stsd_sz) {
                hvcc_off = i + 4u;
                hvcc_len = bsz - 8u;
            }
            break;
        }
    }
    if (hvcc_off == 0xFFFFFFFFu || hvcc_len > sizeof(s_hsp_hvcc)) return -17;
    ff_memcpy(s_hsp_hvcc, s_big_buf + hvcc_off, hvcc_len);

    uint32_t sps_off=0u, sps_len=0u;
    if (!heif_extract_sps_from_hvcc(s_hsp_hvcc, hvcc_len, &sps_off, &sps_len) ||
        sps_len > sizeof(s_hsp_sps))
        return -18;
    ff_memcpy(s_hsp_sps, s_hsp_hvcc + sps_off, sps_len);
    HevcSpsInfo si;
    if (!hevc_parse_sps(s_hsp_sps, sps_len, &si)) return -19;
    uint32_t bit_depth = si.bit_depth_luma_minus8 + 8u;
    if (si.width < 64u || si.height < 64u || si.width > 8192u || si.height > 8192u)
        return -20;

    uint32_t tiff_len = 0u;
    if (uuid_str && uuid_str[0]) {
        uint8_t mn[128];
        uint32_t mn_len = build_apple_makernote(mn, uuid_str);
        uint8_t *t = s_exif_buf + 10u;
        ff_memset(t, 0u, 128u);
        t[0] = 'I'; t[1] = 'I';
        wr_le16(t + 2, 42u); wr_le32(t + 4, 8u);
        wr_le16(t + 8, 1u);
        wr_le16(t + 10, 0x8769u); wr_le16(t + 12, 4u); wr_le32(t + 14, 1u);
        wr_le32(t + 18, 26u); wr_le32(t + 22, 0u);
        wr_le16(t + 26, 1u);
        wr_le16(t + 28, 0x927Cu); wr_le16(t + 30, 7u);
        wr_le32(t + 32, mn_len); wr_le32(t + 36, 44u);
        wr_le32(t + 40, 0u);
        ff_memcpy(t + 44u, mn, mn_len);
        tiff_len = 44u + mn_len;
        s_exif_buf[0]=0u; s_exif_buf[1]=0u; s_exif_buf[2]=0u; s_exif_buf[3]=6u;
        ff_memcpy(s_exif_buf + 4u, "Exif\0\0", 6u);
    }

    uint32_t hdr_len = heif_build_header(s_io_out, IO_CHUNK, si.width, si.height, bit_depth,
                                         s_hsp_hvcc, hvcc_len, sample_sz, tiff_len, 1, xmp_len);
    if (hdr_len == 0u) return -21;
    void *dst_h = io->open_w(out_heif_path);
    if (!dst_h) return -22;
    int ok = io->write(dst_h, s_io_out, hdr_len) &&
             io_copy_range(io, vid_h, sample_off, dst_h, sample_sz);
    if (ok && tiff_len) ok = io->write(dst_h, s_exif_buf, 10u + tiff_len);
    if (ok && xmp_len) ok = io->write(dst_h, xmp_data, xmp_len);
    io->close(dst_h);
    if (out_xmp_off) *out_xmp_off = hdr_len + sample_sz + (tiff_len ? 10u + tiff_len : 0u);
    return ok ? 0 : -23;
}

/* Android HEIC Motion Photo: [HEIC still with XMP][8-byte mpvd header][MP4].
 * The `mpvd` size field includes its own 8-byte header, per Motion Photo 1.0;
 * the XMP primary item Padding is 8.  We patch both after the video is written. */
static int fmt_live_android_heic(const FmtIo *io, void *vid_h, const char *out_path) {
    char drv = path_drive_letter(out_path);
    char tmp_path[PATH_CAP];
    path_build_out(drv, "LTMP", "HQSTILL", ".HEIC", tmp_path, sizeof(tmp_path));
    if (build_motion_xmp_heic_xml(s_live_xmp, MOTION_XMP_HEIC_LEN, 0u) == 0u)
        return -1;
    uint32_t xmp_off = 0u;
    int rc = fmt_live_apple_heif(io, vid_h, 0, tmp_path,
                                 s_live_xmp, MOTION_XMP_HEIC_LEN, &xmp_off);
    if (rc != 0) return rc;
    void *in_h = io->open_r(tmp_path);
    if (!in_h) return -2;
    void *out_h = io->open_w(out_path);
    if (!out_h) { io->close(in_h); return -3; }
    uint32_t still_len = 0u;
    int ok = 1;
    while (ok) {
        uint32_t got = io->read(in_h, s_big_buf, BIG_COPY_CHUNK);
        if (got == 0u) break;
        if (!io->write(out_h, s_big_buf, got)) { ok = 0; break; }
        still_len += got;
    }
    io->close(in_h);
    uint8_t mpvd_hdr[8];
    ff_memset(mpvd_hdr, 0u, sizeof(mpvd_hdr));
    if (ok && still_len == 0u) ok = 0;
    if (ok) ok = io->write(out_h, mpvd_hdr, 8u); /* placeholder, patched below */
    uint32_t vid_bytes = 0u;
    if (ok) ok = io_copy_mp4_sanitized(io, vid_h, out_h, &vid_bytes);
    if (ok && vid_bytes > 0u) {
        wr_be32(mpvd_hdr, 8u + vid_bytes);
        ff_memcpy(mpvd_hdr + 4u, "mpvd", 4u);
        ok = build_motion_xmp_heic_xml(s_live_xmp, MOTION_XMP_HEIC_LEN, vid_bytes) != 0u;
        if (ok) ok = io->seek(out_h, still_len) && io->write(out_h, mpvd_hdr, 8u) &&
                     io->seek(out_h, xmp_off) &&
                     io->write(out_h, s_live_xmp, MOTION_XMP_HEIC_LEN);
    } else {
        ok = 0;
    }
    io->close(out_h);
    if (s_api && s_api->file_unlink) (void)s_api->file_unlink(tmp_path);
    return ok ? 0 : -4;
}

/* Write Apple Live Photo cover .JPG with Apple ContentIdentifier MakerNote */
static int fmt_live_apple_jpg(
    const FmtIo *io, void *cov_h, uint32_t cov_off, uint32_t cov_len,
    const char *uuid_str, const char *out_jpg_path
) {
    uint8_t soi[2];
    if (!io_read_at(io, cov_h, cov_off, soi, 2u) || soi[0] != 0xFFu || soi[1] != 0xD8u)
        return -1;

    uint8_t mn_buf[128];
    uint32_t mn_len = build_apple_makernote(mn_buf, uuid_str);

    /* Check if cover JPEG already starts with APP1 Exif; if so, inject/replace MakerNote (0x927C) */
    uint8_t seg[10];
    int injected = 0;
    uint32_t rest_off = cov_off + 2u;
    uint32_t rest_len = (cov_len > 2u) ? (cov_len - 2u) : 0u;
    uint32_t tiff_len = 0u;

    if (io_read_at(io, cov_h, cov_off + 2u, seg, 10u) &&
        seg[0] == 0xFFu && seg[1] == 0xE1u &&
        seg[4] == 'E' && seg[5] == 'x' && seg[6] == 'i' && seg[7] == 'f' && seg[8] == 0u && seg[9] == 0u) {
        uint32_t app1_len = rd_be16(seg + 2);
        if (app1_len >= 16u && app1_len + mn_len + 16u <= 65535u) {
            tiff_len = app1_len - 8u;
            if (io_read_at(io, cov_h, cov_off + 12u, s_big_buf, tiff_len) &&
                s_big_buf[0] == 'I' && s_big_buf[1] == 'I' && rd_le16(s_big_buf + 2) == 42u) {
                uint32_t ifd0 = rd_le32(s_big_buf + 4);
                uint32_t exif_ifd = 0u;
                if (ifd0 + 2u <= tiff_len) {
                    uint32_t n0 = rd_le16(s_big_buf + ifd0);
                    for (uint32_t i = 0u; i < n0 && ifd0 + 2u + (i + 1u) * 12u <= tiff_len; ++i) {
                        uint8_t *e = s_big_buf + ifd0 + 2u + i * 12u;
                        if (rd_le16(e) == 0x8769u) { exif_ifd = rd_le32(e + 8); break; }
                    }
                }
                if (exif_ifd > 0u && exif_ifd + 2u <= tiff_len) {
                    uint32_t n1 = rd_le16(s_big_buf + exif_ifd);
                    for (uint32_t i = 0u; i < n1 && exif_ifd + 2u + (i + 1u) * 12u <= tiff_len; ++i) {
                        uint8_t *e = s_big_buf + exif_ifd + 2u + i * 12u;
                        if (rd_le16(e) == 0x927Cu) {
                            /* Replace MakerNote pointer to appended Apple MakerNote */
                            wr_le16(e + 2, 7u); /* UNDEFINED */
                            wr_le32(e + 4, mn_len);
                            wr_le32(e + 8, tiff_len);
                            ff_memcpy(s_big_buf + tiff_len, mn_buf, mn_len);
                            tiff_len += mn_len;
                            injected = 1;
                            rest_off = cov_off + 4u + app1_len;
                            rest_len = (cov_len > 4u + app1_len) ? (cov_len - (4u + app1_len)) : 0u;
                            break;
                        }
                    }
                }
            }
        }
    }

    if (!injected) {
        /* If source already had an Exif APP1 without 0x927C, skip it so we don't emit duplicate Exif APP1 */
        if (seg[0] == 0xFFu && seg[1] == 0xE1u &&
            seg[4] == 'E' && seg[5] == 'x' && seg[6] == 'i' && seg[7] == 'f' && seg[8] == 0u && seg[9] == 0u) {
            uint32_t old_app1 = rd_be16(seg + 2);
            rest_off = cov_off + 4u + old_app1;
            rest_len = (cov_len > 4u + old_app1) ? (cov_len - (4u + old_app1)) : 0u;
        }
        /* Build clean minimal TIFF EXIF with IFD0 -> ExifIFD -> MakerNote(Apple ContentIdentifier) */
        ff_memset(s_big_buf, 0u, 128u);
        s_big_buf[0] = 'I'; s_big_buf[1] = 'I';
        wr_le16(s_big_buf + 2, 42u);
        wr_le32(s_big_buf + 4, 8u);
        /* IFD0 @ 8: 1 entry (0x8769 -> 26) */
        wr_le16(s_big_buf + 8, 1u);
        wr_le16(s_big_buf + 10, 0x8769u);
        wr_le16(s_big_buf + 12, 4u);
        wr_le32(s_big_buf + 14, 1u);
        wr_le32(s_big_buf + 18, 26u);
        wr_le32(s_big_buf + 22, 0u);
        /* ExifIFD @ 26: 1 entry (0x927C -> 44) */
        wr_le16(s_big_buf + 26, 1u);
        wr_le16(s_big_buf + 28, 0x927Cu);
        wr_le16(s_big_buf + 30, 7u);
        wr_le32(s_big_buf + 32, mn_len);
        wr_le32(s_big_buf + 36, 44u);
        wr_le32(s_big_buf + 40, 0u);
        ff_memcpy(s_big_buf + 44, mn_buf, mn_len);
        tiff_len = 44u + mn_len;
    }

    void *dst_h = io->open_w(out_jpg_path);
    if (!dst_h) return -2;
    uint8_t hdr[12];
    hdr[0] = 0xFFu; hdr[1] = 0xD8u;
    hdr[2] = 0xFFu; hdr[3] = 0xE1u;
    wr_be16(hdr + 4, (uint16_t)(tiff_len + 8u));
    ff_memcpy(hdr + 6, "Exif\0\0", 6u);

    int ok = io->write(dst_h, hdr, 12u) && io->write(dst_h, s_big_buf, tiff_len);
    if (ok) {
        if (cov_len > 0u)
            ok = io_copy_range(io, cov_h, rest_off, dst_h, rest_len);
        else
            ok = io_copy_to_eof(io, cov_h, rest_off, dst_h, 0);
    }
    io->close(dst_h);
    return ok ? 0 : -3;
}

/* Build QuickTime top-level `meta` box (content.identifier) + `trak` box (still-image-time) */
static uint32_t build_qt_live_boxes(
    uint8_t *out, uint32_t cap,
    const char *uuid_str, uint32_t track_id,
    uint32_t mvhd_timescale, uint32_t mvhd_duration,
    uint64_t still_sample_off, uint32_t still_sample_len
) {
    if (cap < 1024u) return 0u;
    uint32_t p = 0u;
    const char *k_cid = "com.apple.quicktime.content.identifier";
    uint32_t k_cid_len = ff_strlen(k_cid);
    uint32_t uuid_len  = ff_strlen(uuid_str);

    /* 1. moov -> meta (QuickTime mdta style: NO version/flags on QT meta? Standard QT meta IS a container box without version/flags!) */
    uint32_t s_meta = p;
    p = box_begin(out, p, "meta");
    {
        uint32_t s_hdlr = p;
        p = fullbox_begin(out, p, "hdlr", 0u, 0u);
        wr_be32(out + p, 0u); p += 4u;
        ff_memcpy(out + p, "mdta", 4u); p += 4u;
        ff_memset(out + p, 0u, 13u); p += 13u;
        box_end(out, s_hdlr, p);

        uint32_t s_keys = p;
        p = fullbox_begin(out, p, "keys", 0u, 0u);
        wr_be32(out + p, 1u); p += 4u; /* entry_count = 1 */
        uint32_t s_mdta = p;
        p = box_begin(out, p, "mdta");
        ff_memcpy(out + p, k_cid, k_cid_len); p += k_cid_len;
        box_end(out, s_mdta, p);
        box_end(out, s_keys, p);

        uint32_t s_ilst = p;
        p = box_begin(out, p, "ilst");
        uint32_t s_item = p;
        wr_be32(out + p, 0u);
        wr_be32(out + p + 4u, 1u); /* key index = 1 */
        p += 8u;
        uint32_t s_data = p;
        p = box_begin(out, p, "data");
        wr_be32(out + p, 1u); p += 4u; /* type = UTF-8 (1) */
        wr_be32(out + p, 0u); p += 4u; /* locale = 0 */
        ff_memcpy(out + p, uuid_str, uuid_len); p += uuid_len;
        box_end(out, s_data, p);
        box_end(out, s_item, p);
        box_end(out, s_ilst, p);
    }
    box_end(out, s_meta, p);

    /* 2. moov -> trak (com.apple.quicktime.still-image-time) */
    const char *k_sit = "com.apple.quicktime.still-image-time";
    uint32_t k_sit_len = ff_strlen(k_sit);
    uint32_t s_trak = p;
    p = box_begin(out, p, "trak");
    {
        /* tkhd (version 0, flags=0x0F) */
        uint32_t s_tkhd = p;
        p = fullbox_begin(out, p, "tkhd", 0u, 0x0Fu);
        wr_be32(out + p, 0u); p += 4u; /* creation */
        wr_be32(out + p, 0u); p += 4u; /* mod */
        wr_be32(out + p, track_id); p += 4u;
        wr_be32(out + p, 0u); p += 4u; /* reserved */
        wr_be32(out + p, mvhd_duration); p += 4u;
        ff_memset(out + p, 0u, 16u); p += 16u; /* reserved + layer + alt + vol */
        /* identity matrix (36 bytes) */
        ff_memset(out + p, 0u, 36u);
        wr_be32(out + p + 0,  0x00010000u);
        wr_be32(out + p + 16, 0x00010000u);
        wr_be32(out + p + 32, 0x40000000u);
        p += 36u;
        wr_be32(out + p, 0u); p += 4u; /* width */
        wr_be32(out + p, 0u); p += 4u; /* height */
        box_end(out, s_tkhd, p);

        /* mdia */
        uint32_t s_mdia = p;
        p = box_begin(out, p, "mdia");
        {
            uint32_t s_mdhd = p;
            p = fullbox_begin(out, p, "mdhd", 0u, 0u);
            wr_be32(out + p, 0u); p += 4u;
            wr_be32(out + p, 0u); p += 4u;
            wr_be32(out + p, mvhd_timescale ? mvhd_timescale : 600u); p += 4u;
            wr_be32(out + p, mvhd_duration ? mvhd_duration : 600u); p += 4u;
            wr_be16(out + p, 0x55C4u); p += 2u; /* und */
            wr_be16(out + p, 0u); p += 2u;
            box_end(out, s_mdhd, p);

            uint32_t s_mh = p;
            p = fullbox_begin(out, p, "hdlr", 0u, 0u);
            wr_be32(out + p, 0u); p += 4u;
            ff_memcpy(out + p, "meta", 4u); p += 4u;
            ff_memset(out + p, 0u, 12u); p += 12u;
            ff_memcpy(out + p, "Core Media Metadata\0", 20u); p += 20u;
            box_end(out, s_mh, p);

            uint32_t s_minf = p;
            p = box_begin(out, p, "minf");
            {
                uint32_t s_nmhd = p;
                p = fullbox_begin(out, p, "nmhd", 0u, 0u);
                box_end(out, s_nmhd, p);

                uint32_t s_dinf = p;
                p = box_begin(out, p, "dinf");
                uint32_t s_dref = p;
                p = fullbox_begin(out, p, "dref", 0u, 0u);
                wr_be32(out + p, 1u); p += 4u;
                uint32_t s_url = p;
                p = fullbox_begin(out, p, "url ", 0u, 1u);
                box_end(out, s_url, p);
                box_end(out, s_dref, p);
                box_end(out, s_dinf, p);

                uint32_t s_stbl = p;
                p = box_begin(out, p, "stbl");
                {
                    /* stsd -> mebx -> keys -> key(mdta, still-image-time) + datd(0x15 int8) */
                    uint32_t s_stsd = p;
                    p = fullbox_begin(out, p, "stsd", 0u, 0u);
                    wr_be32(out + p, 1u); p += 4u;
                    uint32_t s_mebx = p;
                    p = box_begin(out, p, "mebx");
                    ff_memset(out + p, 0u, 6u); p += 6u;
                    wr_be16(out + p, 1u); p += 2u; /* data_ref_idx */
                    uint32_t s_mk = p;
                    p = box_begin(out, p, "keys");
                    uint32_t s_k1 = p;
                    wr_be32(out + p, 0u); wr_be32(out + p + 4u, 1u); p += 8u; /* local key id 1 */
                    uint32_t s_kn = p;
                    p = box_begin(out, p, "keyd");
                    ff_memcpy(out + p, "mdta", 4u); p += 4u;
                    ff_memcpy(out + p, k_sit, k_sit_len); p += k_sit_len;
                    box_end(out, s_kn, p);
                    uint32_t s_dt = p;
                    p = box_begin(out, p, "datt");
                    wr_be32(out + p, 0u); p += 4u;
                    wr_be32(out + p, 0x15u); p += 4u; /* signed int8 */
                    box_end(out, s_dt, p);
                    box_end(out, s_k1, p);
                    box_end(out, s_mk, p);
                    box_end(out, s_mebx, p);
                    box_end(out, s_stsd, p);

                    /* stts */
                    uint32_t s_stts = p;
                    p = fullbox_begin(out, p, "stts", 0u, 0u);
                    wr_be32(out + p, 1u); p += 4u;
                    wr_be32(out + p, 1u); p += 4u;
                    wr_be32(out + p, mvhd_duration ? mvhd_duration : 600u); p += 4u;
                    box_end(out, s_stts, p);

                    /* stsc */
                    uint32_t s_stsc = p;
                    p = fullbox_begin(out, p, "stsc", 0u, 0u);
                    wr_be32(out + p, 1u); p += 4u;
                    wr_be32(out + p, 1u); p += 4u;
                    wr_be32(out + p, 1u); p += 4u;
                    wr_be32(out + p, 1u); p += 4u;
                    box_end(out, s_stsc, p);

                    /* stsz */
                    uint32_t s_stsz = p;
                    p = fullbox_begin(out, p, "stsz", 0u, 0u);
                    wr_be32(out + p, still_sample_len); p += 4u;
                    wr_be32(out + p, 1u); p += 4u;
                    box_end(out, s_stsz, p);

                    /* co64 */
                    uint32_t s_co64 = p;
                    p = fullbox_begin(out, p, "co64", 0u, 0u);
                    wr_be32(out + p, 1u); p += 4u;
                    wr_be64(out + p, still_sample_off); p += 8u;
                    box_end(out, s_co64, p);
                }
                box_end(out, s_stbl, p);
            }
            box_end(out, s_minf, p);
        }
        box_end(out, s_mdia, p);
    }
    box_end(out, s_trak, p);
    return p;
}

/* Stream-write Apple Live Photo .MOV with QuickTime content.identifier + still-image-time.
 * Supports camera-native (mdat before moov) cleanly with zero stco relocation! */
static int fmt_live_apple_mov(
    const FmtIo *io, void *vid_h, const char *uuid_str, const char *out_mov_path
) {
    /* Pass 1: Locate top-level mdat and moov boxes */
    uint32_t pos = 0u;
    uint32_t mdat_off = 0u;
    uint64_t mdat_sz  = 0u;
    uint32_t moov_off = 0u, moov_hdr_sz = 0u, moov_sz = 0u;
    uint8_t  bhdr[16];

    for (uint32_t i = 0u; i < 64u; ++i) {
        if (!io->seek(vid_h, pos)) break;
        uint32_t g = io->read(vid_h, bhdr, 16u);
        if (g < 8u) break;
        uint32_t sz32 = rd_be32(bhdr);
        uint32_t hsz  = 8u;
        uint64_t bsz  = sz32;
        if (sz32 == 1u && g == 16u) {
            bsz = ((uint64_t)rd_be32(bhdr + 8) << 32) | (uint64_t)rd_be32(bhdr + 12);
            hsz = 16u;
        }
        if (bsz < hsz || bsz > 0x7FFFFFFFu) break;
        if (ff_memcmp(bhdr + 4, "mdat", 4u) == 0) {
            mdat_off = pos; mdat_sz = bsz;
        } else if (ff_memcmp(bhdr + 4, "moov", 4u) == 0) {
            moov_off = pos; moov_hdr_sz = hsz; moov_sz = (uint32_t)bsz;
        }
        pos += (uint32_t)bsz;
    }
    if (moov_sz < 16u || mdat_sz < 8u) return -1;

    /* Read mvhd inside moov to extract timescale, duration, next_track_id */
    uint32_t mvhd_off = 0u, mvhd_sz = 0u;
    uint32_t timescale = 600u, duration = 600u, next_tid = 3u;
    uint32_t cpos = moov_off + moov_hdr_sz;
    uint32_t moov_end = moov_off + moov_sz;
    while (cpos + 8u <= moov_end) {
        if (!io_read_at(io, vid_h, cpos, bhdr, 8u)) break;
        uint32_t csz = rd_be32(bhdr);
        if (csz < 8u || cpos + csz > moov_end) break;
        if (ff_memcmp(bhdr + 4, "mvhd", 4u) == 0 && csz >= 108u && csz <= 256u) {
            mvhd_off = cpos; mvhd_sz = csz;
            if (io_read_at(io, vid_h, cpos, s_io_out, csz)) {
                uint8_t ver = s_io_out[8];
                if (ver == 0u) {
                    timescale = rd_be32(s_io_out + 20);
                    duration  = rd_be32(s_io_out + 24);
                    next_tid  = rd_be32(s_io_out + 104);
                } else if (ver == 1u && csz >= 120u) {
                    timescale = rd_be32(s_io_out + 28);
                    duration  = rd_be32(s_io_out + 36);
                    next_tid  = rd_be32(s_io_out + 116);
                }
            }
            break;
        }
        cpos += csz;
    }
    if (next_tid < 2u) next_tid = 3u;

    /* 25-byte QuickTime mebx still-image-time sample (value = 0) */
    uint8_t still_s25[25];
    wr_be32(still_s25 + 0,  25u);
    wr_be32(still_s25 + 4,  1u);
    wr_be32(still_s25 + 8,  17u);
    ff_memcpy(still_s25 + 12, "data", 4u);
    wr_be32(still_s25 + 16, 0x15u);
    wr_be32(still_s25 + 20, 0u);
    still_s25[24] = 0u; /* still-image-time = 0 */

    void *dst_h = io->open_w(out_mov_path);
    if (!dst_h) return -2;

    /* For camera-native layout (mdat before moov) OR faststart (moov before mdat):
     * Always place extra 25B sample inside a trailing tiny `mdat` box at EOF!
     * ISO-BMFF & QuickTime allow multiple `mdat` boxes, so placing our 25B sample in a
     * trailing `mdat` after `moov` (or before `moov`) means ZERO shift of original `mdat`!
     * Even better: if mdat < moov, put trailing 33B `mdat` right before `moov` ->
     * ZERO shift of original mdat, ZERO stco/co64 adjustment, 100% valid QuickTime! */
    int ok = 1;
    uint32_t out_cursor = 0u;

    /* Copy everything before moov verbatim (with smooth progress if mdat precedes moov!) */
    if (moov_off > 0u) {
        ok = io_copy_range_prog(io, vid_h, 0u, dst_h, moov_off, 10u, (moov_off > mdat_off) ? 80u : 2u);
        out_cursor = moov_off;
    }

    if (moov_off > mdat_off) {
        /* Camera-native layout (mdat before moov): append 33-byte trailing mdat for still-image-time, then new moov! */
        uint8_t smdat[8];
        wr_be32(smdat + 0, 8u + sizeof(still_s25));
        ff_memcpy(smdat + 4, "mdat", 4u);
        uint64_t sample_off = (uint64_t)out_cursor + 8u;
        ok = ok && io->write(dst_h, smdat, 8u) && io->write(dst_h, still_s25, sizeof(still_s25));
        out_cursor += 8u + (uint32_t)sizeof(still_s25);

        uint32_t extra_len = build_qt_live_boxes(
            s_exif_buf, EXIF_BUF_CAP, uuid_str, next_tid, timescale, duration, sample_off, sizeof(still_s25));
        if (extra_len == 0u) ok = 0;

        /* Write new moov header */
        uint8_t mhdr[8];
        wr_be32(mhdr + 0, moov_sz + extra_len);
        ff_memcpy(mhdr + 4, "moov", 4u);
        ok = ok && io->write(dst_h, mhdr, 8u);

        /* Stream-copy original moov children (patching next_track_id in mvhd) */
        if (ok && mvhd_off >= moov_off + moov_hdr_sz && mvhd_sz > 0u) {
            uint32_t pre = mvhd_off - (moov_off + moov_hdr_sz);
            if (pre > 0u) ok = io_copy_range(io, vid_h, moov_off + moov_hdr_sz, dst_h, pre);
            if (ok && io_read_at(io, vid_h, mvhd_off, s_io_out, mvhd_sz)) {
                if (s_io_out[8] == 0u && mvhd_sz >= 108u) wr_be32(s_io_out + 104, next_tid + 1u);
                else if (s_io_out[8] == 1u && mvhd_sz >= 120u) wr_be32(s_io_out + 116, next_tid + 1u);
                ok = io->write(dst_h, s_io_out, mvhd_sz);
            }
            uint32_t after_mvhd = mvhd_off + mvhd_sz;
            if (ok && moov_end > after_mvhd)
                ok = io_copy_range(io, vid_h, after_mvhd, dst_h, moov_end - after_mvhd);
        } else if (ok) {
            ok = io_copy_range(io, vid_h, moov_off + moov_hdr_sz, dst_h, moov_sz - moov_hdr_sz);
        }

        /* Append Apple meta + still-image-time trak */
        ok = ok && io->write(dst_h, s_exif_buf, extra_len);

        /* Copy any trailing bytes after moov (if any) */
        if (ok) ok = io_copy_to_eof(io, vid_h, moov_end, dst_h, 0);
    } else {
        /* Faststart layout (moov before mdat): replace original moov with `free` box of exact same size
         * (keeping mdat at exact original offset -> ZERO stco relocation!), copy mdat & rest,
         * then append trailing 33B mdat + full new moov at EOF! */
        uint8_t fhdr[8];
        wr_be32(fhdr + 0, moov_sz);
        ff_memcpy(fhdr + 4, "free", 4u);
        ok = ok && io->write(dst_h, fhdr, 8u) &&
             io_copy_range(io, vid_h, moov_off + 8u, dst_h, moov_sz - 8u);
        uint32_t tail_bytes = 0u;
        uint32_t est_tail = (uint32_t)((mdat_sz > 0u && mdat_sz < 0x7FFFFFFFu) ? mdat_sz : (25u * 1024u * 1024u));
        ok = ok && io_copy_to_eof_prog(io, vid_h, moov_end, dst_h, &tail_bytes, est_tail, 12u, 82u);
        out_cursor = moov_end + tail_bytes;

        uint8_t smdat[8];
        wr_be32(smdat + 0, 8u + sizeof(still_s25));
        ff_memcpy(smdat + 4, "mdat", 4u);
        uint64_t sample_off = (uint64_t)out_cursor + 8u;
        ok = ok && io->write(dst_h, smdat, 8u) && io->write(dst_h, still_s25, sizeof(still_s25));

        uint32_t extra_len = build_qt_live_boxes(
            s_exif_buf, EXIF_BUF_CAP, uuid_str, next_tid, timescale, duration, sample_off, sizeof(still_s25));
        uint8_t mhdr[8];
        wr_be32(mhdr + 0, moov_sz + extra_len);
        ff_memcpy(mhdr + 4, "moov", 4u);
        ok = ok && (extra_len > 0u) && io->write(dst_h, mhdr, 8u) &&
             io_copy_range(io, vid_h, moov_off + moov_hdr_sz, dst_h, moov_sz - moov_hdr_sz) &&
             io->write(dst_h, s_exif_buf, extra_len);
    }

    io->close(dst_h);
    return ok ? 0 : -3;
}

/* Extract embedded HD preview JPEG (0x0127 PREVIEW_FULL or 0x002E 1920x1280 JpgFromRaw) from a .RW2 */
static int rw2_find_preview_jpeg(const FmtIo *io, void *rw2_h, uint32_t *out_off, uint32_t *out_len) {
    uint8_t thdr[8];
    if (!io_read_at(io, rw2_h, 0u, thdr, 8u) ||
        thdr[0] != 'I' || thdr[1] != 'I' || (thdr[2] != 'U' && thdr[2] != '*'))
        return 0;
    uint32_t n0 = 0u;
    if (!tiff_read_ifd_stream(io, rw2_h, rd_le32(thdr + 4), s_ifd0_ents, MAX_IFD_ENTRIES, &n0))
        return 0;
    const TiffEnt *e = tiff_find(s_ifd0_ents, n0, 0x0127u);
    if (!e || e->byte_len < 4096u) e = tiff_find(s_ifd0_ents, n0, 0x002Eu);
    if (!e || e->byte_len < 4096u) return 0;
    uint8_t soi[2];
    if (!io_read_at(io, rw2_h, e->val_off, soi, 2u) || soi[0] != 0xFFu || soi[1] != 0xD8u)
        return 0;
    *out_off = e->val_off;
    *out_len = e->byte_len;
    return 1;
}

/* LFN-safe existence/size check (s_api->file_exists rejects long names) */
static int live_file_ok(const char *path)
{
    uint32_t fd = 0u;
    if (!s_api || !s_api->file_open || !path || !path[0]) return 0;
    if (s_api->file_open(path, S5_FOPEN_READ, &fd) != 0) return 0;
    int ok = 1;
    if (s_api->file_size64) {
        uint64_t sz = 0u;
        if (s_api->file_size64(fd, &sz) == 0) ok = (sz > 0u);
    }
    if (s_api->file_close) s_api->file_close(fd);
    return ok;
}

/* ---- Single-read source cache: load the MOV once into DRAM and serve both
 * Apple/Android builders from memory (pure-speed optimisation, no persistence
 * state touched -> zero robustness impact). ---- */
static uint8_t *s_src_mem;
static uint32_t s_src_mem_size, s_src_mem_pos, s_src_mem_h;
static char     s_src_mem_path[PATH_CAP];
static int      s_src_mem_on;
static FmtIo    s_vio;
static int      s_vio_init;

static void *vio_open_r(const char *path)
{
    if (s_src_mem_on && path && s_src_mem_path[0] && ff_streq_ci(path, s_src_mem_path)) {
        s_src_mem_pos = 0u;
        return (void *)1;
    }
    return s_s5_io.open_r(path);
}
static int vio_seek(void *h, uint32_t pos)
{
    if (h == (void *)1) { s_src_mem_pos = pos; return 1; }
    return s_s5_io.seek(h, pos);
}
static uint32_t vio_read(void *h, void *dst, uint32_t len)
{
    if (h == (void *)1) {
        if (s_src_mem_pos >= s_src_mem_size) return 0u;
        uint32_t avail = s_src_mem_size - s_src_mem_pos;
        if (len > avail) len = avail;
        ff_memcpy(dst, s_src_mem + s_src_mem_pos, len);
        s_src_mem_pos += len;
        return len;
    }
    return s_s5_io.read(h, dst, len);
}
static void vio_close(void *h)
{
    if (h == (void *)1) return;
    s_s5_io.close(h);
}

static void vio_cache_release(void)
{
    s_src_mem_on = 0;
    if (s_src_mem && s_src_mem_h) {
        ((void (*)(uint32_t))(uintptr_t)0x067E2F41u)(s_src_mem_h);
    }
    s_src_mem = 0; s_src_mem_size = 0u; s_src_mem_h = 0u;
    s_src_mem_path[0] = '\0';
}

static int vio_cache_load(const char *path)
{
    if (s_src_mem || !path || !path[0]) return 0;
    void *h = s_s5_io.open_r(path);
    if (!h) return 0;
    uint64_t sz64 = 0u;
    int ok = 0;
    if (s_api && s_api->file_size64 &&
        s_api->file_size64((uint32_t)(uintptr_t)h, &sz64) == 0 &&
        sz64 > 0u && sz64 < 0x30000000ull) {
        uint32_t sz = (uint32_t)sz64;
        uint32_t hh = ((uint32_t (*)(uint32_t, uint32_t, uint32_t))(uintptr_t)0x067E2E81u)(sz + 64u, 1u, 0u);
        if (hh) {
            uint32_t ba = ((uint32_t (*)(uint32_t))(uintptr_t)0x067E30C9u)(hh);
            uint32_t cap = ((uint32_t (*)(uint32_t))(uintptr_t)0x067E310Du)(hh);
            if (ba >= 0x06000000u && ba < 0x40000000u && cap >= sz) {
                uint32_t aligned = sz & ~31u;
                uint32_t got = aligned ? s_s5_io.read(h, (void *)(uintptr_t)ba, aligned) : 0u;
                if (got == aligned) {
                    if (sz > aligned) {
                        uint8_t tmp[32];
                        uint32_t tail = sz - aligned;
                        if (s_s5_io.read(h, tmp, tail) == tail)
                            ff_memcpy((uint8_t *)(uintptr_t)ba + aligned, tmp, tail);
                        else got = 0u;
                    }
                    if (got == aligned) {
                        if (!s_vio_init) {
                            s_vio = s_s5_io;
                            s_vio.open_r = vio_open_r;
                            s_vio.seek   = vio_seek;
                            s_vio.read   = vio_read;
                            s_vio.close  = vio_close;
                            s_vio_init   = 1;
                        }
                        s_src_mem = (uint8_t *)(uintptr_t)ba;
                        s_src_mem_size = sz;
                        s_src_mem_h = hh;
                        ff_strcpy(s_src_mem_path, path, sizeof(s_src_mem_path));
                        s_src_mem_on = 1;
                        ok = 1;
                    }
                }
                if (!ok) ((void (*)(uint32_t))(uintptr_t)0x067E2F41u)(hh);
            } else {
                ((void (*)(uint32_t))(uintptr_t)0x067E2F41u)(hh);
            }
        }
    }
    s_s5_io.close(h);
    return ok;
}

__attribute__((noinline))
static int fmt_convert_video_live(
    const FmtIo *io, const char *vid_path, const char *explicit_cover_jpg,
    const char *fallback_cover_jpg, int platform, uint32_t seq_id,
    char *actual_out, uint32_t out_cap, int hq_heic, int android_heic
) {
    void *vid_h = io->open_r(vid_path);
    if (!vid_h) return -1;

    void *cov_h = 0;
    int cov_is_vid = 0;
    uint32_t cov_off = 0u, cov_len = 0u;

    if (explicit_cover_jpg && explicit_cover_jpg[0]) {
        cov_h = io->open_r(explicit_cover_jpg);
        if (cov_h) {
            uint32_t clen = ff_strlen(explicit_cover_jpg);
            if (clen >= 4u && ff_streq_ci(explicit_cover_jpg + clen - 4u, ".RW2")) {
                if (!rw2_find_preview_jpeg(io, cov_h, &cov_off, &cov_len)) {
                    io->close(cov_h);
                    cov_h = 0;
                }
            }
        }
    }
    if (!cov_h && fallback_cover_jpg && fallback_cover_jpg[0]) {
        /* Blurry 416x240 MP4 thumbnail cover fallback permanently removed (unusable quality!).
         * Only crisp HD .JPG or .RW2 (1920x1280 preview) covers are accepted. */
        cov_h = io->open_r(fallback_cover_jpg);
        if (cov_h) {
            uint32_t flen = ff_strlen(fallback_cover_jpg);
            if (flen >= 4u && ff_streq_ci(fallback_cover_jpg + flen - 4u, ".RW2")) {
                if (!rw2_find_preview_jpeg(io, cov_h, &cov_off, &cov_len)) {
                    io->close(cov_h);
                    cov_h = 0;
                }
            }
        }
    }
    if (!cov_h) {
        io->close(vid_h);
        return -2; /* No HD cover available */
    }

    char drv = path_drive_letter(vid_path);
    char dir[32];
    /* Direct-to-LIVE write: no LTMP staging / no second full copy (journal covers power-loss). */
    path_build_dir(drv, "LIVE", dir, sizeof(dir));
    io->mkdir_p(dir);

    /* Build deterministic UUID + 8.3 filenames */
    char uuid[40];
    uint32_t up = 0u;
    ff_strcat(uuid, &up, sizeof(uuid), "S5LIVE00-2026-4000-8000-");
    ff_strcat_u32_pad(uuid, &up, sizeof(uuid), seq_id, 12u);

    char stem_l[12], stem_m_lfn[20], stem_m_83[12];
    uint32_t sp = 0u;
    ff_strcat(stem_l, &sp, sizeof(stem_l), "L");
    ff_strcat_u32_pad(stem_l, &sp, sizeof(stem_l), seq_id % 10000000u, 7u);
    /* Android Motion Photo naming: exFAT tries "MVIMG_XXXX.MP.JPG" (matches BOTH MVIMG_* and *.MP.JPG!),
     * with automatic FAT32 8.3 fallback "MV_XXXMP.JPG" (8-char stem ending with MP)! */
    sp = 0u;
    ff_strcat(stem_m_lfn, &sp, sizeof(stem_m_lfn), "MVIMG_");
    ff_strcat_u32_pad(stem_m_lfn, &sp, sizeof(stem_m_lfn), seq_id % 10000u, 4u);
    ff_strcat(stem_m_lfn, &sp, sizeof(stem_m_lfn), ".MP");
    sp = 0u;
    ff_strcat(stem_m_83, &sp, sizeof(stem_m_83), "MV_");
    ff_strcat_u32_pad(stem_m_83, &sp, sizeof(stem_m_83), seq_id % 1000u, 3u);
    ff_strcat(stem_m_83, &sp, sizeof(stem_m_83), "MP");

    int rc = 0;
    char out_jpg[PATH_CAP], out_mov[PATH_CAP];
    if (platform == LIVE_PLAT_APPLE || platform == LIVE_PLAT_BOTH) {
        path_build_out(drv, "LIVE", stem_l, hq_heic ? ".HEIC" : ".JPG", out_jpg, sizeof(out_jpg));
        path_build_out(drv, "LIVE", stem_l, ".MOV", out_mov, sizeof(out_mov));
        if (hq_heic)
            rc = fmt_live_apple_heif(io, vid_h, uuid, out_jpg, 0, 0u, 0);
        else
            rc = fmt_live_apple_jpg(io, cov_h, cov_off, cov_len, uuid, out_jpg);
        if (rc == 0)
            rc = fmt_live_apple_mov(io, vid_h, uuid, out_mov);
        if (rc == 0 && actual_out) ff_strcpy(actual_out, out_mov, out_cap);
    }
    if (rc == 0 && platform != LIVE_PLAT_APPLE) {
        int and_plat = (platform == LIVE_PLAT_BOTH) ? LIVE_PLAT_ANDROID : platform;
        path_build_out(drv, "LIVE", stem_m_lfn, android_heic ? ".HEIC" : ".JPG",
                       out_jpg, sizeof(out_jpg));
        if (android_heic) {
            rc = fmt_live_android_heic(io, vid_h, out_jpg);
            if (rc == -2) {
                /* FAT32 8.3 fallback: MV_xxxMP.HEIC */
                path_build_out(drv, "LIVE", stem_m_83, ".HEIC", out_jpg, sizeof(out_jpg));
                rc = fmt_live_android_heic(io, vid_h, out_jpg);
            }
        } else {
            rc = fmt_live_android(io, cov_h, cov_off, cov_len, vid_h, out_jpg, and_plat);
            if (rc == -2) {
                /* FAT32 8.3 fallback on <=32GB SDHC cards */
                path_build_out(drv, "LIVE", stem_m_83, ".JPG", out_jpg, sizeof(out_jpg));
                rc = fmt_live_android(io, cov_h, cov_off, cov_len, vid_h, out_jpg, and_plat);
            }
        }
        if (rc == 0 && actual_out) ff_strcpy(actual_out, out_jpg, out_cap);
    }

    if (!cov_is_vid) io->close(cov_h);
    io->close(vid_h);
    return rc;
}

static int live_ltmp_to_live(const char *src, char *dst, uint32_t cap) {
    if (!src || ff_strlen(src) < 7u || src[1] != ':' || src[2] != '\\' ||
        src[3] != 'L' || src[4] != 'T' || src[5] != 'M' || src[6] != 'P')
        return 0;
    ff_strcpy(dst, src, cap);
    dst[3] = 'L'; dst[4] = 'I'; dst[5] = 'V'; dst[6] = 'E';
    return 1;
}

__attribute__((noinline))
static int live_copy_temp_to_final(const char *src, const char *dst) {
    void *in = s_s5_io.open_r(src);
    if (!in) return 0;
    void *out = s_s5_io.open_w(dst);
    if (!out) { s_s5_io.close(in); return 0; }
    int ok = 1;
    uint32_t total = 0u;
    while (!s_abort_flag) {
        uint32_t r = s_s5_io.read(in, s_big_buf, BIG_COPY_CHUNK);
        if (r == 0u) break;
        if (!s_s5_io.write(out, s_big_buf, r)) { ok = 0; break; }
        total += r;
        if (s_api->yield_ms && (total & 0x3FFFu) == 0u) s_api->yield_ms(1u);
    }
    s_s5_io.close(out);
    s_s5_io.close(in);
    if (!ok || total == 0u || s_abort_flag) return 0;
    return 1;
}

__attribute__((noinline))
__attribute__((unused)) static int live_commit_outputs(const char *src_path, int platform,
                               uint32_t seq_id, const char *tmp_actual, int apple_heic) {
    char drv = path_drive_letter(src_path);
    char live_dir[32], tmp_jpg[PATH_CAP], tmp_mov[PATH_CAP];
    char fin_jpg[PATH_CAP], fin_mov[PATH_CAP], tmp_android[PATH_CAP], fin_android[PATH_CAP];
    path_build_dir(drv, "LIVE", live_dir, sizeof(live_dir));
    s_s5_io.mkdir_p(live_dir);

    if (platform == LIVE_PLAT_APPLE || platform == LIVE_PLAT_BOTH) {
        char stem_l[12]; uint32_t sp = 0u;
        ff_strcat(stem_l, &sp, sizeof(stem_l), "L");
        ff_strcat_u32_pad(stem_l, &sp, sizeof(stem_l), seq_id % 10000000u, 7u);
        path_build_out(drv, "LTMP", stem_l, apple_heic ? ".HEIC" : ".JPG", tmp_jpg, sizeof(tmp_jpg));
        path_build_out(drv, "LTMP", stem_l, ".MOV", tmp_mov, sizeof(tmp_mov));
        path_build_out(drv, "LIVE", stem_l, apple_heic ? ".HEIC" : ".JPG", fin_jpg, sizeof(fin_jpg));
        path_build_out(drv, "LIVE", stem_l, ".MOV", fin_mov, sizeof(fin_mov));
        /* MOV first, then the still: a torn commit can never pair new JPG with old MOV. */
        if (!live_copy_temp_to_final(tmp_mov, fin_mov) ||
            !live_copy_temp_to_final(tmp_jpg, fin_jpg))
            return -20;
        if (s_api->file_unlink) {
            (void)s_api->file_unlink(tmp_mov);
            (void)s_api->file_unlink(tmp_jpg);
        }
    }
    if (platform != LIVE_PLAT_APPLE) {
        if (!live_ltmp_to_live(tmp_actual, fin_android, sizeof(fin_android))) return -21;
        ff_strcpy(tmp_android, tmp_actual, sizeof(tmp_android));
        if (!live_copy_temp_to_final(tmp_android, fin_android)) return -22;
        if (s_api->file_unlink) (void)s_api->file_unlink(tmp_android);
    }
    return 0;
}

/* ============================================================================
 * MODULE 4: Compact Pure-Integer Baseline JPEG Thumbnail Decoder (160x120 RGBA8888)
 *   - Decodes Panasonic .JPG EXIF IFD1 (160x120) & .MOV/.MP4 moov/PANA (320x240) thumbs
 *   - 0 bytes extra .bss (uses s_big_buf[0..76799] RGBA + s_big_buf[76800..] JPEG + s_exif_buf ctx)
 *   - Zero-FPU, ~256B stack, bottom-up OpenVG row order, 128B-aligned DMP hardware safe!
 * ============================================================================ */

typedef struct {
    int32_t  maxcode[17];
    int32_t  valoff[17];
    uint8_t  val[256];
    uint8_t  valid;
} JpgHuff;

typedef struct {
    const uint8_t *data;
    uint32_t       len;
    uint32_t       pos;
    uint32_t       bitbuf;
    int32_t        bitcnt;
    uint16_t       qt[4][64];
    JpgHuff        dc[2];
    JpgHuff        ac[2];
    uint16_t       w, h;
    uint8_t        ncomp;
    uint8_t        cid[3], hsf[3], vsf[3], qid[3], dct[3], act[3];
    uint8_t        max_h, max_v;
    uint16_t       dri;
    int32_t        pred[3];
    int32_t        blk[64];
    uint8_t        mcu_y[4][64];
    uint8_t        mcu_cb[64];
    uint8_t        mcu_cr[64];
} JpgDec;

static const uint8_t k_jpg_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static inline uint8_t jpg_clamp8(int32_t v) {
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
}

static inline int32_t jpg_get_bit(JpgDec *d) {
    if (d->bitcnt == 0) {
        if (d->pos >= d->len) return 0;
        uint8_t b = d->data[d->pos++];
        if (b == 0xFFu) {
            if (d->pos < d->len && d->data[d->pos] == 0x00u) {
                d->pos++; /* stuffed 0xFF00 -> literal 0xFF */
            } else {
                if (d->pos > 0u) d->pos--; /* hit marker -> don't consume */
                b = 0u;
            }
        }
        d->bitbuf = b;
        d->bitcnt = 8;
    }
    d->bitcnt--;
    return (int32_t)((d->bitbuf >> d->bitcnt) & 1u);
}

static inline int32_t jpg_get_bits(JpgDec *d, int32_t n) {
    int32_t v = 0;
    for (int32_t i = 0; i < n; ++i) v = (v << 1) | jpg_get_bit(d);
    return v;
}

static inline int32_t jpg_extend(int32_t v, int32_t n) {
    if (n <= 0) return 0;
    if (v < (1 << (n - 1))) v -= (1 << n) - 1;
    return v;
}

static int32_t jpg_huff_dec(JpgDec *d, const JpgHuff *h) {
    int32_t code = 0;
    for (int32_t len = 1; len <= 16; ++len) {
        code = (code << 1) | jpg_get_bit(d);
        if (code <= h->maxcode[len]) {
            int32_t idx = code + h->valoff[len];
            if (idx >= 0 && idx < 256) return (int32_t)h->val[idx];
            return -1;
        }
    }
    return -1;
}

/* Standard integer Loeffler 8x8 IDCT (IJG constants, 13-bit fixed-point, Zero-FPU!) */
__attribute__((optimize("O2")))
static void jpg_idct_8x8(const int32_t in[64], uint8_t out[64]) {
    int32_t ws[64];
    for (int32_t r = 0; r < 8; ++r) {
        const int32_t *ip = in + r * 8;
        int32_t *op = ws + r * 8;
        if ((ip[1] | ip[2] | ip[3] | ip[4] | ip[5] | ip[6] | ip[7]) == 0) {
            int32_t dc = ip[0] << 2;
            op[0] = op[1] = op[2] = op[3] = op[4] = op[5] = op[6] = op[7] = dc;
            continue;
        }
        int32_t z2 = ip[2], z3 = ip[6];
        int32_t z1 = (z2 + z3) * 4433;
        int32_t t2 = z1 + z3 * (-15137);
        int32_t t3 = z1 + z2 * 6270;
        int32_t t0 = (ip[0] + ip[4]) << 13;
        int32_t t1 = (ip[0] - ip[4]) << 13;
        int32_t x0 = t0 + t3 + 1024;
        int32_t x3 = t0 - t3 + 1024;
        int32_t x1 = t1 + t2 + 1024;
        int32_t x2 = t1 - t2 + 1024;

        t0 = ip[7]; t1 = ip[5]; t2 = ip[3]; t3 = ip[1];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2;
        int32_t z4 = t1 + t3;
        int32_t z5 = (z3 + z4) * 9633;
        t0 *= 2446; t1 *= 16819; t2 *= 25172; t3 *= 12299;
        z1 *= (-7373); z2 *= (-20995); z3 *= (-16069); z4 *= (-3196);
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;

        op[0] = (x0 + t3) >> 11; op[7] = (x0 - t3) >> 11;
        op[1] = (x1 + t2) >> 11; op[6] = (x1 - t2) >> 11;
        op[2] = (x2 + t1) >> 11; op[5] = (x2 - t1) >> 11;
        op[3] = (x3 + t0) >> 11; op[4] = (x3 - t0) >> 11;
    }
    for (int32_t c = 0; c < 8; ++c) {
        int32_t *ip = ws + c;
        uint8_t *op = out + c;
        int32_t z2 = ip[16], z3 = ip[48];
        int32_t z1 = (z2 + z3) * 4433;
        int32_t t2 = z1 + z3 * (-15137);
        int32_t t3 = z1 + z2 * 6270;
        int32_t t0 = (ip[0] + ip[32]) << 13;
        int32_t t1 = (ip[0] - ip[32]) << 13;
        int32_t x0 = t0 + t3 + 131072;
        int32_t x3 = t0 - t3 + 131072;
        int32_t x1 = t1 + t2 + 131072;
        int32_t x2 = t1 - t2 + 131072;

        t0 = ip[56]; t1 = ip[40]; t2 = ip[24]; t3 = ip[8];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2;
        int32_t z4 = t1 + t3;
        int32_t z5 = (z3 + z4) * 9633;
        t0 *= 2446; t1 *= 16819; t2 *= 25172; t3 *= 12299;
        z1 *= (-7373); z2 *= (-20995); z3 *= (-16069); z4 *= (-3196);
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;

        op[0]  = jpg_clamp8(((x0 + t3) >> 18) + 128);
        op[56] = jpg_clamp8(((x0 - t3) >> 18) + 128);
        op[8]  = jpg_clamp8(((x1 + t2) >> 18) + 128);
        op[48] = jpg_clamp8(((x1 - t2) >> 18) + 128);
        op[16] = jpg_clamp8(((x2 + t1) >> 18) + 128);
        op[40] = jpg_clamp8(((x2 - t1) >> 18) + 128);
        op[24] = jpg_clamp8(((x3 + t0) >> 18) + 128);
        op[32] = jpg_clamp8(((x3 - t0) >> 18) + 128);
    }
}

static int jpg_decode_block(JpgDec *d, int32_t comp, uint8_t out[64]) {
    ff_memset(d->blk, 0u, sizeof(d->blk));
    const JpgHuff *hdc = &d->dc[d->dct[comp] & 1u];
    const JpgHuff *hac = &d->ac[d->act[comp] & 1u];
    const uint16_t *qt = d->qt[d->qid[comp] & 3u];
    if (!hdc->valid || !hac->valid) return 0;

    int32_t s = jpg_huff_dec(d, hdc);
    if (s < 0 || s > 15) return 0;
    int32_t diff = (s > 0) ? jpg_extend(jpg_get_bits(d, s), s) : 0;
    d->pred[comp] += diff;
    d->blk[0] = d->pred[comp] * (int32_t)qt[0];

    for (int32_t k = 1; k < 64; ) {
        int32_t rs = jpg_huff_dec(d, hac);
        if (rs < 0) return 0;
        if (rs == 0) break; /* EOB */
        int32_t run = (rs >> 4) & 0x0F;
        int32_t sz  = rs & 0x0F;
        k += run;
        if (k >= 64) break;
        if (sz > 0) {
            int32_t v = jpg_extend(jpg_get_bits(d, sz), sz);
            d->blk[k_jpg_zigzag[k]] = v * (int32_t)qt[k];
        }
        k++;
    }
    jpg_idct_8x8(d->blk, out);
    return 1;
}

/* Decode Baseline SOF0 JPEG (src, src_len) directly into bottom-up 160x120 RGBA8888 (out_rgba)! */
static int jpeg_decode_thumb_160x120(const uint8_t *src, uint32_t src_len, uint32_t *out_rgba) {
    if (!src || src_len < 64u || src[0] != 0xFFu || src[1] != 0xD8u) return 0;
    JpgDec *d = (JpgDec *)(void *)s_exif_buf;
    ff_memset(d, 0u, sizeof(*d));
    d->data = src;
    d->len  = src_len;

    uint32_t p = 2u;
    int got_sof = 0, got_sos = 0;
    while (p + 4u <= src_len) {
        if (src[p] != 0xFFu) { p++; continue; }
        while (p < src_len && src[p] == 0xFFu) p++;
        if (p >= src_len) break;
        uint8_t mk = src[p++];
        if (mk == 0xD9u) break;
        if (mk == 0xD8u || (mk >= 0xD0u && mk <= 0xD7u)) continue;
        if (p + 2u > src_len) break;
        uint32_t seg_len = rd_be16(src + p);
        if (seg_len < 2u || p + seg_len > src_len) break;
        uint32_t sp = p + 2u, se = p + seg_len;

        if (mk == 0xDBu) { /* DQT */
            while (sp < se) {
                uint8_t pq = src[sp++];
                uint8_t tq = pq & 0x0Fu;
                uint8_t prec = pq >> 4;
                if (tq >= 4u) break;
                for (uint32_t i = 0u; i < 64u && sp < se; ++i) {
                    d->qt[tq][i] = prec ? ((sp + 2u <= se) ? (uint16_t)rd_be16(src + sp) : 1u) : (uint16_t)src[sp];
                    sp += prec ? 2u : 1u;
                }
            }
        } else if (mk == 0xC4u) { /* DHT */
            while (sp + 17u <= se) {
                uint8_t tc_th = src[sp++];
                uint8_t tc = (tc_th >> 4) & 1u;
                uint8_t th = tc_th & 1u;
                JpgHuff *h = tc ? &d->ac[th] : &d->dc[th];
                uint8_t bits[17];
                uint32_t tot = 0u;
                for (uint32_t i = 1u; i <= 16u; ++i) { bits[i] = src[sp++]; tot += bits[i]; }
                if (tot > 256u || sp + tot > se) break;
                ff_memcpy(h->val, src + sp, tot);
                sp += tot;
                int32_t code = 0, k = 0;
                for (uint32_t i = 1u; i <= 16u; ++i) {
                    if (bits[i] == 0u) {
                        h->maxcode[i] = -1;
                        h->valoff[i] = 0;
                    } else {
                        h->valoff[i] = k - code;
                        k += (int32_t)bits[i];
                        code += (int32_t)bits[i] - 1;
                        h->maxcode[i] = code;
                        code++;
                    }
                    code <<= 1;
                }
                h->valid = 1u;
            }
        } else if (mk == 0xC0u) { /* SOF0 Baseline */
            if (sp + 6u <= se && src[sp] == 8u) {
                d->h = rd_be16(src + sp + 1);
                d->w = rd_be16(src + sp + 3);
                d->ncomp = src[sp + 5];
                sp += 6u;
                if (d->w == 0u || d->h == 0u || d->w > 1280u || d->h > 960u || (d->ncomp != 1u && d->ncomp != 3u))
                    return 0;
                d->max_h = 1u; d->max_v = 1u;
                for (uint32_t c = 0u; c < d->ncomp && sp + 3u <= se; ++c) {
                    d->cid[c] = src[sp++];
                    uint8_t sf = src[sp++];
                    d->hsf[c] = (sf >> 4) & 0x0Fu;
                    d->vsf[c] = sf & 0x0Fu;
                    d->qid[c] = src[sp++];
                    if (d->hsf[c] > d->max_h) d->max_h = d->hsf[c];
                    if (d->vsf[c] > d->max_v) d->max_v = d->vsf[c];
                }
                if (d->max_h > 2u || d->max_v > 2u) return 0;
                got_sof = 1;
            }
        } else if (mk == 0xDDu && sp + 2u <= se) { /* DRI */
            d->dri = rd_be16(src + sp);
        } else if (mk == 0xDAu) { /* SOS */
            if (!got_sof || sp + 1u > se) return 0;
            uint8_t ns = src[sp++];
            for (uint32_t i = 0u; i < ns && sp + 2u <= se; ++i) {
                uint8_t cs = src[sp++], td_ta = src[sp++];
                for (uint32_t c = 0u; c < d->ncomp; ++c) {
                    if (d->cid[c] == cs) {
                        d->dct[c] = (td_ta >> 4) & 1u;
                        d->act[c] = td_ta & 1u;
                    }
                }
            }
            d->pos = se;
            got_sos = 1;
            break;
        }
        p = se;
    }
    if (!got_sof || !got_sos) return 0;

    /* Clear output to pure opaque dark background */
    for (uint32_t i = 0u; i < THUMB_W * THUMB_H; ++i) out_rgba[i] = 0xFF141210u;

    uint32_t mcu_w = (uint32_t)d->max_h * 8u;
    uint32_t mcu_h = (uint32_t)d->max_v * 8u;
    uint32_t mcus_x = (d->w + mcu_w - 1u) / mcu_w;
    uint32_t mcus_y = (d->h + mcu_h - 1u) / mcu_h;
    uint32_t mcu_cnt = 0u;
    uint32_t y_blks = (uint32_t)d->hsf[0] * (uint32_t)d->vsf[0];
    if (y_blks > 4u) return 0;

    for (uint32_t my = 0u; my < mcus_y; ++my) {
        for (uint32_t mx = 0u; mx < mcus_x; ++mx) {
            if (d->dri > 0u && mcu_cnt > 0u && (mcu_cnt % d->dri) == 0u) {
                d->bitcnt = 0;
                d->pred[0] = d->pred[1] = d->pred[2] = 0;
                if (d->pos + 2u <= d->len && d->data[d->pos] == 0xFFu &&
                    d->data[d->pos + 1u] >= 0xD0u && d->data[d->pos + 1u] <= 0xD7u)
                    d->pos += 2u;
            }
            for (uint32_t bi = 0u; bi < y_blks; ++bi) {
                if (!jpg_decode_block(d, 0, d->mcu_y[bi])) return 1;
            }
            if (d->ncomp == 3u) {
                if (!jpg_decode_block(d, 1, d->mcu_cb)) return 1;
                if (!jpg_decode_block(d, 2, d->mcu_cr)) return 1;
            }
            mcu_cnt++;

            /* Rasterize MCU pixels directly into bottom-up THUMB_W x THUMB_H RGBA8888 (gap-free up/down scale!) */
            for (uint32_t py = 0u; py < mcu_h; ++py) {
                uint32_t sy = my * mcu_h + py;
                if (sy >= d->h) break;
                uint32_t dy0 = (sy * THUMB_H) / d->h;
                uint32_t dy1 = ((sy + 1u) * THUMB_H) / d->h;
                if (dy1 <= dy0) dy1 = dy0 + 1u;
                if (dy1 > THUMB_H) dy1 = THUMB_H;
                uint32_t cy = (d->max_v == 2u) ? (py >> 1) : py;
                for (uint32_t px = 0u; px < mcu_w; ++px) {
                    uint32_t sx = mx * mcu_w + px;
                    if (sx >= d->w) break;
                    uint32_t dx0 = (sx * THUMB_W) / d->w;
                    uint32_t dx1 = ((sx + 1u) * THUMB_W) / d->w;
                    if (dx1 <= dx0) dx1 = dx0 + 1u;
                    if (dx1 > THUMB_W) dx1 = THUMB_W;
                    uint32_t by_idx = ((py >> 3) * (uint32_t)d->hsf[0]) + (px >> 3);
                    int32_t yv = (int32_t)d->mcu_y[by_idx][((py & 7u) << 3) | (px & 7u)];
                    int32_t rv, gv, bv;
                    if (d->ncomp == 3u) {
                        uint32_t cx = (d->max_h == 2u) ? (px >> 1) : px;
                        int32_t cb = (int32_t)d->mcu_cb[(cy << 3) | cx] - 128;
                        int32_t cr = (int32_t)d->mcu_cr[(cy << 3) | cx] - 128;
                        rv = yv + ((91881 * cr + 32768) >> 16);
                        gv = yv - ((22554 * cb + 46802 * cr + 32768) >> 16);
                        bv = yv + ((116130 * cb + 32768) >> 16);
                    } else {
                        rv = gv = bv = yv;
                    }
                    uint32_t pix = (uint32_t)jpg_clamp8(rv)
                                 | ((uint32_t)jpg_clamp8(gv) << 8)
                                 | ((uint32_t)jpg_clamp8(bv) << 16)
                                 | 0xFF000000u;
                    for (uint32_t dyi = dy0; dyi < dy1; ++dyi) {
                        uint32_t *drow = out_rgba + ((THUMB_H - 1u) - dyi) * THUMB_W;
                        for (uint32_t dxi = dx0; dxi < dx1; ++dxi) drow[dxi] = pix;
                    }
                }
            }
        }
    }
    return 1;
}

/* Marker-aware EOI finder in memory buffer (never falsely clips on FF D9 inside DQT/DHT!) */
static uint32_t jpeg_find_eoi_mem(const uint8_t *buf, uint32_t max_len) {
    if (max_len < 64u || buf[0] != 0xFFu || buf[1] != 0xD8u) return 0u;
    uint32_t p = 2u;
    int got_sof = 0, got_sos = 0;
    while (p + 4u <= max_len) {
        if (buf[p] != 0xFFu) return 0u;
        while (p < max_len && buf[p] == 0xFFu) p++;
        if (p >= max_len) return 0u;
        uint8_t mk = buf[p++];
        if (mk == 0xD9u) return p;
        if (mk == 0xD8u || (mk >= 0xD0u && mk <= 0xD7u) || mk == 0x01u) continue;
        if (p + 2u > max_len) return 0u;
        uint32_t slen = rd_be16(buf + p);
        if (slen < 2u || p + slen > max_len) return 0u;
        if (mk == 0xC0u || mk == 0xC2u) got_sof = 1;
        p += slen;
        if (mk == 0xDAu) { got_sos = 1; break; }
    }
    if (!got_sof || !got_sos) return 0u;
    for (uint32_t i = p; i + 1u < max_len; ++i) {
        if (buf[i] == 0xFFu) {
            uint8_t nx = buf[i + 1u];
            if (nx == 0xD9u) return i + 2u;
            if (nx == 0x00u) i++; /* stuffed literal 0xFF */
        }
    }
    return 0u;
}

/* Extract & decode embedded thumbnail of a .MOV/.MP4 (moov/PANA JPEG) or .JPG (EXIF IFD1 thumb)
 * directly into 128B-aligned s_big_buf[0..76799] (160x120 RGBA8888, 0 B extra .bss!). */
static int fmt_decode_preview_thumb(const FmtIo *io, const char *path, int is_video, uint32_t *dst_rgba) {
    if (!path || !path[0] || !dst_rgba) return 0;
    void *h = io->open_r(path);
    if (!h && path[1] == ':' && (path[0] == 'A' || path[0] == 'B' || path[0] == 'a' || path[0] == 'b')) {
        char alt[PATH_CAP];
        ff_strcpy(alt, path, PATH_CAP);
        alt[0] = (alt[0] == 'A' || alt[0] == 'a') ? 'B' : 'A';
        h = io->open_r(alt);
    }
    if (!h) return 0;

    uint8_t *jbuf = s_big_buf;
    uint32_t jlen = 0u;

    if (is_video) {
        uint32_t toff = 0u, tlen = 0u;
        if (mp4_find_embedded_jpeg(io, h, &toff, &tlen) && tlen >= 512u && tlen <= THUMB_JPEG_MAX) {
            if (io_read_at(io, h, toff, jbuf, tlen))
                jlen = tlen;
        }
    } else {
        /* Scan first 64 KiB of .JPG APP1 Exif for embedded IFD1 thumbnail (marker-aware EOI!) */
        uint32_t got = io->read(h, jbuf, THUMB_JPEG_MAX);
        if (got >= 128u && jbuf[0] == 0xFFu && jbuf[1] == 0xD8u) {
            for (uint32_t i = 4u; i + 3u < got; ++i) {
                if (jbuf[i] == 0xFFu && jbuf[i + 1u] == 0xD8u && jbuf[i + 2u] == 0xFFu) {
                    uint8_t m = jbuf[i + 3u];
                    if ((m >= 0xE0u && m <= 0xEFu) || m == 0xDBu || m == 0xC4u || m == 0xC0u) {
                        uint32_t elen = jpeg_find_eoi_mem(jbuf + i, got - i);
                        if (elen >= 256u) {
                            jlen = elen;
                            ff_memcpy(jbuf, jbuf + i, jlen);
                            break;
                        }
                    }
                }
            }
        }
    }
    io->close(h);

    if (jlen < 256u) return 0;
    return jpeg_decode_thumb_160x120(jbuf, jlen, dst_rgba);
}

/* ============================================================================
 * Runtime Plugin Glue: FS Hooks, Background uITRON Worker, Power-Off & UI
 * ============================================================================ */
#ifndef FMTFAC_HOST_TEST

typedef uint32_t (*hook_fs_open_t)(uint32_t drv, uint32_t *out_fd, const char *rel, uint32_t mode);
typedef uint32_t (*hook_fs_close_t)(uint32_t fd, uint32_t flags);
typedef void     (*pwr_off_fn_t)(void);
typedef void     (*hook_phys_alt_t)(const uint32_t *pkt);
typedef uint32_t (*hook_rec_limit_t)(void);
typedef void     (*fw_void_fn_t)(void);
typedef uint32_t (*fw_u32_fn_t)(void);
typedef void     (*fw_soft_key_t)(uint32_t mask, uint32_t state);

typedef struct {
    uint32_t tskatr;
    uint32_t exinf;
    void    *task;
    uint32_t itskpri;
    uint32_t stksz;
    void    *stk;
} S5Ctsk;

typedef int32_t (*rtos_cre_tsk_t)(int32_t tid, const S5Ctsk *pk);
typedef int32_t (*rtos_set_aff_t)(int32_t tid, uint32_t mask);
typedef int32_t (*rtos_sta_tsk_t)(int32_t tid, uint32_t stacd);
typedef int32_t (*rtos_wup_tsk_t)(int32_t tid);
typedef int32_t (*rtos_tslp_tsk_t)(int32_t tmout);

typedef struct {
    uint8_t  used;
    uint8_t  kind; /* 1=HSP, 2=RW2, 3=JPG, 4=VID */
    uint16_t pad;
    uint32_t fd;
    uint32_t drv;  /* Raw hardware volume handle from s5_fw_fs_open */
    char     rel[PATH_CAP];
} OpenFdSlot;

typedef struct {
    uint8_t  type;      /* JOB_* */
    uint8_t  is_manual; /* 1 = manually triggered (0ms settle wait) */
    uint8_t  pad[2];
    uint32_t drv;
    char     src[PATH_CAP];
    char     aux[PATH_CAP]; /* companion JPG or explicit cover JPG */
} FmtJob;

#define WORKER_STK_WORDS 4096u /* 16 KiB stack — >20x max_stack (776B) & >3x exFAT/SDMMC safety margin */
#define WORKER_CANARY    0xDEADBEEFu

static OpenFdSlot s_open_fds[OPEN_FD_SLOTS];
static FmtJob     s_jobs[JOB_QUEUE_CAP];
static volatile uint32_t s_q_head = 0u;
static volatile uint32_t s_q_tail = 0u;
static volatile uint32_t s_busy   = 0u;
static volatile uint32_t s_cur_job_type = 0u;
static volatile uint32_t s_stopping = 0u;
static volatile int32_t  s_worker_tid = -1;
static volatile uint8_t  s_worker_exited = 0u;
static uint32_t          s_worker_stk[WORKER_STK_WORDS] __attribute__((aligned(8)));

/* Hardware volume handle lookup for Slot 1 (A:) and Slot 2 (B:) */
static volatile uint32_t s_drv_a = 0xFFFFFFFFu;
static volatile uint32_t s_drv_b = 0xFFFFFFFFu;

/* HUD & Live Workshop Thumbnail Preview state (Core 1 decodes into s_big_buf, Core 0 OpenVG blits!) */
static S5UiHandle        s_hud_id    = S5_UI_INVALID_HANDLE;
static S5UiHandle        s_l2_live   = S5_UI_INVALID_HANDLE;
static volatile uint32_t s_hud_done_active = 0u;
static volatile uint32_t s_play_warn_ticks = 0u;
static char              s_hud_done_msg[64];

/* Dual side-by-side 208x136 preview buffers (allocated from 16 MiB managed DRAM heap -> 0 B .bss!) */
static uint32_t         *s_vid_rgba        = 0;
static uint32_t         *s_cov_rgba        = 0;
static volatile uint8_t  s_vid_thumb_ok    = 0u;
static volatile uint8_t  s_cov_thumb_ok    = 0u;
static char              s_vid_drawn_path[PATH_CAP];
static char              s_cov_drawn_path[PATH_CAP];
static volatile uint8_t  s_jump_pb_pending = 0u; /* 1 = worker injects PLAY key after Luminol menu closes */
__attribute__((unused)) static volatile uint32_t s_thumb_ready     = 0u;
__attribute__((unused)) static volatile uint32_t s_thumb_failed    = 0u;
__attribute__((unused)) static volatile uint32_t s_thumb_is_vid    = 0u;
__attribute__((unused)) static volatile uint32_t s_thumb_want_seq  = 0u;
__attribute__((unused)) static volatile uint32_t s_thumb_drawn_seq = 0u;
__attribute__((unused)) static volatile uint32_t s_thumb_want_vid  = 1u;
__attribute__((unused)) static char              s_thumb_want_path[PATH_CAP];
__attribute__((unused)) static char              s_thumb_name[20];
static volatile uint8_t  s_hsp_mode_active = 0u; /* 1 when HSP (.HSP / HLG RAW 0x0126=2) was captured */

/* 3-second Live Photo recording auto-stop + Read-only .bss Video-YUV Probe (Path A) + LiveView shutter auto-hide */
#define ADDR_DISP_PLANE_LCD     0x090E44C4u /* Verified 0x06486FCC: DisplayPlaneObj ch0 (LCD, MMIO 0x7C051000) */
#define ADDR_DISP_PLANE_HDMI    0x090E456Cu /* Verified 0x06486FBA: DisplayPlaneObj ch3 (HDMI, MMIO 0x7C055000) */
#define ADDR_DISP_PLANE_EVF     0x090E4614u /* Verified 0x06486FC8: DisplayPlaneObj ch1 (EVF, MMIO 0x7C053000) */
#define ADDR_DISP_CH_BASE       0x090DB808u /* Verified 0x065ED9C2: DisplayChObj[0..3], stride 0x2190 */
#define DISP_CH_STRIDE          0x2190u

static volatile uint8_t  s_rec_active         = 0u; /* 1 while live-photo-limited recording is active */
static volatile uint8_t  s_rec_stop_phase     = 0u; /* 0=native 3s, 1=Q0x116 stop, 2=full stop, 3=soft KEY_MOVIE */
static volatile uint32_t s_rec_fd             = 0u; /* Primary recording file fd (prevents premature temp-close disarm) */
static volatile uint32_t s_rec_start_tick     = 0u; /* 1ms monotonic RTOS tick (0x08AB6394) at rec open */
static volatile uint32_t s_rec_start_sec      = 0u; /* RTC wall-clock fallback (0x08AA047A) */
static char              s_rec_stem[16];
static volatile uint32_t s_shutter_hide_ticks = 0u; /* LiveView HUD auto-hide ticks while shooting */
static volatile uint8_t  s_pick_stage         = 0u; /* 0=LiveView(请按回放键), 1=Playback(请按播放键), 2=Playing(选帧后保存) */
static volatile uint32_t s_pick_pb_tick       = 0u; /* RTOS tick when Playback mode was entered */

/* v3 live-session status HUD, exact playback/frame tracking, and crash journal. */
static S5UiHandle        s_live_hud            = S5_UI_INVALID_HANDLE;
static S5KvHandle        s_live_kv             = S5_KV_INVALID_HANDLE;
static volatile uint32_t s_live_frame_fd       = 0u;
static volatile uint8_t  s_live_frame_open     = 0u;
#define LPH_JOURNAL_MAGIC 0x4A50484Cu /* "LPHJ" */
typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint8_t  fmt;
    uint8_t  reserved[3];
    char     src[PATH_CAP];
    char     cover[PATH_CAP];
} LphLiveJournal;

/* Read-only .bss snapshot captured at t>=200ms during 3s recording for Path A 0ms HD video-frame calibration */
static volatile uint8_t  s_yuv_probe_state    = 0u; /* 0=idle, 1=captured(pending write), 2=done */
static char              s_yuv_probe_drv      = 'A';
static uint32_t          s_probe_lcd[28];           /* 0x090E44C4[0..0x6F] */
static uint32_t          s_probe_hdmi[28];          /* 0x090E456C[0..0x6F] */
static uint32_t          s_probe_evf[28];           /* 0x090E4614[0..0x6F] */
static uint32_t          s_probe_ch[4][24];         /* 0x090DB808 + ch*0x2190 + 0x1870[0..0x5F] */

/* Latest captured media paths + raw volume handles (for manual trigger & multi-clip frame-pick pairing) */
#define PENDING_VID_MAX 8u
typedef struct {
    uint32_t drv;
    uint32_t rec_sec;  /* Exact camera RTC epoch (seconds since 2000-01-01) at recording start */
    char     path[PATH_CAP];
    char     stem[16];
} PendingVid;

static char     s_last_hsp[PATH_CAP];
static char     s_last_rw2[PATH_CAP];
static char     s_last_jpg[PATH_CAP];
static char     s_last_vid[PATH_CAP];
static PendingVid        s_pending_vids[PENDING_VID_MAX];
static volatile uint32_t s_pending_cnt     = 0u;
static volatile uint32_t s_rec_start_epoch = 0u; /* Full calendar epoch captured at rec open */
static volatile uint8_t  s_job_skipped     = 0u; /* 1 when a Playback saved frame didn't match any pending clip */
static char              s_pb_cur_vid[PATH_CAP];
static char              s_pb_cur_stem[16];
static uint32_t          s_pb_cur_drv    = 0xFFFFFFFFu;
static volatile uint8_t  s_pb_cur_is_vid = 0u;
static uint32_t s_last_hsp_drv     = 0xFFFFFFFFu;
static uint32_t s_last_rw2_drv     = 0xFFFFFFFFu;
static uint32_t s_last_jpg_drv     = 0xFFFFFFFFu;
static uint32_t s_last_vid_drv     = 0xFFFFFFFFu;
static char     s_last_media[32];
static char     s_last_result[48];
static char     s_last_live_stem[16];  /* Strict 1x-per-video deduplication for auto Live Photo */
static char     s_close_tmp[PATH_CAP]; /* static scratch for ultra-thin hook_fs_close */
static char     s_close_aux[PATH_CAP];
static char     s_open_tmp[PATH_CAP];  /* static scratch for ultra-thin read-sniffer in hook_fs_open */

/* In-Camera SD Card Media Catalog for Live Photo Workshop (auto-populated on Playback/Record/Scan) */
typedef struct {
    uint32_t drv;
    uint32_t epoch; /* Video ©day or JPG EXIF DateTimeOriginal (seconds since 2000-01-01) */
    char     path[PATH_CAP];
    char     name[20];
} MediaEntry;

static MediaEntry s_vid_list[MEDIA_LIST_MAX];
static uint32_t   s_vid_cnt = 0u;
static int32_t    s_vid_sel = 0;

static MediaEntry s_jpg_list[MEDIA_LIST_MAX];
static uint32_t   s_jpg_cnt = 0u;
static int32_t    s_jpg_sel = 0;

/* Filtered cover list strictly matching the currently selected video in s_vid_list[s_vid_sel] */
static uint8_t    s_match_jpgs[MEDIA_LIST_MAX];
static uint32_t   s_match_cnt  = 0u;
static volatile uint8_t  s_scan_dirty          = 1u; /* 1 = auto-scan SD card when entering Live Workshop */
static volatile uint8_t  s_live_rendered_frame = 0u; /* Set by ff_fmt_vid_sel(), cleared after HUD draw -> 0ms ghosting! */
static volatile uint32_t s_live_page_tick      = 0u; /* Kept for worker post-job refresh check */

/* Zero-FPU IEEE-754 int32 -> f32 bits + direct DMP OpenVG 160x120 RGBA8888 blit (no Core ABI extension needed!) */
static uint32_t fmt_i32_to_f32(int32_t v) {
    if (v == 0) return 0u;
    uint32_t sign = 0u;
    uint32_t u = (uint32_t)v;
    if (v < 0) { sign = 0x80000000u; u = (uint32_t)(-v); }
    uint32_t msb = 31u;
    while (msb > 0u && ((u >> msb) & 1u) == 0u) msb--;
    uint32_t exp = (127u + msb) << 23;
    uint32_t frac = (msb <= 23u) ? ((u << (23u - msb)) & 0x7FFFFFu)
                                 : ((u >> (msb - 23u)) & 0x7FFFFFu);
    return sign | exp | frac;
}

static void fmt_draw_rgba8888(int32_t x, int32_t y_top, int32_t w, int32_t h,
                              int32_t vp_h, const uint32_t *rgba_128aligned) {
    if (!rgba_128aligned || w <= 0 || h <= 0) return;
    if ((((uintptr_t)rgba_128aligned) & 0x7Fu) != 0u || (w & 15) != 0 || (h & 7) != 0) return;
    /* OpenVG bottom-up Y flip MUST use full EGL surf_h (768 on DC-S5 960x640 viewport!), NOT vp_h (640)! */
    int32_t real_surf_h = (vp_h == 640) ? 768 : vp_h;
    typedef uint32_t (*vg_create_dmp_t)(uint32_t, int32_t, int32_t, uint32_t, const void *, uint32_t);
    typedef void     (*vg_seti_t)(uint32_t, int32_t);
    typedef void     (*vg_void_t)(void);
    typedef void     (*vg_trans_t)(uint32_t, uint32_t);
    typedef void     (*vg_subimg_t)(uint32_t, int32_t, int32_t, int32_t, int32_t);
    typedef void     (*vg_dest_t)(uint32_t);
    uint32_t bytes = (uint32_t)w * (uint32_t)h * 4u;
    if (s_api) s_api->dcache_clean((uint32_t)(uintptr_t)rgba_128aligned, bytes);
    uint32_t img = ((vg_create_dmp_t)(uintptr_t)0x065DA993u)(
        0xC2u, w, h, bytes, rgba_128aligned, 0x0004u);
    if (img == 0u) return;
    ((vg_seti_t)(uintptr_t)0x065D93D7u)(0x1100u, 0x1401); /* VG_MATRIX_MODE = VG_MATRIX_IMAGE_U2S */
    ((vg_void_t)(uintptr_t)0x065D92F3u)();
    ((vg_trans_t)(uintptr_t)0x065D934Fu)(fmt_i32_to_f32(x), fmt_i32_to_f32(real_surf_h - y_top - h));
    ((vg_subimg_t)(uintptr_t)0x065DA76Fu)(img, 0, 0, w, h);
    ((vg_void_t)(uintptr_t)0x065D92CBu)();
    ((vg_dest_t)(uintptr_t)0x065D9EA1u)(img);
    ((vg_seti_t)(uintptr_t)0x065D93D7u)(0x1100u, 0x1400); /* restore VG_MATRIX_PATH_U2S */
}

/* Last observed DCF folder & file number anchor for fast SD neighbor scan */
static char       s_scan_drv    = 'A';
static char       s_scan_folder[16]; /* e.g. "103_PANA" */
static char       s_scan_prefix = 'P';
static uint32_t   s_scan_fnum   = 103u;
static uint32_t   s_scan_num    = 0u;
static uint8_t    s_scan_has_anchor = 0u;

/* Telemetry counters */
static volatile uint32_t s_hsp_ok  = 0u, s_hsp_err  = 0u;
static volatile uint32_t s_rw2_ok  = 0u, s_rw2_err  = 0u;
static volatile uint32_t s_live_ok = 0u, s_live_err = 0u;
static volatile uint32_t s_live_seq = 1u;

/* User-configurable UI settings (auto-persisted via Luminol KV) */
static int32_t s_hsp_auto      = 0;
static int32_t s_hsp_ext_heic  = 0; /* 0 = .HIF (FAT32+exFAT), 1 = .HEIC (exFAT, fallback .HIF) */
static int32_t s_rw2_auto      = 0;
static int32_t s_rw2_use_jpg   = 1; /* 1 = reuse companion JPG for PREVIEW_FULL */
static int32_t s_live_auto     = 0;
static int32_t s_live_platform = LIVE_PLAT_BOTH;
static int32_t s_live_cover    = LIVE_COVER_DEFAULT;
static int32_t s_auto_cover    = 1; /* auto extract first frame with native Playback Save Frame */
static int32_t s_live_defer   = 0; /* 0 = compose right after shot, 1 = defer to batch menu action */
static int32_t s_apple_heic    = 1; /* Apple still format: 1=HEIC(默认) 0=JPG */
static int32_t s_android_heic  = 0; /* Android still format: 1=HEIC 0=JPG(默认) */
static int32_t s_paused        = 0;
static volatile uint8_t s_auto_cover_armed = 0u;
static char     s_auto_cover_stem[16];
static volatile uint32_t s_still_event = 0u;
static volatile uint8_t s_live_pre_rec_req = 0u;
static volatile uint8_t s_live_pre_inject_rec = 0u;
static volatile uint32_t s_live_rec_bypass_until = 0u;
static volatile uint8_t s_live_pre_still_wait = 0u;
static volatile uint8_t s_live_pre_jpg_ready = 0u;
static volatile uint8_t s_live_pre_rw2_ready = 0u;
static volatile uint8_t s_live_pre_cover_ready = 0u;
static volatile uint8_t s_live_hud_shutter_req = 0u;
static S5KeyHandle s_act_live = S5_KEY_INVALID_HANDLE;
static S5KeyHandle s_act_rec = S5_KEY_INVALID_HANDLE;
static char s_live_pre_jpg_path[PATH_CAP];
static char s_live_pre_rw2_path[PATH_CAP];
static char s_live_pre_cover_path[PATH_CAP];

/* Hook handles */
static S5HookId          s_id_pwr       = S5_HOOK_INVALID_ID;
static S5HookId          s_id_phys_alt  = S5_HOOK_INVALID_ID;
static S5HookId          s_id_rec_limit = S5_HOOK_INVALID_ID;
static S5HookId          s_id_open1     = S5_HOOK_INVALID_ID;
static S5HookId          s_id_open2     = S5_HOOK_INVALID_ID;
static S5HookId          s_id_close     = S5_HOOK_INVALID_ID;
static pwr_off_fn_t      s_next_pwr     = 0;
static hook_phys_alt_t   s_next_phys_alt = 0;
static hook_rec_limit_t  s_next_rec_limit = 0;
static hook_fs_open_t    s_next_open1   = 0;
static hook_fs_open_t    s_next_open2   = 0;
static hook_fs_close_t   s_next_close   = 0;

static uint32_t fmt_tick_ms(void) {
    return *(const volatile uint32_t *)(uintptr_t)ADDR_RTOS_TICK_MS;
}

static uint32_t fmt_ymd_hms_to_sec(uint32_t yr, uint32_t mon, uint32_t day,
                                   uint32_t hr, uint32_t min, uint32_t sec) {
    if (yr < 2000u || yr > 2099u || mon < 1u || mon > 12u || day < 1u || day > 31u ||
        hr > 23u || min > 59u || sec > 59u)
        return 0u;
    static const uint16_t mdays[12] = { 0u, 31u, 59u, 90u, 120u, 151u, 181u, 212u, 243u, 273u, 304u, 334u };
    uint32_t y = yr - 2000u;
    uint32_t leaps = (y + 3u) / 4u; /* 2000..2099: every 4th year is leap */
    uint32_t days = y * 365u + leaps + (uint32_t)mdays[mon - 1u] + (day - 1u);
    if (mon > 2u && (y & 3u) == 0u) days += 1u;
    return ((days * 24u + hr) * 60u + min) * 60u + sec;
}

static uint32_t fmt_rtc_now_epoch(void) {
    const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)ADDR_LIVE_CLOCK;
    uint8_t a[7], b[7];
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        for (uint32_t i = 0u; i < 7u; ++i) a[i] = p[i];
        __asm__ volatile("dmb" ::: "memory");
        for (uint32_t i = 0u; i < 7u; ++i) b[i] = p[i];
        int same = 1;
        for (uint32_t i = 0u; i < 7u; ++i) {
            if (a[i] != b[i]) { same = 0; break; }
        }
        if (same) break;
    }
    uint32_t yr = (uint32_t)a[0] | ((uint32_t)a[1] << 8);
    return fmt_ymd_hms_to_sec(yr, a[2], a[3], a[4], a[5], a[6]);
}

static int parse_2d(const uint8_t *p, uint32_t *out) {
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return 0;
    *out = (uint32_t)(p[0] - '0') * 10u + (uint32_t)(p[1] - '0');
    return 1;
}

/* Extract EXIF DateTimeOriginal ("20YY:MM:DD HH:MM:SS") from saved video-frame .JPG!
 * On DC-S5, Playback "Save Frame" writes the EXACT source video's recording timestamp into EXIF. */
static int fmt_jpg_extract_exif_epoch(const FmtIo *io, const char *jpg_path, uint32_t *out_epoch) {
    void *h = io->open_r(jpg_path);
    if (!h) return 0;
    uint32_t got = io->read(h, s_exif_buf, 8192u);
    io->close(h);
    if (got < 32u) return 0;
    for (uint32_t i = 0u; i + 19u <= got; ++i) {
        const uint8_t *p = s_exif_buf + i;
        if (p[0] == '2' && p[1] == '0' && p[4] == ':' && p[7] == ':' &&
            p[10] == ' ' && p[13] == ':' && p[16] == ':') {
            uint32_t yy, mo, dd, hh, mm, ss;
            if (parse_2d(p + 2, &yy) && parse_2d(p + 5, &mo) && parse_2d(p + 8, &dd) &&
                parse_2d(p + 11, &hh) && parse_2d(p + 14, &mm) && parse_2d(p + 17, &ss)) {
                uint32_t ep = fmt_ymd_hms_to_sec(2000u + yy, mo, dd, hh, mm, ss);
                if (ep > 0u) {
                    *out_epoch = ep;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Extract recording timestamp ("20YY-MM-DDTHH:MM:SS") from .MOV/.MP4 moov/udta via O(1) top-level box skip! */
static int fmt_vid_extract_epoch(const FmtIo *io, const char *vid_path, uint32_t *out_epoch) {
    void *h = io->open_r(vid_path);
    if (!h) return 0;
    uint64_t pos = 0u;
    int found = 0;
    for (uint32_t bi = 0u; bi < 16u && !found && !s_stopping; ++bi) {
        if (pos > 0xFFFFFFFFull) break;
        uint8_t hdr[16];
        if (!io->seek(h, (uint32_t)pos)) break;
        uint32_t r = io->read(h, hdr, 16u);
        if (r < 8u) break;
        uint32_t sz32 = rd_be32(hdr);
        uint32_t tag  = rd_be32(hdr + 4u);
        uint64_t bsz  = sz32;
        if (sz32 == 1u && r >= 16u) {
            bsz = ((uint64_t)rd_be32(hdr + 8u) << 32) | (uint64_t)rd_be32(hdr + 12u);
        }
        if (tag == 0x6D6F6F76u || tag == 0x75647461u || tag == 0x6D657461u) { /* moov / udta / meta */
            uint32_t to_read = (bsz > 0u && bsz < BIG_COPY_CHUNK) ? (uint32_t)bsz : BIG_COPY_CHUNK;
            if (io->seek(h, (uint32_t)pos)) {
                uint32_t got = io->read(h, s_big_buf, to_read);
                for (uint32_t i = 0u; i + 19u <= got; ++i) {
                    const uint8_t *p = s_big_buf + i;
                    if (p[0] == '2' && p[1] == '0' && p[4] == '-' && p[7] == '-' &&
                        (p[10] == 'T' || p[10] == ' ') && p[13] == ':' && p[16] == ':') {
                        uint32_t yy, mo, dd, hh, mm, ss;
                        if (parse_2d(p + 2, &yy) && parse_2d(p + 5, &mo) && parse_2d(p + 8, &dd) &&
                            parse_2d(p + 11, &hh) && parse_2d(p + 14, &mm) && parse_2d(p + 17, &ss)) {
                            uint32_t ep = fmt_ymd_hms_to_sec(2000u + yy, mo, dd, hh, mm, ss);
                            if (ep > 0u) {
                                *out_epoch = ep;
                                found = 1;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (bsz < 8u) break;
        pos += bsz;
    }
    io->close(h);
    return found;
}

static void rebuild_matched_covers(void) {
    s_match_cnt = 0u;
    if (s_vid_cnt == 0u || s_jpg_cnt == 0u) { s_jpg_sel = 0; return; }
    uint32_t vidx = (s_vid_sel >= 0 && (uint32_t)s_vid_sel < s_vid_cnt) ? (uint32_t)s_vid_sel : 0u;
    uint32_t vep  = s_vid_list[vidx].epoch;
    if (vep == 0u) { s_jpg_sel = 0; return; }
    for (uint32_t i = 0u; i < s_jpg_cnt && s_match_cnt < MEDIA_LIST_MAX; ++i) {
        uint32_t jep = s_jpg_list[i].epoch;
        if (jep == 0u) continue;
        uint32_t diff = (vep >= jep) ? (vep - jep) : (jep - vep);
        if (diff <= 4u)
            s_match_jpgs[s_match_cnt++] = (uint8_t)i;
    }
    if (s_match_cnt == 0u || s_jpg_sel < 0 || (uint32_t)s_jpg_sel >= s_match_cnt)
        s_jpg_sel = 0;
}

static uint32_t fmt_rtc_total_sec(void) {
    const volatile uint8_t *rtc = (const volatile uint8_t *)(uintptr_t)ADDR_LIVE_CLOCK;
    return ((uint32_t)rtc[4] * 3600u) + ((uint32_t)rtc[5] * 60u) + (uint32_t)rtc[6];
}

static uint32_t fmt_elapsed_ms_since(uint32_t start_tick, uint32_t start_sec) {
    uint32_t t = fmt_tick_ms();
    if (t != 0u || start_tick != 0u)
        return t - start_tick;
    uint32_t now_s = fmt_rtc_total_sec();
    uint32_t ds = (now_s >= start_sec) ? (now_s - start_sec) : (now_s + 86400u - start_sec);
    return ds * 1000u;
}

/* Stable per-source output id: re-selecting a cover overwrites the same Apple/Android pair. */
static uint32_t live_source_seq(const char *src) {
    uint32_t h = 2166136261u;
    if (!src) return 1u;
    for (; *src; ++src) {
        h ^= (uint8_t)*src;
        h *= 16777619u;
    }
    h &= 0x0FFFFFFFu;
    return h ? h : 1u;
}

static void live_journal_save(const char *src, const char *cover) {
    if (s_live_kv == S5_KV_INVALID_HANDLE || !s_api || !s_api->kv_set_blob ||
        !src || !cover || !src[0] || !cover[0]) return;
    LphLiveJournal j;
    ff_memset(&j, 0, sizeof(j));
    j.magic = LPH_JOURNAL_MAGIC;
    j.seq   = live_source_seq(src);
    j.fmt   = (uint8_t)(s_live_platform & 0xFF);
    ff_strcpy(j.src, src, sizeof(j.src));
    ff_strcpy(j.cover, cover, sizeof(j.cover));
    if (s_api->kv_set_blob(s_live_kv, "job", &j, (uint32_t)sizeof(j)) == 0 &&
        s_api->kv_flush)
        (void)s_api->kv_flush();
}

static void live_journal_clear(void) {
    if (s_live_kv == S5_KV_INVALID_HANDLE || !s_api || !s_api->kv_del) return;
    if (s_api->kv_del(s_live_kv, "job") == 0 && s_api->kv_flush)
        (void)s_api->kv_flush();
}

/* Direct-to-LIVE writes can leave a partially written final file after power loss.
 * seq + platform deterministically define every candidate output name -> unlink them
 * when the journal is dropped without a successful conversion (e.g. src missing). */
static void live_cleanup_expected(uint32_t seq, uint32_t fmt, char drv)
{
    if (!s_api || !s_api->file_unlink) return;
    char stem[24], path[PATH_CAP];
    uint32_t sp;
    if (fmt != LIVE_PLAT_ANDROID) {                     /* Apple (or Both) */
        sp = 0u;
        ff_strcat(stem, &sp, sizeof(stem), "L");
        ff_strcat_u32_pad(stem, &sp, sizeof(stem), seq % 10000000u, 7u);
        path_build_out(drv, "LIVE", stem, ".JPG",  path, sizeof(path)); (void)s_api->file_unlink(path);
        path_build_out(drv, "LIVE", stem, ".HEIC", path, sizeof(path)); (void)s_api->file_unlink(path);
        path_build_out(drv, "LIVE", stem, ".MOV",  path, sizeof(path)); (void)s_api->file_unlink(path);
    }
    if (fmt != LIVE_PLAT_APPLE) {                       /* Android (or Both) */
        sp = 0u;
        ff_strcat(stem, &sp, sizeof(stem), "MVIMG_");
        ff_strcat_u32_pad(stem, &sp, sizeof(stem), seq % 10000u, 4u);
        ff_strcat(stem, &sp, sizeof(stem), ".MP");
        path_build_out(drv, "LIVE", stem, ".JPG",  path, sizeof(path)); (void)s_api->file_unlink(path);
        path_build_out(drv, "LIVE", stem, ".HEIC", path, sizeof(path)); (void)s_api->file_unlink(path);
        sp = 0u;
        ff_strcat(stem, &sp, sizeof(stem), "MV_");
        ff_strcat_u32_pad(stem, &sp, sizeof(stem), seq % 1000u, 3u);
        ff_strcat(stem, &sp, sizeof(stem), "MP");
        path_build_out(drv, "LIVE", stem, ".JPG",  path, sizeof(path)); (void)s_api->file_unlink(path);
        path_build_out(drv, "LIVE", stem, ".HEIC", path, sizeof(path)); (void)s_api->file_unlink(path);
    }
}

static uint32_t queue_count(void) {
    return (s_q_tail - s_q_head) & (JOB_QUEUE_CAP - 1u);
}

static void fmt_refresh_drv_handles(void) {
    uint32_t da = 0xFFFFFFFFu, db = 0xFFFFFFFFu;
    const char *rel = 0;
    uint16_t flg = 0u;
    fw_fs_parse_t fn_parse = (fw_fs_parse_t)(uintptr_t)FN_FS_PARSE_PATH;
    if (fn_parse("A:\\", &da, &rel, &flg) == 0u) s_drv_a = da;
    if (fn_parse("B:\\", &db, &rel, &flg) == 0u) s_drv_b = db;
}

static void fmt_ensure_worker(void);

/* Ultra-light queue push: NEVER calls cre_tsk (safe on high-priority camera FS/video threads!) */
static int queue_push(uint8_t type, uint8_t is_manual, uint32_t drv, const char *src, const char *aux) {
    uint32_t next = (s_q_tail + 1u) & (JOB_QUEUE_CAP - 1u);
    if (next == s_q_head) return 0; /* full */
    FmtJob *j = &s_jobs[s_q_tail];
    j->type      = type;
    j->is_manual = is_manual;
    j->drv       = drv;
    ff_strcpy(j->src, src, PATH_CAP);
    ff_strcpy(j->aux, aux ? aux : "", PATH_CAP);
    __asm__ volatile("dmb" ::: "memory");
    s_q_tail = next;
    s_hud_done_active = 0u;
    /* Wake viewfinder progress HUD + post pure-RAM OSD dirty flag (immediate LiveView update!) */
    if (s_api) {
        if (s_hud_id >= 0) (void)s_api->ui_set_hud_visible(s_hud_id, 1);
        s_api->fw_commit_ui();
    }
    if (s_worker_tid > 0)
        (void)((rtos_wup_tsk_t)(uintptr_t)FN_WUP_TSK)(s_worker_tid);
    return 1;
}

/* Classify DCIM media files (ignores our own HEIC/S5M2/LIVE output directories!)
 * Note: Panasonic DC-S5 records movies to temporary .mdt/.mvd/.udt in DCIM and renames to .MOV/.MP4 on stop! */
static uint8_t classify_dcim_rel(const char *rel) {
    if (!rel) return 0u;
    const char *p = rel;
    if (*p == '\\' || *p == '/') p++;
    if (ff_toupper(p[0]) != 'D' || ff_toupper(p[1]) != 'C' ||
        ff_toupper(p[2]) != 'I' || ff_toupper(p[3]) != 'M' ||
        (p[4] != '\\' && p[4] != '/'))
        return 0u;

    uint32_t len = ff_strlen(rel);
    if (len < 5u) return 0u;
    const char *ext = rel + len - 4u;
    if (ext[0] != '.') return 0u;
    if (ff_streq_ci(ext, ".HSP")) return 1u;
    if (ff_streq_ci(ext, ".RW2")) return 2u;
    if (ff_streq_ci(ext, ".JPG")) return 3u;
    if (ff_streq_ci(ext, ".MP4") || ff_streq_ci(ext, ".MOV") ||
        ff_streq_ci(ext, ".MDT") || ff_streq_ci(ext, ".MVD") ||
        ff_streq_ci(ext, ".UDT")) return 4u;
    return 0u;
}

static char drv_handle_to_letter(uint32_t drv) {
    if (s_drv_b != 0xFFFFFFFFu && drv == s_drv_b) return 'B';
    if (s_drv_a != 0xFFFFFFFFu && drv == s_drv_a) return 'A';
    return (drv == 1u) ? 'B' : 'A';
}

static void build_full_drv_path(uint32_t drv, const char *rel, char *out, uint32_t cap) {
    uint32_t pos = 0u;
    char dch = drv_handle_to_letter(drv);
    if (pos + 2u < cap) { out[pos++] = dch; out[pos++] = ':'; }
    if (rel && rel[0] != '\\' && rel[0] != '/' && pos + 1u < cap)
        out[pos++] = '\\';
    ff_strcat(out, &pos, cap, rel);
}

static void path_basename(const char *path, char *out, uint32_t cap) {
    uint32_t len = ff_strlen(path);
    uint32_t i = len;
    while (i > 0u && path[i - 1u] != '\\' && path[i - 1u] != '/') i--;
    ff_strcpy(out, path + i, cap);
}

/* Parse DCF folder + prefix + 4-digit sequence number from A:\DCIM\103_PANA\P1037579.MOV */
static void catalog_update_dcf_anchor(const char *full_path) {
    if (!full_path || full_path[1] != ':') return;
    /* Find \DCIM\ */
    const char *p = full_path + 2;
    if (*p == '\\' || *p == '/') p++;
    if (ff_toupper(p[0]) != 'D' || ff_toupper(p[1]) != 'C' ||
        ff_toupper(p[2]) != 'I' || ff_toupper(p[3]) != 'M' ||
        (p[4] != '\\' && p[4] != '/'))
        return;
    p += 5;
    const char *slash = p;
    while (*slash && *slash != '\\' && *slash != '/') slash++;
    if (*slash == '\0') return;
    uint32_t flen = (uint32_t)(slash - p);
    if (flen < 3u || flen >= sizeof(s_scan_folder)) return;
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9')
        return;
    const char *fn = slash + 1;
    uint32_t fnlen = ff_strlen(fn);
    if (fnlen < 12u || fn[8] != '.') return;
    /* Extract last 4 digits of 8-char stem (e.g. P1037579 -> 7579) */
    uint32_t num = 0u;
    for (uint32_t k = 4u; k < 8u; ++k) {
        if (fn[k] < '0' || fn[k] > '9') return;
        num = num * 10u + (uint32_t)(fn[k] - '0');
    }
    s_scan_drv = full_path[0];
    ff_memcpy(s_scan_folder, p, flen);
    s_scan_folder[flen] = '\0';
    s_scan_fnum = (uint32_t)(p[0] - '0') * 100u + (uint32_t)(p[1] - '0') * 10u + (uint32_t)(p[2] - '0');
    s_scan_prefix = (fn[0] == '_') ? '_' : 'P';
    s_scan_num = num;
    s_scan_has_anchor = 1u;
}

/* Insert/promote media file at head of catalog list (deduplicated, newest-first, zero stack bloat!) */
static void catalog_add_entry(MediaEntry *list, uint32_t *cnt, int32_t *sel, uint32_t drv, const char *full_path) {
    if (!full_path || !full_path[0]) return;
    /* Ignore temp Panasonic movie extensions (.mdt/.mvd/.udt) in selectable catalog */
    uint32_t len = ff_strlen(full_path);
    if (len >= 4u && (ff_streq_ci(full_path + len - 4u, ".MDT") ||
                      ff_streq_ci(full_path + len - 4u, ".MVD") ||
                      ff_streq_ci(full_path + len - 4u, ".UDT")))
        return;

    catalog_update_dcf_anchor(full_path);

    uint32_t n = *cnt;
    int found = -1;
    for (uint32_t i = 0u; i < n; ++i) {
        if (ff_streq_ci(list[i].path, full_path)) { found = (int)i; break; }
    }
    if (found == 0) {
        list[0].drv = drv;
        return;
    }
    uint32_t prev_ep = (found >= 0) ? list[found].epoch : 0u;
    uint32_t shift_end = (found > 0) ? (uint32_t)found : ((n < MEDIA_LIST_MAX) ? n : (MEDIA_LIST_MAX - 1u));
    for (uint32_t i = shift_end; i > 0u; --i)
        list[i] = list[i - 1u];
    list[0].drv   = drv;
    list[0].epoch = prev_ep;
    ff_strcpy(list[0].path, full_path, PATH_CAP);
    path_basename(full_path, list[0].name, sizeof(list[0].name));
    if (found < 0 && n < MEDIA_LIST_MAX) *cnt = n + 1u;
    if (*sel < 0 || (uint32_t)(*sel) >= *cnt) *sel = 0;
}

static int pending_find_stem(const char *stem) {
    if (!stem || !stem[0]) return -1;
    uint32_t n = s_pending_cnt;
    if (n > PENDING_VID_MAX) n = PENDING_VID_MAX;
    for (uint32_t i = 0u; i < n; ++i) {
        if (ff_streq_ci(s_pending_vids[i].stem, stem))
            return (int)i;
    }
    return -1;
}

static void pending_add(uint32_t drv, const char *path, uint32_t rec_sec) {
    if (!path || !path[0]) return;
    char stem[16];
    path_extract_stem(path, stem, sizeof(stem));
    if (!stem[0]) return;
    int idx = pending_find_stem(stem);
    if (idx >= 0) {
        s_pending_vids[idx].drv     = drv;
        s_pending_vids[idx].rec_sec = rec_sec;
        ff_strcpy(s_pending_vids[idx].path, path, PATH_CAP);
        return;
    }
    uint32_t n = s_pending_cnt;
    if (n >= PENDING_VID_MAX) {
        for (uint32_t i = 0u; i + 1u < PENDING_VID_MAX; ++i)
            s_pending_vids[i] = s_pending_vids[i + 1u];
        n = PENDING_VID_MAX - 1u;
    }
    s_pending_vids[n].drv     = drv;
    s_pending_vids[n].rec_sec = rec_sec;
    ff_strcpy(s_pending_vids[n].path, path, PATH_CAP);
    ff_strcpy(s_pending_vids[n].stem, stem, sizeof(s_pending_vids[n].stem));
    __asm__ volatile("dmb" ::: "memory");
    s_pending_cnt = n + 1u;
}

/* Match a Playback-saved frame's EXIF timestamp strictly against s_pending_vids[] (<= 4s tolerance).
 * Guarantees a frame saved from Video A can NEVER be paired onto Video B, and old videos are ignored! */
static int pending_match_by_epoch(uint32_t jpg_epoch) {
    if (jpg_epoch == 0u) return -1;
    uint32_t n = s_pending_cnt;
    if (n > PENDING_VID_MAX) n = PENDING_VID_MAX;
    int best_i = -1;
    uint32_t best_diff = 5u; /* Strictly <= 4 seconds */
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r = s_pending_vids[i].rec_sec;
        if (r == 0u) continue;
        uint32_t d = (r >= jpg_epoch) ? (r - jpg_epoch) : (jpg_epoch - r);
        if (d < best_diff) {
            best_diff = d;
            best_i    = (int)i;
        }
    }
    return best_i;
}

static void pending_remove_stem(const char *stem) {
    int idx = pending_find_stem(stem);
    if (idx < 0) return;
    uint32_t n = s_pending_cnt;
    if (n == 0u || (uint32_t)idx >= n) return;
    for (uint32_t i = (uint32_t)idx; i + 1u < n; ++i)
        s_pending_vids[i] = s_pending_vids[i + 1u];
    __asm__ volatile("dmb" ::: "memory");
    s_pending_cnt = n - 1u;
}

static void pending_clear_all(void) {
    s_pending_cnt   = 0u;
    s_pick_stage    = 0u;
    s_pb_cur_is_vid = 0u;
    s_pb_cur_vid[0]  = '\0';
    s_pb_cur_stem[0] = '\0';
}

/* ============================ Headless Route-1 first-frame decode ============================
 * Merge of the validated headless probe into the product plugin:
 *   supplyVideoSource (0x077F7CA6) frame 0 -> heap copy -> async 0x065C6316
 *   (video-pipe FBDC 0x8AB1, flags[6]=1, stride 0x1900) -> 0x0831 NV12
 *   -> tv->full range compaction -> jpeg_sw -> standard product job (LTMP -> LIVE, same names).
 *
 * Hard rules (see livephoto-implementation-status.md):
 *   - never write 0x08DAC0BC (shared 6-slot pool); never hook 0x06498810 / 5..6-arg validators
 *   - never call 0x072E804C (still-pipe 0x8A71 -> 2000ms HW timeout, s_ourc==1)
 *   - never run this blocking state machine on the UI thread (only on the uITRON worker task)
 */
#define VA_SUPPLY_VIDEO      0x077F7CA6u
#define VA_HW_CONV_ASYNC     0x065C6316u
#define HD_OUT_W             2880u
#define HD_OUT_H             1920u
#define HD_OUT_STRIDE        0x0B80u
#define HD_OUT_Y_TIGHT       (HD_OUT_STRIDE * HD_OUT_H)
#define HD_OUT_C_TIGHT       (HD_OUT_STRIDE * (HD_OUT_H / 2u))
#define HD_OUT_Y_PAD100      (HD_OUT_STRIDE * (HD_OUT_H + 100u))
#define HD_OUT_ALLOC_PREF    0x00890000u
#define HD_OUT_ALLOC_MIN     0x00820000u
#define HD_OUT_PACKED_BYTES  (HD_OUT_W * HD_OUT_H * 3u / 2u)
#define HD_IN_BYTES          (0x1900u * 960u)
#define HD_NTRIAL            6u
#define HD_JPG_ALLOC         0x00300000u
#define HD_JPG_QUALITY       96u
#define HD_OUT_ALLOC_10      0x00AC0000u   /* 0x0A31 needs 0xAB9F00 (4-plane 8+2 split) */
#define HD_10_C_MSB          0x5ABE00u
#define HD_10_Y_LSB_OFF      0x881D00u     /* Y_MSB + C_MSB */
#define HD_10_C_LSB_OFF      0x9FC900u     /* + Y_LSB */

typedef struct { uint16_t in_fmt, d8, sw, sh, cw, ch, e4, ofmt; uint32_t stride_override; } HdTrial;
static const HdTrial k_hd_trials[HD_NTRIAL] = {
    /* trial0: 10-bit 8+2 split-plane 0x0A31 -> highest quality (hw-verified
     *   Y 52.2 dB, U/V 54.8 dB vs the source 10-bit frame, ~+5.5 dB over 0x0831).
     *   Planes: Y_MSB | C_MSB | Y_LSB | C_LSB (strides out_info[11..14]),
     *   chroma is NV12-interleaved (U,V) with ^0x80 bias, 2-bit LSB packed
     *   4 samples/byte in the same interleaved order; 10-bit is limited range.
     * Fallbacks: the known-good 8-bit NV12 0x0831 trials. */
    { 0x8AB1u, 0xFFu, 2880u, 1920u, 2880u, 1920u, 0u, 0x0A31u, 0u      },
    { 0x8AB1u, 0xFFu, 2880u, 1920u, 2880u, 1920u, 0u, 0x0831u, 0u      },
    { 0x8AB1u, 0x09u, 2880u, 1920u, 2880u, 1920u, 1u, 0x0831u, 0u      },
    { 0x88B1u, 0xFFu, 2880u, 1920u, 2880u, 1920u, 0u, 0x0831u, 0u      },
    { 0x8AB1u, 0xFFu, 2880u, 2160u, 2880u, 1920u, 0u, 0x0831u, 0u      },
    { 0x8AB1u, 0xFFu, 2880u, 1920u, 2880u, 1920u, 0u, 0x0831u, 0x1680u },
};

static S5HookId s_id_svg = S5_HOOK_INVALID_ID;
static uint32_t (*s_next_svg)(uint32_t, uint32_t, uint32_t, uint32_t);
static uint8_t *s_hd_in, *s_hd_out, *s_hd_jpg;
static uint32_t s_hd_out_size, s_hd_out_y_off;
static uint8_t  s_hd_req[472]     __attribute__((aligned(8)));
static uint32_t s_hd_out_info[96] __attribute__((aligned(8)));
static uint32_t s_hd_cb[2]        __attribute__((aligned(8)));
static uint8_t  s_hd_lut_y[256], s_hd_lut_c[256];
static volatile uint32_t s_hd_arm, s_hd_taken, s_hd_pending;
static volatile uint32_t s_tm[16];   /* phase timestamps (fmt_tick_ms) for speed measurements */
static volatile uint32_t s_bd[8];      /* batch-live debug */
static void resolve_video_path(const FmtIo *io, char *path, uint32_t cap);
static volatile uint32_t s_hd_hits, s_hd_src_pa, s_hd_src_stride, s_hd_in_ok, s_hd_in_nz;
static volatile uint32_t s_hd_cb_done, s_hd_cb_msg0, s_hd_cb_msg1, s_hd_cb_count;
static volatile uint32_t s_hd_trial_idx, s_hd_win_idx = 0xFFFFFFFFu;
static volatile uint32_t s_hd_out_info0, s_hd_out_info1, s_hd_out_stride;
static volatile uint32_t s_hd_try_rc[HD_NTRIAL], s_hd_try_msg1[HD_NTRIAL];
static volatile uint32_t s_hd_jpg_size, s_hd_wr_rc, s_hd_nz_y;
static volatile uint32_t s_hd_win_info[16];
static volatile uint32_t s_hd_dump_rc = 0xEEEEEEEEu;
static uint32_t s_hd_out_h;   /* official DRAM allocator handle (0 = heap_alloc path) */
static volatile uint32_t s_hd_hs[16];   /* heap stats snapshot (diagnostic) */
static volatile uint32_t s_hd_hs2[16];
static volatile uint32_t s_wd_max, s_wd_tid, s_wd_cre, s_wd_aff, s_wd_sta;
static volatile uint32_t s_wd_n, s_wd_gate;
static volatile uint32_t s_wd_reuse;
static char s_hd_vid[PATH_CAP];

static void hd_dcache_inv(uint32_t a, uint32_t n)
{
    uint32_t v = a & ~31u;
    uint32_t end = a + n;
    for (; v < end; v += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" :: "r"(v) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
}

static void hd_dcache_clean(uint32_t a, uint32_t n)
{
    uint32_t v = a & ~31u;
    uint32_t end = a + n;
    for (; v < end; v += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(v) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
}

static void hd_zbytes(uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0u; i < n; ++i) p[i] = 0u;
}

static inline void hd_put32(uint8_t *p, uint32_t off, uint32_t v)
{
    *(uint32_t *)(p + off) = v;
}

static inline void hd_put16(uint8_t *p, uint32_t off, uint16_t v)
{
    *(uint16_t *)(p + off) = v;
}

static void hd_conv_cb(void *ctx, const uint32_t *msg)
{
    (void)ctx;
    if (msg) { s_hd_cb_msg0 = msg[0]; s_hd_cb_msg1 = msg[1]; }
    else { s_hd_cb_msg0 = 0xDEADBEEFu; s_hd_cb_msg1 = 0xDEADBEEFu; }
    s_hd_cb_count++;
    __asm__ volatile("dmb sy" ::: "memory");
    s_hd_cb_done = 1u;
}

static uint32_t hook_svg(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3)
{
    if (s_hd_arm && !s_hd_taken && s_live_auto && !s_paused) {
        s_hd_hits++;
        if (r1 >= 0x06000000u && r1 < 0x40000000u) {
            uint32_t ep = *(volatile uint32_t *)(uintptr_t)(r1 + 4u);
            if (ep >= 0x06000000u && ep < 0x40000000u) {
                uint32_t pa = *(volatile uint32_t *)(uintptr_t)ep;
                uint32_t st = *(volatile uint32_t *)(uintptr_t)(ep + 4u);
                s_hd_src_pa = pa;
                s_hd_src_stride = st;
                s_hd_taken = 1u;
                if (pa >= 0x06000000u && pa < 0x40000000u) {
                    if (!s_hd_in && s_api && s_api->heap_alloc)
                        s_hd_in = (uint8_t *)s_api->heap_alloc(HD_IN_BYTES, 128u);
                    if (s_hd_in) {
                        hd_dcache_inv(pa, HD_IN_BYTES);
                        uint32_t *dst = (uint32_t *)(uintptr_t)s_hd_in;
                        const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)pa;
                        uint32_t nw = HD_IN_BYTES / 4u, nz = 0u;
                        for (uint32_t i = 0u; i < nw; ++i) {
                            uint32_t v = src[i];
                            dst[i] = v;
                            if (v) nz++;
                        }
                        hd_dcache_clean((uint32_t)(uintptr_t)s_hd_in, HD_IN_BYTES);
                        s_hd_in_nz = nz;
                        s_hd_in_ok = 1u;
                    }
                }
            }
        }
    }
    return s_next_svg ? s_next_svg(r0, r1, r2, r3) : 0u;
}

static void hd_build_req(const HdTrial *t)
{
    uint32_t in_pa = s_hd_in_ok ? (uint32_t)(uintptr_t)s_hd_in : s_hd_src_pa;
    uint32_t stride = t->stride_override ? t->stride_override
                    : (s_hd_src_stride ? s_hd_src_stride : 0x1900u);

    hd_zbytes(s_hd_req, (uint32_t)sizeof(s_hd_req));
    hd_zbytes((uint8_t *)s_hd_out_info, (uint32_t)sizeof(s_hd_out_info));

    hd_put32(s_hd_req, 0x00u, 0u);
    hd_put16(s_hd_req, 0x20u, t->in_fmt);
    hd_put32(s_hd_req, 0x24u, in_pa);
    hd_put32(s_hd_req, 0x34u, t->sw);
    hd_put32(s_hd_req, 0x38u, t->sh);
    hd_put32(s_hd_req, 0x3Cu, t->cw);
    hd_put32(s_hd_req, 0x40u, t->ch);
    hd_put32(s_hd_req, 0x44u, stride);
    hd_put32(s_hd_req, 0x54u, 0u);
    hd_put32(s_hd_req, 0x58u, 0u);
    hd_put32(s_hd_req, 0x5Cu, 3u);
    hd_put16(s_hd_req, 0x60u, t->ofmt ? t->ofmt : 0x0831u);
    hd_put32(s_hd_req, 0x64u, (uint32_t)(uintptr_t)s_hd_out);
    if (t->ofmt == 0x0A31u) {
        hd_put32(s_hd_req, 0x68u, (uint32_t)(uintptr_t)s_hd_out + HD_10_C_MSB);
        hd_put32(s_hd_req, 0x6Cu, (uint32_t)(uintptr_t)s_hd_out + HD_10_Y_LSB_OFF);
        hd_put32(s_hd_req, 0x70u, (uint32_t)(uintptr_t)s_hd_out + HD_10_C_LSB_OFF);
    } else {
        hd_put32(s_hd_req, 0x68u, (uint32_t)(uintptr_t)s_hd_out + s_hd_out_y_off);
    }
    hd_put32(s_hd_req, 0x74u, HD_OUT_W);
    hd_put32(s_hd_req, 0x78u, HD_OUT_H);
    hd_put32(s_hd_req, 0x7Cu, HD_OUT_W);
    hd_put32(s_hd_req, 0x80u, HD_OUT_H);
    s_hd_req[0x84u] = 0u;
    hd_put16(s_hd_req, 0x88u, 0u);
    hd_put16(s_hd_req, 0xB0u, 0u);
    s_hd_req[0xD8u] = (uint8_t)t->d8;
    hd_put32(s_hd_req, 0xDCu, 0u);
    hd_put32(s_hd_req, 0xE0u, 0u);
    s_hd_req[0xE4u] = (uint8_t)t->e4;
    hd_put16(s_hd_req, 0xE6u, t->e4);
    hd_put16(s_hd_req, 0xE8u, t->e4);
    hd_put32(s_hd_req, 0x1BCu, 2u); hd_put32(s_hd_req, 0x1C0u, 0u);
    hd_put32(s_hd_req, 0x1C4u, 2u); hd_put32(s_hd_req, 0x1C8u, 0u);
    hd_put32(s_hd_req, 0x1CCu, 2u); hd_put32(s_hd_req, 0x1D0u, 0u);
    hd_put32(s_hd_req, 0x1D4u, 16u);
    s_hd_cb[0] = 0u;
    s_hd_cb[1] = ((uint32_t)(uintptr_t)hd_conv_cb) | 1u;
}

static void hd_build_luts(void)
{
    for (uint32_t i = 0u; i < 256u; ++i) {
        int32_t v = (int32_t)i;
        int32_t yy = (v - 16) * 255 / 219;
        int32_t cc = (v - 128) * 255 / 224 + 128;
        if (yy < 0) yy = 0;
        if (yy > 255) yy = 255;
        if (cc < 0) cc = 0;
        if (cc > 255) cc = 255;
        s_hd_lut_y[i] = (uint8_t)yy;
        s_hd_lut_c[i] = (uint8_t)cc;
    }
}

static void hd_save_prep(void)
{
    hd_dcache_inv((uint32_t)(uintptr_t)s_hd_out, s_hd_out_size);

    uint32_t nz_y = 0u;
    const uint8_t *y_src = s_hd_out;
    const uint8_t *c_src = s_hd_out + s_hd_out_y_off;
    for (uint32_t i = 0u; i < HD_OUT_Y_TIGHT; ++i)
        if (y_src[i]) nz_y++;
    s_hd_nz_y = nz_y;

    hd_build_luts();
    uint8_t *dst = s_hd_out;
    for (uint32_t row = 0u; row < HD_OUT_H; ++row) {
        const uint8_t *src_row = y_src + row * HD_OUT_STRIDE;
        uint8_t *dst_row = dst + row * HD_OUT_W;
        for (uint32_t x = 0u; x < HD_OUT_W; ++x) dst_row[x] = s_hd_lut_y[src_row[x]];
    }
    uint8_t *c_dst = dst + HD_OUT_W * HD_OUT_H;
    for (uint32_t row = 0u; row < (HD_OUT_H / 2u); ++row) {
        const uint8_t *src_row = c_src + row * HD_OUT_STRIDE;
        uint8_t *dst_row = c_dst + row * HD_OUT_W;
        for (uint32_t x = 0u; x < HD_OUT_W; ++x) dst_row[x] = s_hd_lut_c[(uint8_t)(src_row[x] ^ 0x80u)];
    }
}

static inline int32_t hd_rnd_div(int32_t num, int32_t den)
{
    return num >= 0 ? (num + den / 2) / den : -((-num + den / 2) / den);
}

/* 0x0A31 = 10-bit 8+2 split plane 4:2:0: Y_MSB | C_MSB | Y_LSB | C_LSB.
 * 10-bit is limited range (Y 64..940, C 512+-448).  Round once to full-range 8-bit:
 *   Y8 = round((Y10-64)*255/876), C8 = round((C10-512)*255/896) + 128.
 * In-place compaction is safe: the packed dst advances slower than the src stride. */
static void hd_save_prep10(void)
{
    hd_dcache_inv((uint32_t)(uintptr_t)s_hd_out, s_hd_out_size);

    const uint8_t *ym = s_hd_out;
    const uint8_t *cm = s_hd_out + HD_10_C_MSB;
    const uint8_t *yl = s_hd_out + HD_10_Y_LSB_OFF;
    const uint8_t *cl = s_hd_out + HD_10_C_LSB_OFF;
    /* out_info[11..14] = the 4 plane strides: Y_MSB, C_MSB, Y_LSB, C_LSB
     * (verified on hw: 0xB80, 0xB80, 0x300, 0x300; [7]=Y stride dup, [9]/[10]=w/h) */
    uint32_t sy = s_hd_out_info[11], sc = s_hd_out_info[12];
    uint32_t syl = s_hd_out_info[13], scl = s_hd_out_info[14];
    if (sy < 2880u || sy > 8192u) sy = HD_OUT_STRIDE;
    if (sc < 2880u || sc > 8192u) sc = HD_OUT_STRIDE;
    if (syl < 720u || syl > 4096u) syl = 0x300u;
    if (scl < 720u || scl > 4096u) scl = 0x300u;

    uint8_t *dst = s_hd_out;
    uint32_t nz = 0u;
    for (uint32_t row = 0u; row < HD_OUT_H; ++row) {
        const uint8_t *mr = ym + row * sy;
        const uint8_t *lr = yl + row * syl;
        uint8_t *dr = dst + row * HD_OUT_W;
        for (uint32_t x = 0u; x < HD_OUT_W; ++x) {
            uint32_t v = ((uint32_t)mr[x] << 2) | ((lr[x >> 2] >> ((x & 3u) * 2u)) & 3u);
            int32_t y8 = hd_rnd_div(((int32_t)v - 64) * 255, 876);
            if (y8 < 0) y8 = 0;
            if (y8 > 255) y8 = 255;
            dr[x] = (uint8_t)y8;
            if (y8) nz++;
        }
    }
    s_hd_nz_y = nz;
    uint8_t *cdst = dst + HD_OUT_W * HD_OUT_H;
    for (uint32_t row = 0u; row < (HD_OUT_H / 2u); ++row) {
        const uint8_t *mr = cm + row * sc;
        const uint8_t *lr = cl + row * scl;
        uint8_t *dr = cdst + row * HD_OUT_W;
        for (uint32_t x = 0u; x < HD_OUT_W; ++x) {
            /* chroma is stored with the +0x80 sign bias (same as the 8-bit 0x0831 C plane) */
            uint32_t v = (((uint32_t)(mr[x] ^ 0x80u)) << 2) | ((lr[x >> 2] >> ((x & 3u) * 2u)) & 3u);
            int32_t c8 = hd_rnd_div(((int32_t)v - 512) * 255, 896) + 128;
            if (c8 < 0) c8 = 0;
            if (c8 > 255) c8 = 255;
            dr[x] = (uint8_t)c8;
        }
    }
}

static void hd_decode_run(void)
{
    uint32_t wr = 0xFFFFFFFFu;
    s_tm[8] = fmt_tick_ms();

    for (uint32_t w = 0u; w < 200u && *(const volatile uint8_t *)(uintptr_t)ADDR_MOVIE_REC_FLAG != 0u; ++w)
        s_api->yield_ms(25u);
    s_api->yield_ms(500u);

    /* The 16 MiB heap has only ~8.4 MiB contiguous free while the 6.14 MiB input copy
     * is alive (need 0x816000 for the NV12 out).  Free the two thumbnail RGBA buffers
     * (2 x 113,152 B, unused in LiveView) to make room; they lazily re-alloc later. */
    if (s_vid_rgba && s_api->heap_free) { s_api->heap_free(s_vid_rgba); s_vid_rgba = 0; }
    if (s_cov_rgba && s_api->heap_free) { s_api->heap_free(s_cov_rgba); s_cov_rgba = 0; }
    s_thumb_ready = 0u;
    s_cov_thumb_ok = 0u;

    if (s_api->heap_get_stats) s_api->heap_get_stats((S5HeapStats *)s_hd_hs2);
    if (!s_hd_out) {
        /* The 16 MiB managed heap only leaves ~8.4 MiB contiguous while the 6.14 MiB
         * input copy lives (need 0x816000).  Allocate the 8.5 MiB NV12 out straight
         * from Panasonic's official 1.75 GiB Bank-0 DRAM allocator instead. */
        uint32_t hh = ((uint32_t (*)(uint32_t, uint32_t, uint32_t))(uintptr_t)0x067E2E81u)(
                          HD_OUT_ALLOC_10, 1u, 0u);
        if (hh) {
            uint32_t ba = ((uint32_t (*)(uint32_t))(uintptr_t)0x067E30C9u)(hh);
            uint32_t sz = ((uint32_t (*)(uint32_t))(uintptr_t)0x067E310Du)(hh);
            if (ba >= 0x06000000u && ba < 0x40000000u && sz >= 0xAB9F00u) {
                s_hd_out = (uint8_t *)(uintptr_t)ba;
                s_hd_out_h = hh;
                s_hd_out_size = sz;
                s_hd_out_y_off = (sz >= HD_OUT_Y_PAD100 + HD_OUT_C_TIGHT) ? HD_OUT_Y_PAD100 : HD_OUT_Y_TIGHT;
            } else {
                (void)((int32_t (*)(uint32_t))(uintptr_t)0x067E2F41u)(hh);
            }
        }
    }
    if (!s_hd_out) {
        s_hd_out = (uint8_t *)s_api->heap_alloc(HD_OUT_ALLOC_PREF, 128u);
        if (s_hd_out) { s_hd_out_size = HD_OUT_ALLOC_PREF; s_hd_out_y_off = HD_OUT_Y_PAD100; }
        else {
            s_hd_out = (uint8_t *)s_api->heap_alloc(HD_OUT_ALLOC_MIN, 128u);
            if (s_hd_out) { s_hd_out_size = HD_OUT_ALLOC_MIN; s_hd_out_y_off = HD_OUT_Y_TIGHT; }
        }
    }
    if (s_api->heap_get_stats) s_api->heap_get_stats((S5HeapStats *)s_hd_hs);
    if (!s_hd_out) goto fail;
    if (!s_hd_in_ok || !s_hd_in) goto fail;

    s_tm[9] = fmt_tick_ms();
    s_hd_win_idx = 0xFFFFFFFFu;
    for (uint32_t idx = 0u; idx < HD_NTRIAL; ++idx) {
        uint32_t rc = 13u;
        for (uint32_t b = 0u; b < 20u && rc == 13u; ++b) {
            uint32_t *zp = (uint32_t *)(uintptr_t)s_hd_out;
            uint32_t nw = s_hd_out_size / 4u;
            for (uint32_t z = 0u; z < nw; ++z) zp[z] = 0u;
            hd_dcache_clean((uint32_t)(uintptr_t)s_hd_out, s_hd_out_size);
            hd_build_req(&k_hd_trials[idx]);
            s_hd_cb_done = 0u;
            s_hd_cb_msg0 = 0u;
            s_hd_cb_msg1 = 0u;
            __asm__ volatile("dmb sy" ::: "memory");
            rc = ((uint32_t (*)(const void *, void *, const void *))(uintptr_t)(VA_HW_CONV_ASYNC | 1u))(
                s_hd_req, s_hd_out_info, s_hd_cb);
            if (rc == 13u) s_api->yield_ms(50u);
        }
        s_hd_try_rc[idx] = rc;
        s_hd_trial_idx = idx;
        if (rc != 0u) continue;
        {
            uint32_t waited = 0u;
            while (!s_hd_cb_done && waited < 3500u && !s_stopping) {
                s_api->yield_ms(20u);
                waited += 20u;
            }
        }
        if (!s_hd_cb_done) goto fail;
        s_hd_try_msg1[idx] = s_hd_cb_msg1;
        s_hd_out_info0 = s_hd_out_info[0];
        s_hd_out_info1 = s_hd_out_info[1];
        s_hd_out_stride = s_hd_out_info[7];
        if (s_hd_cb_msg1 == 0x2Du && s_hd_out_info[1] == 0u) { s_hd_win_idx = idx; break; }
    }
    if (s_hd_win_idx == 0xFFFFFFFFu) goto fail;
    s_tm[10] = fmt_tick_ms();
    for (uint32_t k = 0u; k < 16u; ++k) s_hd_win_info[k] = s_hd_out_info[k];
    if (k_hd_trials[s_hd_win_idx].ofmt == 0x0A31u) hd_save_prep10(); else hd_save_prep();
    if (s_hd_in && s_api->heap_free) { s_api->heap_free(s_hd_in); s_hd_in = 0; }
    if (!s_hd_jpg) s_hd_jpg = (uint8_t *)s_api->heap_alloc(HD_JPG_ALLOC, 128u);
    if (!s_hd_jpg) goto fail;
    s_hd_jpg_size = jpeg_encode_nv12(s_hd_out, s_hd_out + HD_OUT_W * HD_OUT_H,
                                     HD_OUT_W, HD_OUT_H, HD_OUT_W, HD_OUT_W,
                                     s_hd_jpg, HD_JPG_ALLOC, HD_JPG_QUALITY);
    if (s_hd_jpg_size == 0u) goto fail;
    s_tm[11] = fmt_tick_ms();

    {
        char drv = path_drive_letter(s_hd_vid);
        char dir[32], cov[PATH_CAP];
        path_build_dir(drv, "LTMP", dir, sizeof(dir));
        s_s5_io.mkdir_p(dir);
        { char cstem[12]; uint32_t cp = 0u;
          ff_strcat(cstem, &cp, sizeof(cstem), "HC");
          ff_strcat_u32_pad(cstem, &cp, sizeof(cstem), live_source_seq(s_hd_vid) % 10000u, 4u);
          path_build_out(drv, "LTMP", cstem, ".JPG", cov, sizeof(cov)); }
        for (uint32_t t = 0u; t < 100u; ++t) {
            wr = (uint32_t)s_api->file_write_all(cov, s_hd_jpg, s_hd_jpg_size);
            if (wr == 0u) break;
            s_api->yield_ms(50u);
        }
        s_hd_wr_rc = wr;
        if (wr == 0u) {
            (void)queue_push(JOB_LIVE_PAIR, 0u, 0xFFFFFFFFu, s_hd_vid, cov);
        }
    }

fail:
    s_tm[12] = fmt_tick_ms();
    if (s_hd_jpg && s_api->heap_free) { s_api->heap_free(s_hd_jpg); s_hd_jpg = 0; }
    if (s_hd_out) {
        if (s_hd_out_h) { (void)((int32_t (*)(uint32_t))(uintptr_t)0x067E2F41u)(s_hd_out_h); s_hd_out_h = 0; }
        else if (s_api->heap_free) s_api->heap_free(s_hd_out);
        s_hd_out = 0; s_hd_out_size = 0u;
    }
    if (s_hd_in && s_api->heap_free) { s_api->heap_free(s_hd_in); s_hd_in = 0; }
    s_hd_in_ok = 0u;
    s_hd_arm = 0u;
    s_hd_taken = 0u;
}

/* ---- Deferred ("batch later") composition -----------------------------------------
 * When "合成时机 = 稍后批量合成" (s_live_defer=1, only meaningful with s_auto_cover=1):
 *   - at recording end the captured compressed frame (6.14 MB) is written to
 *     A:\LTMP\<stem>.FR1 and an item {src,frame} is stored in the plugin KV;
 *   - the Luminol action "批量合成实况" (JOB_BATCH_LIVE) drains the list: loads the
 *     FR1, runs the same headless decode -> JPEG -> JOB_LIVE_PAIR as the auto path.
 * Survives reboots (KV + SD file). ---- */
#define LPH_PEND_MAX 4u
typedef struct { char src[PATH_CAP]; char frame[PATH_CAP]; } LphPendItem;

static void live_pend_key(int i, char *k) { k[0]='p'; k[1]=(char)('0'+i); k[2]='\0'; }

static int live_pend_get(int i, LphPendItem *it)
{
    char k[4]; uint32_t got=0u;
    if (s_live_kv == S5_KV_INVALID_HANDLE || !s_api || !s_api->kv_get_blob) return 0;
    live_pend_key(i, k);
    if (s_api->kv_get_blob(s_live_kv, k, it, (uint32_t)sizeof(*it), &got) != 0 ||
        got != (uint32_t)sizeof(*it) || !it->src[0] || !it->frame[0]) return 0;
    return 1;
}

static int live_pend_add(const char *src, const char *frame)
{
    LphPendItem it;
    if (s_live_kv == S5_KV_INVALID_HANDLE || !s_api || !s_api->kv_set_blob) return -1;
    for (int i = 0; i < (int)LPH_PEND_MAX; ++i) {
        if (!live_pend_get(i, &it)) {
            char k[4]; live_pend_key(i, k);
            ff_memset(&it, 0, sizeof(it));
            ff_strcpy(it.src, src, sizeof(it.src));
            ff_strcpy(it.frame, frame, sizeof(it.frame));
            if (s_api->kv_set_blob(s_live_kv, k, &it, (uint32_t)sizeof(it)) == 0) {
                if (s_api->kv_flush) s_api->kv_flush();
                return i;
            }
            return -1;
        }
    }
    return -1;
}

static void live_pend_del(int i)
{
    char k[4]; live_pend_key(i, k);
    if (s_live_kv != S5_KV_INVALID_HANDLE && s_api && s_api->kv_del) {
        if (s_api->kv_del(s_live_kv, k) == 0 && s_api->kv_flush) s_api->kv_flush();
    }
}

/* Deferred save at recording end: persist the 6.14 MB compressed frame. */
static void hd_defer_save(void)
{
    if (!s_api || !s_hd_in_ok || !s_hd_in) { hd_decode_run(); return; }
    char stem[16], path[PATH_CAP];
    path_extract_stem(s_hd_vid, stem, sizeof(stem));
    path_build_out(path_drive_letter(s_hd_vid), "LTMP", stem, ".FR1", path, sizeof(path));
    uint32_t wr = 0xFFFFFFFFu;
    for (uint32_t t = 0u; t < 50u; ++t) {
        wr = (uint32_t)s_api->file_write_all(path, s_hd_in, HD_IN_BYTES);
        if (wr == 0u) break;
        s_api->yield_ms(100u);
    }
    if (wr == 0u) {
        if (live_pend_add(s_hd_vid, path) >= 0)
            ff_strcpy(s_last_result, "实况已暂存，待批量合成", sizeof(s_last_result));
        else {
            (void)s_api->file_unlink(path);
            ff_strcpy(s_last_result, "暂存列表已满", sizeof(s_last_result));
        }
    } else {
        ff_strcpy(s_last_result, "暂存首帧失败", sizeof(s_last_result));
    }
    if (s_hd_in && s_api->heap_free) { s_api->heap_free(s_hd_in); s_hd_in = 0; }
    s_hd_in_ok = 0u; s_hd_arm = 0u; s_hd_taken = 0u;
}

/* 立即合成 = background auto-drain: take the first pending item, load its FR1 frame,
 * run the SAME headless decode as the batch path (queues JOB_LIVE_PAIR on success). */
static int live_pend_any(void)
{
    LphPendItem it;
    for (int i = 0; i < (int)LPH_PEND_MAX; ++i)
        if (live_pend_get(i, &it)) return 1;
    return 0;
}

static int live_pend_start_first(void)
{
    for (int i = 0; i < (int)LPH_PEND_MAX; ++i) {
        LphPendItem it;
        if (!live_pend_get(i, &it)) continue;
        resolve_video_path(&s_s5_io, it.src, sizeof(it.src));
        if (!live_file_ok(it.src) || !live_file_ok(it.frame)) {
            s_bd[0] = 2u;
            if (s_api->file_unlink) (void)s_api->file_unlink(it.frame);
            live_pend_del(i);
            continue;
        }
        if (!s_hd_in) s_hd_in = (uint8_t *)s_api->heap_alloc(HD_IN_BYTES, 128u);
        if (!s_hd_in) { s_bd[0] = 3u; return 0; }
        {
            void *h = s_s5_io.open_r(it.frame);
            uint32_t got = 0u;
            if (h) { got = s_s5_io.read(h, s_hd_in, HD_IN_BYTES); s_s5_io.close(h); }
            s_bd[1] = got;
            if (got != HD_IN_BYTES) {
                s_bd[0] = 4u;
                if (s_api->file_unlink) (void)s_api->file_unlink(it.frame);
                live_pend_del(i);
                continue;
            }
        }
        s_bd[0] = 5u;
        s_hd_in_ok = 1u;
        s_hd_src_stride = 0x1900u;
        ff_strcpy(s_hd_vid, it.src, sizeof(s_hd_vid));
        s_hd_win_idx = 0xFFFFFFFFu;
        s_hd_wr_rc = 0xFFFFFFFFu;
        hd_decode_run();
        s_bd[2] = s_hd_win_idx;
        s_bd[3] = s_hd_jpg_size;
        s_bd[4] = s_hd_wr_rc;
        if (s_hd_win_idx != 0xFFFFFFFFu && s_hd_wr_rc == 0u) {
            if (s_api->file_unlink) (void)s_api->file_unlink(it.frame);
            live_pend_del(i);
            return 1;
        }
        s_bd[0] = 6u;
        return 0;
    }
    return 0;
}

/* Batch action body (runs on the worker task through JOB_BATCH_LIVE). */
static void live_batch_run(void)
{
    uint32_t n_ok = 0u, n_all = 0u, n_fail = 0u;
    s_bd[0] = 0u;
    for (int i = 0; i < (int)LPH_PEND_MAX; ++i) {
        LphPendItem it;
        if (!live_pend_get(i, &it)) continue;
        n_all++;
        s_bd[0] = 1u;
        /* the stored src may be the recorder temp name (.mvd/.mdt) -> resolve to final .MOV */
        resolve_video_path(&s_s5_io, it.src, sizeof(it.src));
        if (!live_file_ok(it.src) || !live_file_ok(it.frame)) {
            s_bd[0] = 2u;
            if (s_api->file_unlink) (void)s_api->file_unlink(it.frame);
            live_pend_del(i);
            continue;
        }
        if (!s_hd_in) s_hd_in = (uint8_t *)s_api->heap_alloc(HD_IN_BYTES, 128u);
        if (!s_hd_in) { n_fail++; s_bd[0] = 3u; break; }
        {
            void *h = s_s5_io.open_r(it.frame);
            uint32_t got = 0u;
            if (h) { got = s_s5_io.read(h, s_hd_in, HD_IN_BYTES); s_s5_io.close(h); }
            s_bd[1] = got;
            if (got != HD_IN_BYTES) {
                s_bd[0] = 4u;
                if (s_api->file_unlink) (void)s_api->file_unlink(it.frame);
                live_pend_del(i);
                continue;
            }
        }
        s_hd_in_ok = 1u;
        s_hd_src_stride = 0x1900u;
        ff_strcpy(s_hd_vid, it.src, sizeof(s_hd_vid));
        s_hd_win_idx = 0xFFFFFFFFu;
        s_hd_wr_rc = 0xFFFFFFFFu;
        hd_decode_run();
        s_bd[2] = s_hd_win_idx;
        s_bd[3] = s_hd_jpg_size;
        s_bd[4] = s_hd_wr_rc;
        if (s_hd_win_idx != 0xFFFFFFFFu && s_hd_wr_rc == 0u) {
            s_bd[0] = 5u;
            n_ok++;
            if (s_api->file_unlink) (void)s_api->file_unlink(it.frame);
            live_pend_del(i);
        } else {
            s_bd[0] = 6u;
            n_fail++;
        }
    }
    {
        uint32_t pos = 0u;
        if (n_all == 0u) ff_strcpy(s_last_result, "没有待合成的实况", sizeof(s_last_result));
        else {
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), "批量实况 成功");
            ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), n_ok);
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), "/");
            ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), n_all);
            if (n_fail) { ff_strcat(s_last_result, &pos, sizeof(s_last_result), " 失败"); ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), n_fail); }
        }
    }
}

/* Debug-only directory snapshot of A:\LIVE (readable via DevLink OP_MEM_READ + nm). */
static volatile char     s_dbg_ls_name[24][40];
static volatile uint32_t s_dbg_ls_size[24];
static uint32_t s_dbg_ls_cnt;
static int dbg_ls_cb(const S5DirEntry *e, void *ctx)
{
    (void)ctx;
    if (!e || e->name[0] == '.') return 1;
    if (s_dbg_ls_cnt >= 24u) return 0;
    {
        uint32_t i = 0u;
        for (; i < 39u && e->name[i]; ++i) s_dbg_ls_name[s_dbg_ls_cnt][i] = e->name[i];
        s_dbg_ls_name[s_dbg_ls_cnt][i] = '\0';
        s_dbg_ls_size[s_dbg_ls_cnt] = (uint32_t)e->size;
        s_dbg_ls_cnt++;
    }
    return 1;
}
static void dbg_ls_run(void)
{
    s_dbg_ls_cnt = 0u;
    if (s_api && s_api->dir_list) (void)s_api->dir_list("A:\\LIVE", dbg_ls_cb, 0);
}

__attribute__((unused))
static void live_auto_cover_arm(const char *stem) {
    if (!s_auto_cover || !s_live_auto || s_paused || !stem || !stem[0]) return;
    if (s_auto_cover_armed) return;
    ff_strcpy(s_auto_cover_stem, stem, sizeof(s_auto_cover_stem));
    __asm__ volatile("dmb" ::: "memory");
    s_auto_cover_armed = 1u;
}

static void record_open_fd(uint32_t drv, uint32_t fd, const char *rel, uint32_t mode) {
    if (s_stopping || fd == 0u || !rel) return;
    uint8_t kind = classify_dcim_rel(rel);
    if (kind == 0u) return;

    /* Ultra-fast read-mode sniffer: browsing any .MOV/.MP4/.JPG in Playback immediately adds it to Live Workshop! */
    if ((mode & 0x0F06u) == 0u) {
        if (kind == 3u || kind == 4u) {
            build_full_drv_path(drv, rel, s_open_tmp, PATH_CAP);
            if (kind == 4u) {
                catalog_add_entry(s_vid_list, &s_vid_cnt, &s_vid_sel, drv, s_open_tmp);
                /* Only update s_last_vid if real .MOV/.MP4 (not .mdt) */
                uint32_t l = ff_strlen(s_open_tmp);
                if (l >= 4u && (ff_streq_ci(s_open_tmp + l - 4u, ".MOV") || ff_streq_ci(s_open_tmp + l - 4u, ".MP4"))) {
                    ff_strcpy(s_last_vid, s_open_tmp, PATH_CAP);
                    s_last_vid_drv = drv;
                    /* Track exact video currently viewed/played in Playback mode! */
                    if ((*(const volatile uint8_t *)(uintptr_t)ADDR_LV_DISP_MODE) == 2u) {
                        char vstem[16];
                        path_extract_stem(s_open_tmp, vstem, sizeof(vstem));
                        int same_clip = (s_pb_cur_stem[0] && ff_streq_ci(vstem, s_pb_cur_stem));
                        ff_strcpy(s_pb_cur_vid, s_open_tmp, PATH_CAP);
                        ff_strcpy(s_pb_cur_stem, vstem, sizeof(s_pb_cur_stem));
                        s_pb_cur_drv    = drv;
                        s_pb_cur_is_vid = 1u;
                        if (!same_clip) {
                            /* User switched to another clip in Playback -> reset to Stage 1 & refresh HUD */
                            s_pick_stage   = 1u;
                            s_pick_pb_tick = fmt_tick_ms();
                            if (s_api) s_api->fw_commit_ui();
                        } else if (s_pending_cnt > 0u && s_pick_stage == 1u &&
                                   (fmt_tick_ms() - s_pick_pb_tick) >= 450u) {
                            /* Same clip re-opened >=450ms later -> user tapped touchscreen Play! */
                            s_pick_stage = 2u;
                            if (s_api) s_api->fw_commit_ui();
                        }
                    }
                }
            } else {
                catalog_add_entry(s_jpg_list, &s_jpg_cnt, &s_jpg_sel, drv, s_open_tmp);
                ff_strcpy(s_last_jpg, s_open_tmp, PATH_CAP);
                s_last_jpg_drv = drv;
                if ((*(const volatile uint8_t *)(uintptr_t)ADDR_LV_DISP_MODE) == 2u) {
                    s_pb_cur_is_vid = 0u;
                    s_pick_stage    = 1u;
                    if (s_api) s_api->fw_commit_ui();
                }
            }
        }
        return;
    }

    /* Any camera-side DCIM write open (still photo kind3 / video kind4) while a background
     * live-photo compose is running -> preempt it. The compose aborts at the next io gate,
     * removes its partial outputs, and is re-queued to retry after the capture ends. */
    if (s_live_bg && (kind == 3u || kind == 4u)) s_preempt = 1u;

    /* ANY DCIM video write open (live on OR off) -> recording-in-progress signal.
     * 0x08AA45A4 (ADDR_MOVIE_REC_FLAG) reads 0 during a plain (s_live_auto=0) video,
     * so it cannot be trusted as the busy indicator. */
    if (kind == 4u) {
        s_rec_any      = 1u;
        s_rec_any_fd   = fd;
        s_rec_any_tick = fmt_tick_ms();
    }

    /* Live Photo 3-second recording limiter: arm on first DCIM video write open when s_live_auto is ON! */
    if (kind == 4u && s_live_auto && !s_paused) {
        char vstem[16];
        path_extract_stem(rel, vstem, sizeof(vstem));
        if (!s_rec_active || !ff_streq_ci(vstem, s_rec_stem)) {
            ff_strcpy(s_rec_stem, vstem, sizeof(s_rec_stem));
            s_rec_fd         = fd;
            s_rec_stop_phase = 0u;
            s_rec_start_tick  = fmt_tick_ms();
            s_rec_start_sec   = fmt_rtc_total_sec();
            s_rec_start_epoch = fmt_rtc_now_epoch();
            s_yuv_probe_drv   = drv_handle_to_letter(drv);
            s_yuv_probe_state = 0u; /* Arm 1x read-only .bss display-plane probe for this clip */
            __asm__ volatile("dmb" ::: "memory");
            s_rec_active     = 1u;
            s_hd_arm         = 1u;   /* headless: capture frame 0 of THIS clip */
            s_hd_taken       = 0u;
            if (s_api) {
                if (s_hud_id >= 0) (void)s_api->ui_set_hud_visible(s_hud_id, 1);
                s_api->fw_commit_ui();
            }
        }
    }

    /* A playback "Save Frame" writes a new JPG; remember that exact fd. */
    if (kind == 3u && s_live_auto && !s_paused &&
        (*(const volatile uint8_t *)(uintptr_t)ADDR_LV_DISP_MODE) == 2u) {
        s_live_frame_fd   = fd;
        s_live_frame_open = 1u;
    }

    for (uint32_t i = 0u; i < OPEN_FD_SLOTS; ++i) {
        if (!s_open_fds[i].used || s_open_fds[i].fd == fd) {
            s_open_fds[i].used = 1u;
            s_open_fds[i].kind = kind;
            s_open_fds[i].fd   = fd;
            s_open_fds[i].drv  = drv;
            ff_strcpy(s_open_fds[i].rel, rel, PATH_CAP);
            return;
        }
    }
}

static uint32_t hook_fs_open_1(uint32_t drv, uint32_t *out_fd, const char *rel, uint32_t mode) {
    uint32_t rc = s_next_open1 ? s_next_open1(drv, out_fd, rel, mode) : 1u;
    if (rc == 0u && out_fd)
        record_open_fd(drv, *out_fd, rel, mode);
    return rc;
}

static uint32_t hook_fs_open_2(uint32_t drv, uint32_t *out_fd, const char *rel, uint32_t mode) {
    uint32_t rc = s_next_open2 ? s_next_open2(drv, out_fd, rel, mode) : 1u;
    if (rc == 0u && out_fd)
        record_open_fd(drv, *out_fd, rel, mode);
    return rc;
}

static void make_companion_jpg_path(const char *rw2_path, char *out, uint32_t cap) {
    ff_strcpy(out, rw2_path, cap);
    uint32_t len = ff_strlen(out);
    if (len >= 4u && out[len - 4u] == '.') {
        out[len - 3u] = 'J'; out[len - 2u] = 'P'; out[len - 1u] = 'G';
    } else {
        out[0] = '\0';
    }
}

/* Ultra-thin fs_close hook: ZERO large stack buffers, ZERO RTOS task creation, strict 1x-per-video dedup! */
static uint32_t hook_fs_close(uint32_t fd, uint32_t flags) {
    uint32_t rc = s_next_close ? s_next_close(fd, flags) : 1u;
    if (rc != 0u || s_stopping) return rc;

    for (uint32_t i = 0u; i < OPEN_FD_SLOTS; ++i) {
        if (s_open_fds[i].used && s_open_fds[i].fd == fd) {
            uint8_t kind = s_open_fds[i].kind;
            uint32_t drv = s_open_fds[i].drv;
            build_full_drv_path(drv, s_open_fds[i].rel, s_close_tmp, PATH_CAP);
            s_open_fds[i].used = 0u;

            path_basename(s_close_tmp, s_last_media, sizeof(s_last_media));
            if (kind == 2u || kind == 3u) s_still_event++;
            if (kind == 1u) {
                s_hsp_mode_active = 1u;
                ff_strcpy(s_last_hsp, s_close_tmp, PATH_CAP);
                s_last_hsp_drv = drv;
                if (s_hsp_auto && !s_paused) (void)queue_push(JOB_HSP, 0u, drv, s_close_tmp, 0);
            } else if (kind == 2u) {
                ff_strcpy(s_last_rw2, s_close_tmp, PATH_CAP);
                s_last_rw2_drv = drv;
                if (s_live_pre_still_wait && s_live_auto && s_auto_cover) {
                    ff_strcpy(s_live_pre_rw2_path, s_close_tmp, PATH_CAP);
                    s_live_pre_rw2_ready = 1u;
                }
                if (s_rw2_auto && !s_paused) {
                    make_companion_jpg_path(s_close_tmp, s_close_aux, PATH_CAP);
                    (void)queue_push(JOB_RW2, 0u, drv, s_close_tmp, s_close_aux);
                }
            } else if (kind == 3u) {
                s_hsp_mode_active = 0u;
                s_scan_dirty = 1u;
                ff_strcpy(s_last_jpg, s_close_tmp, PATH_CAP);
                s_last_jpg_drv = drv;
                if (s_live_pre_still_wait && s_live_auto && s_auto_cover) {
                    ff_strcpy(s_live_pre_jpg_path, s_close_tmp, PATH_CAP);
                    s_live_pre_jpg_ready = 1u;
                }
                catalog_add_entry(s_jpg_list, &s_jpg_cnt, &s_jpg_sel, drv, s_close_tmp);
                int this_frame = (s_live_frame_open && fd == s_live_frame_fd);
                if (this_frame) {
                    s_live_frame_open = 0u;
                    s_live_frame_fd   = 0u;
                }
                if (this_frame && s_live_auto && !s_paused && s_pb_cur_vid[0] &&
                    (*(const volatile uint8_t *)(uintptr_t)ADDR_LV_DISP_MODE) == 2u) {
                    /* Bind to the exact video currently open in Playback, not a 4 s time guess.
                     * The source is explicit, so saving a later frame also rebuilds the same output pair. */
                    char jstem[16];
                    path_extract_stem(s_pb_cur_vid, jstem, sizeof(jstem));
                    pending_remove_stem(jstem);
                    (void)queue_push(JOB_LIVE_PAIR, 0u, s_pb_cur_drv,
                                     s_pb_cur_vid, s_close_tmp);
                    s_pick_stage = 0u;
                    ff_strcpy(s_last_result, "封面已取，后台合成", sizeof(s_last_result));
                }
            } else if (kind == 4u) {
                /* Only disarm 3s limiter when primary recording fd closes OR >=800ms elapsed (ignores early temp files!) */
                uint32_t rec_ms = fmt_elapsed_ms_since(s_rec_start_tick, s_rec_start_sec);
                if (fd == s_rec_fd || rec_ms >= 800u) {
                    s_rec_active     = 0u;
                    s_rec_stop_phase = 0u;
                    s_rec_fd         = 0u;
                }
                if (fd == s_rec_any_fd || (uint32_t)(fmt_tick_ms() - s_rec_any_tick) >= 800u)
                    s_rec_any = 0u;
                s_scan_dirty = 1u;
                ff_strcpy(s_last_vid, s_close_tmp, PATH_CAP);
                s_last_vid_drv = drv;
                catalog_add_entry(s_vid_list, &s_vid_cnt, &s_vid_sel, drv, s_close_tmp);
                /* STRICT 1x-per-video stem deduplication: DC-S5 opens/closes .mdt/.mvd/.MOV multiple times
                 * for a single clip; deduplicating by stem guarantees strictly ONE auto Live Photo per clip! */
                if (s_live_auto && !s_paused) {
                    char vstem[16];
                    path_extract_stem(s_close_tmp, vstem, sizeof(vstem));
                    if (!s_last_live_stem[0] || !ff_streq_ci(vstem, s_last_live_stem)) {
                        ff_strcpy(s_last_live_stem, vstem, sizeof(s_last_live_stem));
                        if (s_live_cover == LIVE_COVER_PICK_FRAME) {
                            s_pick_stage = 0u;
                            if (s_auto_cover && s_hd_taken && s_hd_in_ok) {
                                /* Headless path: frame 0 was copied from supplyVideoSource.
                                 * Worker decodes 0x8AB1 -> NV12 -> JPEG, then pushes the normal
                                 * JOB_LIVE_PAIR (same LTMP -> LIVE naming as the product). */
                                ff_strcpy(s_hd_vid, s_close_tmp, PATH_CAP);
                                s_hd_pending = 1u;
                                ff_strcpy(s_last_result, "headless首帧待解码", sizeof(s_last_result));
                            } else if (s_auto_cover && s_live_pre_cover_ready && s_live_pre_cover_path[0]) {
                                /* Fast path: SHUTTER_FULL was captured before this clip started.
                                 * It is already a real still (JPEG or RW2 preview); skip Playback UI. */
                                (void)queue_push(JOB_LIVE_PAIR, 0u, drv, s_close_tmp, s_live_pre_cover_path);
                                s_live_pre_cover_ready = 0u;
                                s_live_pre_cover_path[0] = '\0';
                                ff_strcpy(s_last_result, "静帧已取，后台合成", sizeof(s_last_result));
                            } else {
                                uint32_t ep = s_rec_start_epoch ? s_rec_start_epoch : fmt_rtc_now_epoch();
                                pending_add(drv, s_close_tmp, ep);
                                ff_strcpy(s_last_result,
                                          s_auto_cover ? "静帧失败，请回放存帧" : "待选帧(请按回放键)",
                                          sizeof(s_last_result));
                                if (s_api) {
                                    if (s_hud_id >= 0) (void)s_api->ui_set_hud_visible(s_hud_id, 1);
                                    s_api->fw_commit_ui();
                                }
                            }
                        } else if (s_last_jpg[0]) {
                            (void)queue_push(JOB_LIVE_AUTO, 0u, drv, s_close_tmp, s_last_jpg);
                        } else {
                            ff_strcpy(s_last_result, "无高清封面(请先拍图)", sizeof(s_last_result));
                        }
                    }
                }
            }
            break;
        }
    }
    return rc;
}

/* Resolve Panasonic temp movie filename (.mdt/.mvd/.udt) to final renamed .MOV or .MP4 */
static void resolve_video_path(const FmtIo *io, char *path, uint32_t cap) {
    void *h = io->open_r(path);
    if (h) { io->close(h); return; }

    uint32_t len = ff_strlen(path);
    if (len < 5u || path[len - 4u] != '.') return;

    static const char *const VID_EXTS[2] = { ".MOV", ".MP4" };
    char cand[PATH_CAP];
    for (uint32_t attempt = 0u; attempt < 2u && !s_stopping; ++attempt) {
        for (uint32_t e = 0u; e < 2u; ++e) {
            ff_strcpy(cand, path, PATH_CAP);
            cand[len - 4u] = VID_EXTS[e][0];
            cand[len - 3u] = VID_EXTS[e][1];
            cand[len - 2u] = VID_EXTS[e][2];
            cand[len - 1u] = VID_EXTS[e][3];
            h = io->open_r(cand);
            if (h) {
                io->close(h);
                ff_strcpy(path, cand, cap);
                ff_strcpy(s_last_vid, cand, PATH_CAP);
                path_basename(cand, s_last_media, sizeof(s_last_media));
                catalog_add_entry(s_vid_list, &s_vid_cnt, &s_vid_sel,
                                  (cand[0] == 'B') ? s_drv_b : s_drv_a, cand);
                return;
            }
        }
        /* Give camera up to 1s more to finish final .mdt -> .MOV/.MP4 rename on large clips */
        if (attempt == 0u && s_api) {
            for (uint32_t w = 0u; w < 10u && !s_stopping; ++w)
                s_api->yield_ms(100u);
        }
    }
}

#ifdef S5_DIR_ATTR_DIR
typedef struct {
    char     best_dir[20];
    uint32_t best_num;
} DirDcimCtx;

static int cb_find_pana_dir(const S5DirEntry *e, void *ctx) {
    DirDcimCtx *c = (DirDcimCtx *)ctx;
    if (!e || !(e->attr & S5_DIR_ATTR_DIR)) return 1;
    const char *n = e->name;
    if (n[0] >= '0' && n[0] <= '9' && n[1] >= '0' && n[1] <= '9' && n[2] >= '0' && n[2] <= '9' && n[3] == '_') {
        uint32_t num = (uint32_t)(n[0] - '0') * 100u + (uint32_t)(n[1] - '0') * 10u + (uint32_t)(n[2] - '0');
        if (num >= c->best_num) {
            c->best_num = num;
            ff_strcpy(c->best_dir, n, sizeof(c->best_dir));
        }
    }
    return 1;
}

typedef struct {
    char     drv_ch;
    uint32_t drv_h;
    char     dir_path[40];
    char     v_names[MEDIA_LIST_MAX][16];
    uint32_t v_keys[MEDIA_LIST_MAX];
    uint32_t v_cnt;
    char     j_names[MEDIA_LIST_MAX][16];
    uint32_t j_keys[MEDIA_LIST_MAX];
    uint32_t j_cnt;
} DirMediaCtx;

static uint32_t dcf_sort_key(const char *name) {
    uint32_t len = ff_strlen(name);
    if (len < 12u || name[8] != '.') return 0u;
    uint32_t v = 0u;
    for (uint32_t i = 1u; i < 8u; ++i) {
        if (name[i] >= '0' && name[i] <= '9')
            v = v * 10u + (uint32_t)(name[i] - '0');
    }
    return v;
}

static void top_insert_media(char names[MEDIA_LIST_MAX][16], uint32_t keys[MEDIA_LIST_MAX],
                             uint32_t *cnt, const char *name, uint32_t key) {
    uint32_t n = *cnt;
    /* Keep strictly the newest MEDIA_LIST_MAX entries sorted descending (index 0 = newest) */
    uint32_t pos = n;
    for (uint32_t i = 0u; i < n; ++i) {
        if (key > keys[i]) { pos = i; break; }
    }
    if (pos >= MEDIA_LIST_MAX) return;
    uint32_t end = (n < MEDIA_LIST_MAX) ? n : (MEDIA_LIST_MAX - 1u);
    for (uint32_t i = end; i > pos; --i) {
        keys[i] = keys[i - 1u];
        ff_strcpy(names[i], names[i - 1u], 16u);
    }
    keys[pos] = key;
    ff_strcpy(names[pos], name, 16u);
    if (n < MEDIA_LIST_MAX) *cnt = n + 1u;
}

static int cb_enum_dcim_media(const S5DirEntry *e, void *ctx) {
    DirMediaCtx *c = (DirMediaCtx *)ctx;
    if (!e || (e->attr & S5_DIR_ATTR_DIR)) return 1;
    uint32_t len = ff_strlen(e->name);
    if (len < 5u || len >= 16u) return 1;
    const char *ext = e->name + len - 4u;
    if (ext[0] != '.') return 1;
    uint32_t key = dcf_sort_key(e->name);
    if (key == 0u) key = ((uint32_t)e->day << 17) | ((uint32_t)e->hour << 12) | ((uint32_t)e->minute << 6) | e->second;
    if (ff_streq_ci(ext, ".MOV") || ff_streq_ci(ext, ".MP4")) {
        top_insert_media(c->v_names, c->v_keys, &c->v_cnt, e->name, key);
    } else if (ff_streq_ci(ext, ".JPG")) {
        top_insert_media(c->j_names, c->j_keys, &c->j_cnt, e->name, key);
    }
    return 1;
}
static DirMediaCtx s_dir_mctx;
#endif

/* Scan SD card DCIM media: prefers native api->dir_list() (works right after cold boot with ZERO anchor!),
 * falling back to neighbor DCF probing if dir_list is unavailable. */
__attribute__((noinline))
static void scan_sd_neighbors(const FmtIo *io) {
    uint32_t found_v = 0u, found_j = 0u;
    int used_dir_list = 0;

#ifdef S5_DIR_ATTR_DIR
    if (s_api && s_api->dir_list) {
        static const char DRVS[2] = { 'A', 'B' };
        for (uint32_t di = 0u; di < 2u && !s_stopping; ++di) {
            char dcim_root[12];
            dcim_root[0] = DRVS[di]; dcim_root[1] = ':'; dcim_root[2] = '\\';
            dcim_root[3] = 'D'; dcim_root[4] = 'C'; dcim_root[5] = 'I'; dcim_root[6] = 'M'; dcim_root[7] = '\0';
            DirDcimCtx dctx;
            ff_memset(&dctx, 0, sizeof(dctx));
            if (s_api->dir_list(dcim_root, cb_find_pana_dir, &dctx) >= 0 && dctx.best_dir[0]) {
                ff_memset(&s_dir_mctx, 0, sizeof(s_dir_mctx));
                s_dir_mctx.drv_ch = DRVS[di];
                s_dir_mctx.drv_h  = (DRVS[di] == 'B') ? s_drv_b : s_drv_a;
                uint32_t dp = 0u;
                ff_strcat(s_dir_mctx.dir_path, &dp, sizeof(s_dir_mctx.dir_path), dcim_root);
                ff_strcat(s_dir_mctx.dir_path, &dp, sizeof(s_dir_mctx.dir_path), "\\");
                ff_strcat(s_dir_mctx.dir_path, &dp, sizeof(s_dir_mctx.dir_path), dctx.best_dir);
                fmt_set_progress(25u);
                if (s_api->dir_list(s_dir_mctx.dir_path, cb_enum_dcim_media, &s_dir_mctx) >= 0) {
                    used_dir_list = 1;
                    /* Insert oldest->newest so index 0 ends up newest */
                    for (int i = (int)s_dir_mctx.v_cnt - 1; i >= 0; --i) {
                        char fp[PATH_CAP];
                        uint32_t p = 0u;
                        ff_strcat(fp, &p, sizeof(fp), s_dir_mctx.dir_path);
                        ff_strcat(fp, &p, sizeof(fp), "\\");
                        ff_strcat(fp, &p, sizeof(fp), s_dir_mctx.v_names[i]);
                        catalog_add_entry(s_vid_list, &s_vid_cnt, &s_vid_sel, s_dir_mctx.drv_h, fp);
                        found_v++;
                    }
                    for (int i = (int)s_dir_mctx.j_cnt - 1; i >= 0; --i) {
                        char fp[PATH_CAP];
                        uint32_t p = 0u;
                        ff_strcat(fp, &p, sizeof(fp), s_dir_mctx.dir_path);
                        ff_strcat(fp, &p, sizeof(fp), "\\");
                        ff_strcat(fp, &p, sizeof(fp), s_dir_mctx.j_names[i]);
                        catalog_add_entry(s_jpg_list, &s_jpg_cnt, &s_jpg_sel, s_dir_mctx.drv_h, fp);
                        found_j++;
                    }
                    if (found_v > 0u || found_j > 0u) break;
                }
            }
        }
    }
#endif

    if (!used_dir_list) {
        if (!s_scan_has_anchor) {
            ff_strcpy(s_last_result, "请先回放看一眼目标视频或拍1张", sizeof(s_last_result));
            return;
        }
        uint32_t drv_h = (s_scan_drv == 'B') ? s_drv_b : s_drv_a;
        uint32_t start_n = (s_scan_num > 40u) ? (s_scan_num - 40u) : 1u;
        uint32_t end_n   = (s_scan_num + 10u < 9999u) ? (s_scan_num + 10u) : 9999u;
        uint32_t span = (end_n - start_n) + 1u;
        char cand[PATH_CAP];

        for (uint32_t n = start_n; n <= end_n && !s_stopping; ++n) {
            uint32_t done = n - start_n;
            fmt_set_progress(5u + (done * 65u) / (span ? span : 1u));
            static const char *const EXTS[3] = { ".MOV", ".MP4", ".JPG" };
            static const char PREFS[2] = { 'P', '_' };
            for (uint32_t ei = 0u; ei < 3u && !s_stopping; ++ei) {
                for (uint32_t pi = 0u; pi < 2u; ++pi) {
                    if (ei < 2u && pi == 1u) continue;
                    uint32_t p = 0u;
                    if (p + 2u < sizeof(cand)) { cand[p++] = s_scan_drv; cand[p++] = ':'; }
                    ff_strcat(cand, &p, sizeof(cand), "\\DCIM\\");
                    ff_strcat(cand, &p, sizeof(cand), s_scan_folder);
                    ff_strcat(cand, &p, sizeof(cand), "\\");
                    if (p + 1u < sizeof(cand)) cand[p++] = PREFS[pi];
                    cand[p] = '\0';
                    ff_strcat_u32_pad(cand, &p, sizeof(cand), s_scan_fnum, 3u);
                    ff_strcat_u32_pad(cand, &p, sizeof(cand), n, 4u);
                    ff_strcat(cand, &p, sizeof(cand), EXTS[ei]);

                    void *h = io->open_r(cand);
                    if (h) {
                        io->close(h);
                        if (ei < 2u) {
                            catalog_add_entry(s_vid_list, &s_vid_cnt, &s_vid_sel, drv_h, cand);
                            found_v++;
                        } else {
                            catalog_add_entry(s_jpg_list, &s_jpg_cnt, &s_jpg_sel, drv_h, cand);
                            found_j++;
                        }
                        break;
                    }
                }
            }
        }
    }
    fmt_set_progress(75u);
    /* Populate exact recording/EXIF timestamps so each video locks strictly to its own saved frame(s)! */
    for (uint32_t i = 0u; i < s_vid_cnt && !s_stopping; ++i) {
        if (s_vid_list[i].epoch == 0u) {
            uint32_t ep = 0u;
            if (fmt_vid_extract_epoch(io, s_vid_list[i].path, &ep))
                s_vid_list[i].epoch = ep;
        }
    }
    for (uint32_t i = 0u; i < s_jpg_cnt && !s_stopping; ++i) {
        if (s_jpg_list[i].epoch == 0u) {
            uint32_t ep = 0u;
            if (fmt_jpg_extract_exif_epoch(io, s_jpg_list[i].path, &ep))
                s_jpg_list[i].epoch = ep;
        }
    }
    rebuild_matched_covers();
    s_vid_drawn_path[0] = '\0';
    s_cov_drawn_path[0] = '\0';
    fmt_set_progress(100u);
    uint32_t pos = 0u;
    ff_strcat(s_last_result, &pos, sizeof(s_last_result), "扫描完成 ");
    ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), s_vid_cnt);
    ff_strcat(s_last_result, &pos, sizeof(s_last_result), "视频 ");
    ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), s_jpg_cnt);
    ff_strcat(s_last_result, &pos, sizeof(s_last_result), "图");
    (void)found_v; (void)found_j;
    if (s_api) s_api->ui_invalidate();
}

#ifdef S5_DIR_ATTR_DIR
#define BATCH_IMG_MAX 128u
typedef struct {
    uint8_t kind; /* 1=HSP, 2=RW2 */
    char    name[16];
} BatchImgItem;

typedef struct {
    BatchImgItem *items;
    uint32_t      cnt;
} BatchImgCtx;

static int cb_enum_dcim_imgs(const S5DirEntry *e, void *ctx) {
    BatchImgCtx *c = (BatchImgCtx *)ctx;
    if (!e || (e->attr & S5_DIR_ATTR_DIR) || c->cnt >= BATCH_IMG_MAX) return 1;
    uint32_t len = ff_strlen(e->name);
    if (len < 5u || len >= 16u) return 1;
    const char *ext = e->name + len - 4u;
    if (ext[0] != '.') return 1;
    uint8_t k = 0u;
    if (ff_streq_ci(ext, ".HSP")) k = 1u;
    else if (ff_streq_ci(ext, ".RW2")) k = 2u;
    if (k != 0u) {
        c->items[c->cnt].kind = k;
        ff_strcpy(c->items[c->cnt].name, e->name, 16u);
        c->cnt++;
    }
    return 1;
}

static int file_exists_io(const FmtIo *io, const char *path) {
    void *h = io->open_r(path);
    if (!h) return 0;
    io->close(h);
    return 1;
}
#endif

__attribute__((noinline))
static void batch_convert_unconverted_imgs(const FmtIo *io) {
#ifndef S5_DIR_ATTR_DIR
    (void)io;
    ff_strcpy(s_last_result, "当前Core不支持目录批量扫描", sizeof(s_last_result));
    return;
#else
    if (!s_api || !s_api->dir_list || !s_api->heap_alloc || !s_api->heap_free) {
        ff_strcpy(s_last_result, "批转失败(无dir_list)", sizeof(s_last_result));
        return;
    }
    BatchImgItem *items = (BatchImgItem *)s_api->heap_alloc(BATCH_IMG_MAX * (uint32_t)sizeof(BatchImgItem), 8u);
    if (!items) {
        ff_strcpy(s_last_result, "批转失败(内存不足)", sizeof(s_last_result));
        return;
    }

    uint32_t total_ok = 0u, total_skip = 0u, total_err = 0u;
    static const char DRVS[2] = { 'A', 'B' };
    for (uint32_t di = 0u; di < 2u && !s_stopping; ++di) {
        char dcim_root[12];
        dcim_root[0] = DRVS[di]; dcim_root[1] = ':'; dcim_root[2] = '\\';
        dcim_root[3] = 'D'; dcim_root[4] = 'C'; dcim_root[5] = 'I'; dcim_root[6] = 'M'; dcim_root[7] = '\0';
        DirDcimCtx dctx;
        ff_memset(&dctx, 0, sizeof(dctx));
        if (s_api->dir_list(dcim_root, cb_find_pana_dir, &dctx) < 0 || !dctx.best_dir[0])
            continue;
        char dir_path[40];
        uint32_t dp = 0u;
        ff_strcat(dir_path, &dp, sizeof(dir_path), dcim_root);
        ff_strcat(dir_path, &dp, sizeof(dir_path), "\\");
        ff_strcat(dir_path, &dp, sizeof(dir_path), dctx.best_dir);

        BatchImgCtx bctx;
        bctx.items = items;
        bctx.cnt   = 0u;
        if (s_api->dir_list(dir_path, cb_enum_dcim_imgs, &bctx) < 0 || bctx.cnt == 0u)
            continue;

        for (uint32_t i = 0u; i < bctx.cnt && !s_stopping; ++i) {
            fmt_set_progress(5u + (i * 90u) / bctx.cnt);
            char src[PATH_CAP], stem[12], odir[32], out1[PATH_CAP], out2[PATH_CAP], actual[PATH_CAP];
            uint32_t sp = 0u;
            ff_strcat(src, &sp, sizeof(src), dir_path);
            ff_strcat(src, &sp, sizeof(src), "\\");
            ff_strcat(src, &sp, sizeof(src), items[i].name);
            path_extract_stem(src, stem, sizeof(stem));

            if (items[i].kind == 1u) {
                path_build_dir(DRVS[di], "HEIC", odir, sizeof(odir));
                path_build_out(DRVS[di], "HEIC", stem, ".HIF",  out1, sizeof(out1));
                path_build_out(DRVS[di], "HEIC", stem, ".HEIC", out2, sizeof(out2));
                if (file_exists_io(io, out1) || file_exists_io(io, out2)) {
                    total_skip++;
                    continue;
                }
                io->mkdir_p(odir);
                const char *p1 = s_hsp_ext_heic ? out2 : out1;
                const char *p2 = s_hsp_ext_heic ? out1 : 0;
                if (fmt_convert_hsp(io, src, p1, p2, actual, sizeof(actual)) == 0) {
                    s_hsp_ok++; total_ok++;
                } else {
                    s_hsp_err++; total_err++;
                }
            } else {
                path_build_dir(DRVS[di], "S5M2", odir, sizeof(odir));
                path_build_out(DRVS[di], "S5M2", stem, ".RW2", out1, sizeof(out1));
                if (file_exists_io(io, out1)) {
                    total_skip++;
                    continue;
                }
                io->mkdir_p(odir);
                make_companion_jpg_path(src, out2, sizeof(out2));
                if (fmt_convert_rw2_s5m2(io, src, out2, out1, s_rw2_use_jpg) == 0) {
                    s_rw2_ok++; total_ok++;
                } else {
                    s_rw2_err++; total_err++;
                }
            }
        }
        break; /* Process primary active SD card */
    }
    s_api->heap_free(items);
    fmt_set_progress(100u);
    uint32_t pos = 0u;
    if (total_ok > 0u || total_err == 0u) {
        ff_strcat(s_last_result, &pos, sizeof(s_last_result), "OK 批转");
        ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), total_ok);
        ff_strcat(s_last_result, &pos, sizeof(s_last_result), " 跳");
        ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), total_skip);
    } else {
        ff_strcat(s_last_result, &pos, sizeof(s_last_result), "批转失败 ");
        ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), total_err);
    }
    if (s_api) s_api->ui_invalidate();
#endif
}

__attribute__((noinline))
static void execute_job(const FmtJob *job) {
    char stem[12], dir[32], out1[PATH_CAP], out2[PATH_CAP], actual[PATH_CAP];
    fmt_refresh_drv_handles();
    if (job->type == JOB_SCAN_SD) {
        fmt_set_progress(2u);
        scan_sd_neighbors(&s_s5_io);
        ff_strcpy(s_hud_done_msg, s_last_result, sizeof(s_hud_done_msg));
        return;
    }
    if (job->type == JOB_BATCH_IMGS) {
        fmt_set_progress(2u);
        batch_convert_unconverted_imgs(&s_s5_io);
        ff_strcpy(s_hud_done_msg, s_last_result, sizeof(s_hud_done_msg));
        return;
    }
    if (job->type == JOB_BATCH_LIVE) {
        fmt_set_progress(2u);
        live_batch_run();
        ff_strcpy(s_hud_done_msg, s_last_result, sizeof(s_hud_done_msg));
        return;
    }

    char drv = (job->drv != 0xFFFFFFFFu) ? drv_handle_to_letter(job->drv) : path_drive_letter(job->src);
    /* Ensure job->src uses the exact resolved drive letter A: or B: */
    char src_path[PATH_CAP], aux_path[PATH_CAP];
    ff_strcpy(src_path, job->src, PATH_CAP);
    if (src_path[0] && src_path[1] == ':') src_path[0] = drv;
    ff_strcpy(aux_path, job->aux, PATH_CAP);
    if (aux_path[0] && aux_path[1] == ':' && job->type == JOB_RW2) aux_path[0] = drv;

    path_extract_stem(src_path, stem, sizeof(stem));
    actual[0] = '\0';
    fmt_set_progress(2u);

    if (job->type == JOB_HSP) {
        path_build_dir(drv, "HEIC", dir, sizeof(dir));
        s_s5_io.mkdir_p(dir);
        if (s_hsp_ext_heic) {
            path_build_out(drv, "HEIC", stem, ".HEIC", out1, sizeof(out1));
            path_build_out(drv, "HEIC", stem, ".HIF",  out2, sizeof(out2));
        } else {
            path_build_out(drv, "HEIC", stem, ".HIF",  out1, sizeof(out1));
            out2[0] = '\0';
        }
        int rc = fmt_convert_hsp(&s_s5_io, src_path, out1, out2[0] ? out2 : 0, actual, sizeof(actual));
        if (rc == 0) {
            s_hsp_ok++;
            uint32_t pos = 0u;
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), "OK ");
            char bn[24]; path_basename(actual, bn, sizeof(bn));
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), bn);
        } else {
            s_hsp_err++;
            uint32_t pos = 0u;
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), "HSP失败 E");
            ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), (uint32_t)(-rc));
        }
    } else if (job->type == JOB_RW2) {
        path_build_dir(drv, "S5M2", dir, sizeof(dir));
        s_s5_io.mkdir_p(dir);
        path_build_out(drv, "S5M2", stem, ".RW2", out1, sizeof(out1));
        int rc = fmt_convert_rw2_s5m2(&s_s5_io, src_path, aux_path, out1, s_rw2_use_jpg);
        if (rc == 0) {
            s_rw2_ok++;
            s_hsp_mode_active = s_last_rw2_was_hsp;
            if (s_last_rw2_was_hsp) {
                ff_strcpy(s_last_result, "OK(HLG RAW易偏暗)", sizeof(s_last_result));
            } else {
                uint32_t pos = 0u;
                ff_strcat(s_last_result, &pos, sizeof(s_last_result), "OK S5M2/");
                char bn[24]; path_basename(out1, bn, sizeof(bn));
                ff_strcat(s_last_result, &pos, sizeof(s_last_result), bn);
            }
        } else {
            s_rw2_err++;
            uint32_t pos = 0u;
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), "RW2失败 E");
            ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), (uint32_t)(-rc));
        }
    } else if (job->type == JOB_LIVE_AUTO || job->type == JOB_LIVE_PAIR || job->type == JOB_LIVE_MANUAL) {
        if (job->type == JOB_LIVE_PAIR && src_path[0] == '\0') {
            uint32_t jpg_ep = 0u;
            int mi = -1;
            if (aux_path[0] && fmt_jpg_extract_exif_epoch(&s_s5_io, aux_path, &jpg_ep))
                mi = pending_match_by_epoch(jpg_ep);
            if (mi < 0) {
                /* Frame does NOT belong to any pending Live Photo clip (e.g. old video or already done!) -> IGNORE! */
                s_job_skipped = 1u;
                ff_strcpy(s_last_result, "已忽略(非待选视频帧)", sizeof(s_last_result));
                return;
            }
            ff_strcpy(src_path, s_pending_vids[mi].path, PATH_CAP);
            char mstem[16];
            ff_strcpy(mstem, s_pending_vids[mi].stem, sizeof(mstem));
            pending_remove_stem(mstem);
        }
        resolve_video_path(&s_s5_io, src_path, PATH_CAP);
        const char *explicit_cov = 0;
        const char *fallback_cov = 0;
        if (job->type == JOB_LIVE_PAIR || (job->type == JOB_LIVE_MANUAL && aux_path[0])) {
            explicit_cov = aux_path;
        } else if (job->type == JOB_LIVE_AUTO && aux_path[0]) {
            /* Plan A snapped 24MP .JPG / 1920x1280 .RW2 preview OR LIVE_COVER_HD_JPG */
            explicit_cov = aux_path;
        } else if (aux_path[0]) {
            fallback_cov = aux_path;
        }
        const char *used_cover = explicit_cov ? explicit_cov : fallback_cov;
        uint32_t seq = live_source_seq(src_path);
        live_journal_save(src_path, used_cover);
        fmt_set_progress(15u);
        s_tm[0] = fmt_tick_ms();
        int cache_ok = vio_cache_load(src_path);
        s_tm[1] = fmt_tick_ms();
        int rc = fmt_convert_video_live(cache_ok ? &s_vio : &s_s5_io, src_path, explicit_cov, fallback_cov,
                                        s_live_platform, seq, actual, sizeof(actual),
                                        s_apple_heic, s_android_heic);
        s_tm[2] = fmt_tick_ms();
        vio_cache_release();
        s_tm[3] = fmt_tick_ms();
        if (s_preempt) {
            /* New capture (video/still write open) started mid-compose: abort this attempt,
             * delete partial outputs, retry after the capture ends (same job re-queued,
             * pending FR1/journal untouched). Do NOT count as a failure. */
            s_preempt = 0u;
            live_cleanup_expected(seq, (uint32_t)s_live_platform, path_drive_letter(src_path));
            if (job->type == JOB_LIVE_PAIR)
                (void)queue_push(JOB_LIVE_PAIR, 0u, 0xFFFFFFFFu, src_path, aux_path);
            s_job_skipped = 1u;
            ff_strcpy(s_last_result, "合成让路（拍摄中），稍后自动继续", sizeof(s_last_result));
            ff_strcpy(s_hud_done_msg, s_last_result, sizeof(s_hud_done_msg));
            return;
        }
        /* Direct-to-LIVE (no LTMP -> LIVE copy): out is already the final name.
         * Journal stays on failure: next boot re-queues and overwrites any partial result. */
        if (rc == 0 && !live_file_ok(actual)) rc = -31;
        if (rc == 0) live_journal_clear();
        fmt_set_progress(100u);
        if (rc == 0) {
            s_live_ok++;
            uint32_t pos = 0u;
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), "OK LIVE/");
            char bn[24]; path_basename(actual, bn, sizeof(bn));
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), bn);
            if (job->type == JOB_LIVE_PAIR && aux_path[0] && s_api->file_unlink &&
                aux_path[2] == '\\' && aux_path[3] == 'L' && aux_path[4] == 'T' &&
                aux_path[5] == 'M' && aux_path[6] == 'P')
                (void)s_api->file_unlink(aux_path);
            dbg_ls_run();
        } else {
            s_live_err++;
            if (rc == -2) {
                ff_strcpy(s_last_result, "无高清封面(请回放存帧)", sizeof(s_last_result));
            } else {
                uint32_t pos = 0u;
                ff_strcat(s_last_result, &pos, sizeof(s_last_result), "实况失败 E");
                ff_strcat_u32(s_last_result, &pos, sizeof(s_last_result), (uint32_t)(-rc));
            }
        }
    }
    ff_strcpy(s_hud_done_msg, s_last_result, sizeof(s_hud_done_msg));
}

/* Schedule preview thumbnail for SINGLE-OWNER EGL-thread decoding (ZERO SD I/O on KeyPoller!) */
static void fmt_schedule_thumb(const char *path, int is_vid) {
    if (!path || !path[0]) return;
    ff_strcpy(s_thumb_want_path, path, PATH_CAP);
    s_thumb_want_vid = is_vid ? 1u : 0u;
    __asm__ volatile("dmb" ::: "memory");
    s_thumb_want_seq++;
    if (s_api && s_hud_id >= 0) (void)s_api->ui_set_hud_visible(s_hud_id, 1);
}

/* Path A: write the read-only display-plane snapshot (captured during recording) to X:\LIVE\YUVPROBE.BIN.
 * Runs ONLY on the Core 1 worker after recording has fully stopped (never touches SD during REC). */
__attribute__((unused))
static void fmt_flush_yuv_probe(const FmtIo *io) {
    char dir[32], path[PATH_CAP];
    path_build_dir(s_yuv_probe_drv, "LIVE", dir, sizeof(dir));
    io->mkdir_p(dir);
    uint32_t p = 0u;
    ff_strcat(path, &p, sizeof(path), dir);
    ff_strcat(path, &p, sizeof(path), "\\YUVPROBE.BIN");
    void *h = io->open_w(path);
    if (!h) return;
    static const uint8_t k_magic[8] = { 'S','5','Y','P','R','B','0','1' };
    (void)(io->write(h, k_magic, 8u) &&
           io->write(h, s_probe_lcd,  sizeof(s_probe_lcd)) &&
           io->write(h, s_probe_hdmi, sizeof(s_probe_hdmi)) &&
           io->write(h, s_probe_evf,  sizeof(s_probe_evf)) &&
           io->write(h, s_probe_ch,   sizeof(s_probe_ch)));
    io->close(h);
}

/* Path A: pure read-only snapshot of the verified DisplayPlaneObj/DisplayChObj .bss state (zero writes, zero MMIO). */
__attribute__((unused))
static void fmt_capture_yuv_probe(void) {
    const volatile uint32_t *lcd  = (const volatile uint32_t *)(uintptr_t)ADDR_DISP_PLANE_LCD;
    const volatile uint32_t *hdmi = (const volatile uint32_t *)(uintptr_t)ADDR_DISP_PLANE_HDMI;
    const volatile uint32_t *evf  = (const volatile uint32_t *)(uintptr_t)ADDR_DISP_PLANE_EVF;
    for (uint32_t i = 0u; i < 28u; ++i) {
        s_probe_lcd[i]  = lcd[i];
        s_probe_hdmi[i] = hdmi[i];
        s_probe_evf[i]  = evf[i];
    }
    for (uint32_t c = 0u; c < 4u; ++c) {
        const volatile uint32_t *ch = (const volatile uint32_t *)(uintptr_t)
            (ADDR_DISP_CH_BASE + c * DISP_CH_STRIDE + 0x1870u);
        for (uint32_t i = 0u; i < 24u; ++i) s_probe_ch[c][i] = ch[i];
    }
}

static void live_auto_key(uint32_t mask, uint32_t hold_ms) {
    fw_soft_key_t fn_soft_key = (fw_soft_key_t)(uintptr_t)FN_SOFT_KEY_INJECT;
    fn_soft_key(mask, 0u);
    if (s_api && s_api->yield_ms) s_api->yield_ms(hold_ms);
    fn_soft_key(mask, 2u);
    if (s_api && s_api->yield_ms) s_api->yield_ms(100u);
}

/* FN_SOFT_KEY_INJECT does not produce a still for the shutter bits (verified
 * on V2.90). Queue the verified Core remote-physical-key path instead; the
 * uiTSK heartbeat dispatches it exactly like `s5_dev.py press shutter:300`. */
static void live_phys_key_click(uint32_t mask, uint32_t hold_ms) {
    int (*remote_press)(uint32_t, uint32_t, uint32_t) =
        (int (*)(uint32_t, uint32_t, uint32_t))(uintptr_t)(VA_KEY_REMOTE_PRESS | 1u);
    (void)remote_press(0u, mask, hold_ms);
}

static int live_auto_wait_screen(uint16_t want, uint32_t timeout_ms) {
    uint32_t waited = 0u;
    while (waited <= timeout_ms) {
        if (*(const volatile uint16_t *)(uintptr_t)ADDR_LV_SCREEN_ID == want) return 1;
        if (!s_api || !s_api->yield_ms) return 0;
        s_api->yield_ms(50u);
        waited += 50u;
    }
    return 0;
}

static int live_auto_wait_stem(uint32_t timeout_ms) {
    uint32_t waited = 0u;
    while (waited <= timeout_ms) {
        if (s_pb_cur_stem[0] && ff_streq_ci(s_pb_cur_stem, s_auto_cover_stem)) return 1;
        if (!s_api || !s_api->yield_ms) return 0;
        s_api->yield_ms(50u);
        waited += 50u;
    }
    return 0;
}

static void live_auto_cover_fail(const char *why) {
    if (s_api && s_api->log_str) s_api->log_str(why);
    /* Half shutter is also the stock "leave Playback" key. */
    live_auto_key(PHYS_BIT_KEY_HALF, 80u);
    if (s_api && s_api->yield_ms) s_api->yield_ms(250u);
    s_auto_cover_armed = 0u;
    s_auto_cover = 0; /* don't repeat a failed auto sequence on every new clip */
    s_pick_stage = 0u;
    if (s_api && s_api->ui_toast)
        s_api->ui_toast("自动取首帧失败，请手动回放保存", 1600u);
    if (s_api) s_api->fw_commit_ui();
}

/* Drive the stock Playback "Save Frame" flow without a user touch:
 * PLAY -> wait for the just-recorded clip -> play -> pause -> rewind to 00:00:00
 * -> save -> Yes -> wait until the native JPG close queues JOB_LIVE_PAIR.
 * The existing JPG-close hook then commits the pair and the worker runs the
 * normal journaled LTMP->LIVE job. This function only runs on the Core 1 worker. */
static void live_auto_cover_run(void) {
    if (!s_auto_cover || !s_live_auto || s_paused) {
        s_auto_cover_armed = 0u;
        return;
    }
    if (s_rec_active || s_rec_any || (*(const volatile uint8_t *)(uintptr_t)ADDR_MOVIE_REC_FLAG) != 0u)
        return;
    if (!s_api || !s_api->yield_ms) {
        s_auto_cover_armed = 0u;
        return;
    }
    if (*(const volatile uint16_t *)(uintptr_t)ADDR_LV_SCREEN_ID != 0x1001u) {
        live_auto_cover_fail("LAF:not_live");
        return;
    }

    /* Let the recorder finish closing/renaming the just-recorded clip. */
    s_api->yield_ms(700u);
    if (s_rec_active) return;
    if (!s_auto_cover || !s_live_auto || s_paused) {
        s_auto_cover_armed = 0u;
        return;
    }

    live_auto_key(PHYS_BIT_KEY_PLAY, 100u);
    if (!live_auto_wait_screen(0x3001u, 3000u)) { live_auto_cover_fail("LAF:no_pb"); return; }
    if (!live_auto_wait_stem(2500u)) { live_auto_cover_fail("LAF:no_stem"); return; }
    if (s_api->log_str) s_api->log_str("LARD:pb");

    /* The HUD arms stage 2 only after the preview is actually decoded and the
     * clip is re-opened. Pressing Play before this gives a 00:00:00/00:00:00
     * player (and the subsequent Pause/Save keys are ignored). */
    for (uint32_t w = 0u; w < 100u && s_pick_stage != 2u; ++w)
        s_api->yield_ms(50u);
    if (s_api->log_str) s_api->log_str("LARD:ready");
    s_api->yield_ms(250u);
    live_auto_key(PHYS_BIT_KEY_UP, 100u);
    if (!live_auto_wait_screen(0x3003u, 2000u)) { live_auto_cover_fail("LAF:no_play"); return; }
    if (s_api->log_str) s_api->log_str("LARD:playing");
    s_api->yield_ms(1000u);
    live_auto_key(PHYS_BIT_KEY_UP, 100u);      /* pause */
    s_api->yield_ms(700u);

    /* While paused, LEFT is frame-by-frame rewind. Holding it long enough lands
     * robustly at the first frame, regardless of the exact pause timestamp. */
    live_auto_key(PHYS_BIT_KEY_LEFT, 4500u);
    s_api->yield_ms(400u);
    live_auto_key(PHYS_BIT_KEY_CENTER, 100u);  /* open "Save this image?" */
    /* The dialog shares screen id 0x502c with the pause overlay, but only
     * appears there after the camera finishes building the save request. */
    if (!live_auto_wait_screen(0x502cu, 7000u)) { live_auto_cover_fail("LAF:no_dialog"); return; }
    s_api->yield_ms(400u);
    live_auto_key(PHYS_BIT_KEY_LEFT, 100u);    /* select Yes (NO is the default) */
    s_api->yield_ms(500u);
    live_auto_key(PHYS_BIT_KEY_CENTER, 100u);  /* confirm */

    for (uint32_t w = 0u; w < 120u; ++w) {
        if (s_q_head != s_q_tail) break;
        s_api->yield_ms(100u);
    }
    if (s_q_head == s_q_tail) {
        live_auto_cover_fail("LAF:no_queue");
        return;
    }
    if (s_api->log_str) s_api->log_str("LARD:queued");

    /* Return the monitor to Live View while the worker builds the pair. */
    s_auto_cover_armed = 0u;
    s_pick_stage = 0u;
    live_auto_key(PHYS_BIT_KEY_HALF, 80u);
    s_api->yield_ms(300u);
    if (s_api) s_api->fw_commit_ui();
}

/* Fast path: the REC key is temporarily consumed in LiveView. We take one
 * native still (JPG when the image quality saves one, otherwise RW2 preview),
 * then inject REC to start the normal 3 s recording. The still becomes the
 * cover, so no Playback/UI round-trip is needed. */
static int liveph_rec_key_action(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (!ev || !(ev->ev_flags & S5_KEY_EV_PRESS)) return S5_KEY_PASS;
    if (!s_live_auto || !s_auto_cover) return S5_KEY_PASS;
    if (s_live_pre_inject_rec) return S5_KEY_PASS;
    if (s_live_rec_bypass_until &&
        (int32_t)(fmt_tick_ms() - s_live_rec_bypass_until) < 0)
        return S5_KEY_PASS;
    if (s_rec_active || s_rec_any || (*(const volatile uint8_t *)(uintptr_t)ADDR_MOVIE_REC_FLAG) != 0u)
        return S5_KEY_PASS; /* let the stock REC key stop an active clip */
    if (s_live_pre_rec_req || s_live_pre_still_wait || s_live_pre_cover_ready)
        return S5_KEY_CONSUME;
    /* 立即合成 = 后台自动合成，可被新拍摄抢占：合成中仍可直接再按 REC 拍下一条 */
    if (s_live_bg) return S5_KEY_PASS;
    if (s_busy || s_q_head != s_q_tail) {
        if (s_api && s_api->ui_toast) s_api->ui_toast("后台处理中，请稍后再拍", 1600u);
        return S5_KEY_CONSUME;
    }
    /* Headless: no pre-shot. Pass REC through so the stock handler starts the
     * 3 s clip directly; its frame 0 becomes the cover after recording stops. */
    return S5_KEY_PASS;
}

static void live_pre_rec_run(void) {
    s_live_pre_rec_req = 0u;
    if (!s_live_auto || !s_auto_cover || s_paused || s_rec_active) return;
    s_live_pre_jpg_ready = 0u;
    s_live_pre_rw2_ready = 0u;
    s_live_pre_jpg_path[0] = '\0';
    s_live_pre_rw2_path[0] = '\0';
    uint32_t ev0 = s_still_event;
    __asm__ volatile("dmb" ::: "memory");
    s_live_pre_still_wait = 1u;

    /* Queue the shutter from the UI thread (the HUD render callback), not
     * from this Core-1 worker. Cross-core queue enqueue from here was not
     * delivered by the uiTSK heartbeat on V2.90. */
    s_live_hud_shutter_req = 1u;
    if (s_api) s_api->fw_commit_ui();
    for (uint32_t w = 0u; w < 60u && s_still_event == ev0 && !s_stopping; ++w)
        s_api->yield_ms(100u);
    s_live_hud_shutter_req = 0u;

    if (s_still_event != ev0) {
        /* RAW+FINE produces two closes; let the JPG companion arrive if present. */
        for (uint32_t w = 0u; w < 18u && !s_live_pre_jpg_ready && !s_stopping; ++w)
            s_api->yield_ms(50u);
    }
    s_live_pre_still_wait = 0u;
    __asm__ volatile("dmb" ::: "memory");

    if (s_live_pre_jpg_ready) {
        ff_strcpy(s_live_pre_cover_path, s_live_pre_jpg_path, PATH_CAP);
        s_live_pre_cover_ready = 1u;
    } else if (s_live_pre_rw2_ready) {
        ff_strcpy(s_live_pre_cover_path, s_live_pre_rw2_path, PATH_CAP);
        s_live_pre_cover_ready = 1u;
    } else {
        s_live_pre_cover_path[0] = '\0';
        s_live_pre_cover_ready = 0u;
    }

    if (!s_live_pre_cover_ready) {
        if (s_api && s_api->ui_toast)
            s_api->ui_toast("静帧失败，已录视频可手动回放存帧", 1800u);
    }

    /* Bypass our own REC action for this injected start; the stock handler
     * receives the real press and starts the 3 s recording. */
    s_live_pre_inject_rec = 1u;
    __asm__ volatile("dmb" ::: "memory");
    live_auto_key(PHYS_BIT_KEY_MOVIE, 100u);

    for (uint32_t w = 0u; w < 40u && !s_rec_active && !s_stopping; ++w)
        s_api->yield_ms(50u);
    s_live_pre_inject_rec = 0u;
    if (!s_rec_active) {
        s_live_pre_cover_ready = 0u;
        s_live_pre_cover_path[0] = '\0';
        if (s_api && s_api->ui_toast) s_api->ui_toast("实况录制未启动", 1600u);
    }
}

static void fmt_worker_entry(uint32_t exinf) {
    (void)exinf;
    rtos_tslp_tsk_t fn_tslp = (rtos_tslp_tsk_t)(uintptr_t)FN_TSLP_TSK;
    for (;;) {
        if (s_stopping) break;
        /* Deferred jump to Playback after closing Luminol menu cleanly */
        if (s_jump_pb_pending) {
            s_jump_pb_pending = 0u;
            if (s_api && s_api->yield_ms) s_api->yield_ms(180u);
            fw_soft_key_t fn_soft_key = (fw_soft_key_t)(uintptr_t)FN_SOFT_KEY_INJECT;
            fn_soft_key(PHYS_BIT_KEY_PLAY, 0u);
            if (s_api && s_api->yield_ms) s_api->yield_ms(60u);
            fn_soft_key(PHYS_BIT_KEY_PLAY, 2u);
            continue;
        }
        /* Yield cleanly while a video is actively recording (zero SD contention with the VCL recorder!) */
        if (s_rec_active || s_rec_any || (*(const volatile uint8_t *)(uintptr_t)ADDR_MOVIE_REC_FLAG) != 0u) {
            if (s_api) s_api->fw_commit_ui();
            (void)fn_tslp(200);
            continue;
        }
        if (s_live_pre_rec_req && s_q_head == s_q_tail && !s_busy) {
            live_pre_rec_run();
            continue;
        }
        if (s_hd_pending && s_q_head == s_q_tail && !s_busy) {
            s_hd_pending = 0u;
            s_busy = 1u;
            hd_defer_save();   /* ALWAYS persist 6.14MB frame + pending item (both modes) */
            s_autodrain_fail = 0u;   /* new capture -> allow auto-drain attempts again */
            s_busy = 0u;
            continue;
        }
        /* 立即合成 = 后台尽快合成：空闲（无录像/拍照）时自动取 pending 队列的下一项。
         * 用户随时可以再拍（REC 放行，record_open_fd 会置 s_preempt 让当前合成让路）。 */
        if (!s_live_defer && s_auto_cover && !s_paused && !s_busy &&
            s_q_head == s_q_tail && !s_hd_pending && s_autodrain_fail < 3u &&
            !(s_rec_active || s_rec_any || (*(const volatile uint8_t *)(uintptr_t)ADDR_MOVIE_REC_FLAG) != 0u) &&
            live_pend_any()) {
            int started;
            s_preempt = 0u;
            s_live_bg = 1u;
            s_busy = 1u;
            started = live_pend_start_first();
            s_busy = 0u;
            if (started) s_autodrain_fail = 0u;
            else { s_autodrain_fail++; s_api->yield_ms(1000u); }
            continue;
        }
        if (s_auto_cover_armed && s_q_head == s_q_tail && !s_busy) {
            live_auto_cover_run();
            continue;
        }
        if (s_q_head == s_q_tail) {
            (void)fn_tslp(250);
            continue;
        }
        FmtJob job = s_jobs[s_q_head];
        __asm__ volatile("dmb" ::: "memory");
        s_q_head = (s_q_head + 1u) & (JOB_QUEUE_CAP - 1u);
        if (job.type == JOB_LIVE_PAIR && s_auto_cover && !s_live_defer) s_live_bg = 1u;

        /* Invalidate thumbnail preview before touching shared s_big_buf workspace! */
        s_thumb_ready     = 0u;
        s_thumb_failed    = 0u;
        s_thumb_drawn_seq = 0u;
        s_job_skipped     = 0u;
        s_hud_done_active = 0u;
        s_cur_job_type    = job.type;
        s_prog_pct        = 0u;
        s_busy            = 1u;
        __asm__ volatile("dmb" ::: "memory");
        if (s_api) {
            s_api->ui_toast(0, 0); /* Clear any stale toast so bottom progress bar is clean! */
            if (s_hud_id >= 0) (void)s_api->ui_set_hud_visible(s_hud_id, 1);
            s_api->fw_commit_ui();
        }

        /* Minimal tailored settle delay for auto-triggered jobs (0ms for ALL manual jobs & SD scan!) */
        if (s_api && !job.is_manual && job.type != JOB_SCAN_SD && job.type != JOB_LIVE_MANUAL) {
            uint32_t ticks = 2u; /* Auto HSP: 200ms (file already closed!) */
            if (job.type == JOB_RW2) ticks = 5u; /* Auto RW2: 500ms for companion JPG close */
            else if (job.type == JOB_LIVE_AUTO || job.type == JOB_LIVE_PAIR) ticks = 8u; /* 800ms for .mdt rename */
            for (uint32_t w = 0u; w < ticks && !s_stopping; ++w)
                s_api->yield_ms(100u);
        }
        if (!s_stopping)
            execute_job(&job);

        s_busy         = 0u;
        s_cur_job_type = 0u;
        s_live_bg      = 0u;

        /* Wall-clock 3.0s emerald/red completion banner (skipped cleanly if frame was from a non-pending old video!) */
        if (!s_stopping && s_q_head == s_q_tail && !s_job_skipped) {
            s_hud_done_active = 1u;
            if (s_api) {
                s_api->ui_toast(0, 0);
                s_api->fw_commit_ui();
            }
            for (uint32_t w = 0u; w < 30u && !s_stopping && s_q_head == s_q_tail; ++w) {
                if (s_api) s_api->yield_ms(100u);
            }
            if (s_q_head == s_q_tail) {
                s_hud_done_active = 0u;
                int keep_pick = (s_pending_cnt > 0u && s_live_auto && s_live_cover == LIVE_COVER_PICK_FRAME);
                int in_live_ws = (s_api && s_api->ui_is_open() &&
                                  s_live_page_tick != 0u && (fmt_tick_ms() - s_live_page_tick) <= 900u);
                if (s_api) {
                    if (s_hud_id >= 0 && !keep_pick && !in_live_ws && !s_rec_active)
                        (void)s_api->ui_set_hud_visible(s_hud_id, 0);
                    if (in_live_ws) {
                        s_thumb_want_seq++; /* Trigger fresh single-owner EGL decode after s_big_buf freed */
                        s_api->ui_invalidate();
                    }
                    s_api->fw_commit_ui();
                }
            }
        } else if (s_job_skipped && s_api) {
            s_api->fw_commit_ui();
        }
    }
    s_worker_exited = 1u;
}

static volatile uint8_t s_worker_init_done = 0u;

/* Always called on safe Core 0 UI thread (NEVER inside FS/recording hooks!) */
static void fmt_ensure_worker(void) {
    s_wd_n++;
    if (s_worker_init_done) return;

    /* Plant 64-byte stack-bottom canary */
    for (uint32_t i = 0u; i < 16u; ++i)
        s_worker_stk[i] = WORKER_CANARY;

    uint32_t max_tid = *(const volatile uint32_t *)(uintptr_t)ADDR_RTOS_MAX_TID;
    s_wd_max = max_tid;
    if (max_tid < 16u || max_tid > 2048u) {
        s_worker_init_done = 1u; /* Skip in single-core mock/QEMU */
        return;
    }
    /* A hot reload can briefly leave all task IDs dormant; retry the TID scan
     * from the HUD tick instead of latching a permanently missing worker. */
    static uint32_t s_worker_try_tick = 0u;
    uint32_t now_tick = fmt_tick_ms();
    if (s_worker_try_tick && (now_tick - s_worker_try_tick) < 300u) return;
    s_worker_try_tick = now_tick;
    s_wd_gate++;
    const volatile uint32_t *tcb_tbl = (const volatile uint32_t *)(uintptr_t)ADDR_RTOS_TCB_TBL;

    int32_t free_tid = -1;
    for (int32_t tid = (int32_t)max_tid; tid >= 16; --tid) {
        if (tcb_tbl[tid - 1] == 0u) {
            free_tid = tid;
            break;
        }
    }
    s_wd_tid = (uint32_t)free_tid;
    if (free_tid < 0) {
        /* tcb_tbl entries are NEVER zeroed after a task exits; they still point at a
         * dormant TCB. Reuse one created for THIS worker (same stack + plugin entry):
         * the same trick s5_smp_pool.h uses after dram_sleep / same-address reload. */
        for (int32_t tid = (int32_t)max_tid; tid >= 16; --tid) {
            uint32_t tva = (uint32_t)(uintptr_t)tcb_tbl[tid - 1];
            if (tva < 0x06000000u || tva >= 0x40000000u || (tva & 3u)) continue;
            const volatile uint32_t *tcb = (const volatile uint32_t *)(uintptr_t)tva;
            uint32_t tskstat = tcb[0xECu / 4u];
            uint32_t tx_st   = tcb[0x30u / 4u];
            uint32_t tx_susp = tcb[0x38u / 4u];
            if (tskstat != 0x10u || tx_susp != 0u) continue;
            if (!(tx_st == 1u || tx_st == 2u || tx_st == 3u)) continue;
            if (tcb[0x14u / 4u] != (uint32_t)sizeof(s_worker_stk)) continue;
            {
                uint32_t ent = tcb[0xD8u / 4u] & ~1u;
                if (ent < 0x07100000u || ent >= 0x07200000u) continue;
                uint32_t stk = tcb[0x0Cu / 4u];
                if (stk < 0x07100000u || stk >= 0x07200000u) continue;
            }
            /* bss layout shifts between builds: re-target the dormant TCB to THIS
             * build's fmt_worker_entry and s_worker_stk before restarting it. */
            {
                volatile uint32_t *wt = (volatile uint32_t *)(uintptr_t)tva;
                wt[0xD8u / 4u] = ((uint32_t)(uintptr_t)fmt_worker_entry) | 1u;
                wt[0x0Cu / 4u] = (uint32_t)(uintptr_t)s_worker_stk;
                wt[0x14u / 4u] = (uint32_t)sizeof(s_worker_stk);
            }
            s_wd_reuse = (uint32_t)tid;
            s_worker_exited = 0u;
            if (((rtos_sta_tsk_t)(uintptr_t)FN_STA_TSK)(tid, 0u) == 0) {
                s_worker_tid = tid;
                s_worker_init_done = 1u;
            }
            return;
        }
        return;
    }

    S5Ctsk ctsk;
    ctsk.tskatr  = 0u;
    ctsk.exinf   = 0u;
    ctsk.task    = (void *)(uintptr_t)fmt_worker_entry;
    ctsk.itskpri = 130u; /* Elevated background priority: faster SDMMC/CPU throughput without impacting UI/AF */
    ctsk.stksz   = sizeof(s_worker_stk);
    ctsk.stk     = s_worker_stk;

    s_wd_cre = (uint32_t)((rtos_cre_tsk_t)(uintptr_t)FN_CRE_TSK)(free_tid, &ctsk);
    if (s_wd_cre != 0u)
        return;
    s_wd_aff = (uint32_t)((rtos_set_aff_t)(uintptr_t)FN_SET_TSK_AFFINITY)(free_tid, 1u << 1);
    if (s_wd_aff != 0u)
        return;
    s_wd_sta = (uint32_t)((rtos_sta_tsk_t)(uintptr_t)FN_STA_TSK)(free_tid, 0u);
    if (s_wd_sta == 0u) {
        s_worker_tid = free_tid;
        s_worker_init_done = 1u;
    }
}

/* Native VCL movie max-duration BL callsite hook @ 0x068263CE (BL 0x068261BC):
 *   Returns 3 seconds directly to the camera's own hardware movie recorder when s_live_auto is ON!
 *   Zero conflict with v_patch.c (which patches 0x068261B6 inside 0x06826102). */
static uint32_t hook_rec_limit(void) {
    if (!s_stopping && s_live_auto && !s_paused)
        return 3u;
    return s_next_rec_limit ? s_next_rec_limit() : 0u;
}

/* Chained LiveView physical key dispatcher hook @ 0x0663FE34 (phys_dispatch_alt):
 *   Instant shutter half/full press detection -> auto-hides LiveView progress HUD while shooting!
 *   (V0.9.6: the 1-2s "snap photo then record" interception was removed; REC now starts instantly.) */
static void fmt_hook_phys_alt(const uint32_t *pkt) {
    if (!s_stopping && pkt) {
        int ui_open = (s_api && s_api->ui_is_open()) ? 1 : 0;
        if (s_api && !ui_open && (s_busy || queue_count() > 0u || s_hud_done_active)) {
            uint16_t sh = *(const volatile uint16_t *)(uintptr_t)ADDR_SHUTTER_STATE;
            if ((sh & 0x0101u) != 0u || (pkt[1] & PHYS_BIT_SHUTTER_ANY) != 0u) {
                uint32_t prev = s_shutter_hide_ticks;
                s_shutter_hide_ticks = 8u; /* ~2s grace after shutter release */
                if (prev == 0u) s_api->fw_commit_ui();
            }
        }
    }
    if (s_next_phys_alt) s_next_phys_alt(pkt);
}

static void fmt_hook_power_off(void) {
    s_stopping        = 1u;
    s_abort_flag      = 1u;
    s_rec_active      = 0u;
    for (uint32_t i = 0u; i < 60u && s_busy; ++i) {
        if (s_api) s_api->yield_ms(50u);
    }
    if (s_api) {
        if (s_id_phys_alt  != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_id_phys_alt);  s_id_phys_alt  = S5_HOOK_INVALID_ID; }
        if (s_id_rec_limit != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_id_rec_limit); s_id_rec_limit = S5_HOOK_INVALID_ID; }
        if (s_id_open1     != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_id_open1);     s_id_open1     = S5_HOOK_INVALID_ID; }
        if (s_id_open2     != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_id_open2);     s_id_open2     = S5_HOOK_INVALID_ID; }
        if (s_id_close     != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_id_close);     s_id_close     = S5_HOOK_INVALID_ID; }
        if (s_id_svg       != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_id_svg);       s_id_svg       = S5_HOOK_INVALID_ID; }
    }
    if (s_next_pwr) s_next_pwr();
}

/* Helper: Render compact left-edge vertical progress HUD (0% overlap with top icons, mic button, or bottom bar!)
 *   - Top percentage pill (x=6, y=108; hidden when pct == 0xFFFFFFFFu for guidance pills)
 *   - Compact vertical bar along far left edge (x=18, y=138..410, h=272 — well above bottom-left mic icon!)
 *   - Vertical stacked label right beside bar (x=34, 1 token per line) */
static void fmt_draw_vert_hud(
    uint32_t pct, uint32_t rim_col, uint32_t fill_col,
    const char *const *rows, uint32_t nrows, uint32_t qcnt
) {
    int show_pct = (pct != 0xFFFFFFFFu);
    uint32_t fill_pct = show_pct ? ((pct > 100u) ? 100u : pct) : 100u;

    /* 1. Top percentage badge (y=108..132) */
    if (show_pct) {
        char pbuf[12];
        uint32_t pp = 0u;
        ff_strcat_u32(pbuf, &pp, sizeof(pbuf), fill_pct);
        ff_strcat(pbuf, &pp, sizeof(pbuf), "%");
        int32_t ptw = s_api->gfx_measure_text(1u, pbuf);
        int32_t pw  = ptw + 14;
        if (pw < 44) pw = 44;
        s_api->gfx_fill_rrect(6, 108, pw, 24, 6, 0x101218DCu);
        s_api->gfx_draw_text(6 + (pw - ptw) / 2, 110, 1u, S5_UI_COL_WHITE, pbuf);
    }

    /* 2. Far-left compact vertical bar track & bottom-up fill (x=18, y=138..410, h=272) */
    const int32_t bx = 18, by = 138, bw = 10, bh = 272;
    s_api->gfx_fill_rrect(bx - 1, by - 1, bw + 2, bh + 2, 6, rim_col);
    s_api->gfx_fill_rrect(bx,     by,     bw,     bh,     5, 0x181014DCu);
    int32_t fh = (int32_t)((272u * fill_pct) / 100u);
    if (fill_pct > 0u && fh < 10) fh = 10;
    if (fh >= 10) {
        s_api->gfx_fill_rrect(bx, by + (bh - fh), bw, fh, 5, fill_col);
    }

    /* 3. Vertical stacked task label beside bar (1 char/token per row, vertically centered) */
    if (rows && nrows > 0u) {
        const int32_t row_h = 26;
        int32_t total_h = (int32_t)nrows * row_h;
        int32_t ly = by + (bh - total_h) / 2;
        int32_t max_w = 22;
        for (uint32_t i = 0u; i < nrows; ++i) {
            int32_t rw = s_api->gfx_measure_text(1u, rows[i]);
            if (rw > max_w) max_w = rw;
        }
        int32_t box_w = max_w + 10;
        s_api->gfx_fill_rrect(bx + bw + 6, ly - 5, box_w, total_h + 10, 7, 0x101218C8u);
        for (uint32_t i = 0u; i < nrows; ++i) {
            int32_t rw = s_api->gfx_measure_text(1u, rows[i]);
            s_api->gfx_draw_text(bx + bw + 6 + (box_w - rw) / 2, ly + (int32_t)i * row_h,
                                 1u, S5_UI_COL_WHITE, rows[i]);
        }
    }

    /* 4. Optional queue counter badge below bar (y=416..438, well above bottom-left mic icon!) */
    if (qcnt > 0u) {
        char qbuf[12];
        uint32_t qp = 0u;
        ff_strcat(qbuf, &qp, sizeof(qbuf), "+");
        ff_strcat_u32(qbuf, &qp, sizeof(qbuf), qcnt);
        int32_t qtw = s_api->gfx_measure_text(1u, qbuf);
        int32_t qw  = qtw + 14;
        if (qw < 36) qw = 36;
        s_api->gfx_fill_rrect(6, 416, qw, 22, 6, 0x101218DCu);
        s_api->gfx_draw_text(6 + (qw - qtw) / 2, 417, 1u, S5_UI_COL_WHITE, qbuf);
    }
}

/* ---- Left-Edge Vertical Progress HUD + Plan A HD Snap + 3s Live Recording Limiter + EGL Preview ---- */
static void fmt_hud_render(void *ctx, int32_t surf_w, int32_t surf_h) {
    (void)ctx; (void)surf_w; (void)surf_h;
    if (!s_api || s_stopping) return;

    /* Lazily spawn Core 1 worker on safe Core 0 UI thread if any auto/queued job exists */
    if (!s_worker_init_done &&
        (s_hsp_auto || s_rw2_auto || s_live_auto || s_rec_active || s_q_head != s_q_tail))
        fmt_ensure_worker();

    int ui_open     = s_api->ui_is_open();
    int on_live_tab = (s_live_rendered_frame != 0u);
    s_live_rendered_frame = 0u;

    /* 0B. Live Photo 3.00-second recording limiter & banner (TRUE 1ms hardware tick 0x08AB6394 — EGL-FPS independent!) */
    if (s_rec_active && !ui_open) {
        uint32_t elapsed_ms = fmt_elapsed_ms_since(s_rec_start_tick, s_rec_start_sec);

        /* Layer 1 (0x068263CE returning 3s) stops natively at 3.00s;
         * Layer 2/3/4 watchdogs fire official async Queue 0x116 CMD_MOVIE_REC_STOP -> full stop -> soft KEY_MOVIE! */
        if (s_rec_stop_phase == 0u && elapsed_ms >= 3100u) {
            ((fw_void_fn_t)(uintptr_t)FN_MOVIE_REC_STOP)(); /* Async Queue 0x116 CMD_MOVIE_REC_STOP (0xF0040005) */
            s_rec_stop_phase = 1u;
        } else if (s_rec_stop_phase == 1u && elapsed_ms >= 3700u) {
            ((fw_void_fn_t)(uintptr_t)FN_MOVIE_REC_STOP_FULL)(); /* Full clean UI/audio/VCL stop wrapper */
            s_rec_stop_phase = 2u;
        } else if (s_rec_stop_phase == 2u && elapsed_ms >= 4300u) {
            fw_soft_key_t fn_soft_key = (fw_soft_key_t)(uintptr_t)FN_SOFT_KEY_INJECT;
            s_live_rec_bypass_until = fmt_tick_ms() + 800u;
            fn_soft_key(PHYS_BIT_KEY_MOVIE, 0u);
            fn_soft_key(PHYS_BIT_KEY_MOVIE, 2u);
            s_rec_stop_phase = 3u;
        } else if (elapsed_ms >= 8000u) {
            s_rec_active     = 0u;
            s_rec_stop_phase = 0u;
            s_rec_fd         = 0u;
        }

        char rmsg[96];
        uint32_t rp = 0u;
        ff_strcat(rmsg, &rp, sizeof(rmsg), "当前处于实况照片拍摄模式，拍摄限制时长3秒");
        if (s_rec_stop_phase == 0u && elapsed_ms < 3000u) {
            uint32_t rem_s = (3000u - elapsed_ms + 999u) / 1000u;
            if (rem_s < 1u) rem_s = 1u;
            if (rem_s > 3u) rem_s = 3u;
            ff_strcat(rmsg, &rp, sizeof(rmsg), " (");
            ff_strcat_u32(rmsg, &rp, sizeof(rmsg), rem_s);
            ff_strcat(rmsg, &rp, sizeof(rmsg), "s)");
        } else {
            ff_strcat(rmsg, &rp, sizeof(rmsg), " (停止中)");
        }
        int32_t tw = s_api->gfx_measure_text(1u, rmsg);
        int32_t bw = tw + 44;
        if (bw < 460) bw = 460;
        if (bw > 880) bw = 880;
        int32_t bx = (960 - bw) / 2;
        /* Placed cleanly at y=96..130, completely below the DC-S5 top status icon row (0..76px)! */
        s_api->gfx_fill_rrect(bx - 1, 95, bw + 2, 36, 18, 0xFCA5A5CCu);
        s_api->gfx_fill_rrect(bx,     96, bw,     34, 17, 0xDC2626E8u);
        s_api->gfx_draw_text(bx + (bw - tw) / 2, 101, 1u, S5_UI_COL_WHITE, rmsg);
        return;
    }

    uint32_t qcnt = queue_count();
    uint32_t busy = s_busy;
    if (s_play_warn_ticks > 0u) s_play_warn_ticks--;

    /* 1. LiveView shutter auto-hide: half/full shutter immediately clears bottom HUD so consecutive shooting is unobstructed! */
    if (!ui_open) {
        uint16_t sh = *(const volatile uint16_t *)(uintptr_t)ADDR_SHUTTER_STATE;
        if ((sh & 0x0101u) != 0u) {
            s_shutter_hide_ticks = 8u;
        }
        if (s_shutter_hide_ticks > 0u) {
            s_shutter_hide_ticks--;
            return;
        }
    } else {
        s_shutter_hide_ticks = 0u;
    }

    if (!busy && qcnt == 0u) {
        if (s_hud_done_active) {
            /* Left-edge completion indicator: Green = OK (扫描完成 / 转换完成), Red = Failed (扫描失败 / 合成失败)! */
            static const char *const DONE_ROWS[4]      = { "转", "换", "完", "成" };
            static const char *const SCAN_DONE_ROWS[4] = { "扫", "描", "完", "成" };
            static const char *const SCAN_FAIL_ROWS[4] = { "扫", "描", "失", "败" };
            static const char *const FAIL_ROWS[4]      = { "合", "成", "失", "败" };
            int is_scan_ok   = (s_hud_done_msg[0] == (char)0xE6 && s_hud_done_msg[1] == (char)0x89); /* "扫" */
            int is_scan_fail = (s_hud_done_msg[0] == (char)0xE8 && s_hud_done_msg[1] == (char)0xAF); /* "请" */
            int is_ok        = (s_hud_done_msg[0] == 'O' && s_hud_done_msg[1] == 'K') || is_scan_ok;
            const char *const *drows = is_scan_ok ? SCAN_DONE_ROWS
                                     : (is_scan_fail ? SCAN_FAIL_ROWS : (is_ok ? DONE_ROWS : FAIL_ROWS));
            fmt_draw_vert_hud(100u,
                              is_ok ? 0x4ADE80EEu : 0xFCA5A5EEu,
                              is_ok ? 0x16A34AFFu : 0xEF4444FFu,
                              drows, 4u, 0u);
            return;
        }
        if (s_pending_cnt > 0u && s_live_auto && s_live_cover == LIVE_COVER_PICK_FRAME && !ui_open) {
            /* 3-stage concise left-edge guidance + wrong-clip warning (zero overlap with camera controls!):
             *   Stage 0 (LiveView)                : 请按回放键
             *   Stage 1 (Playback, pending clip)  : 请按播放键
             *   Stage 2 (Playing pending clip)    : 选帧后保存
             *   Wrong clip/photo in Playback      : 切回待选段 (orange alert!) */
            static const char *const HINT_PB[5]    = { "请", "按", "回", "放", "键" };
            static const char *const HINT_PLAY[5]  = { "请", "按", "播", "放", "键" };
            static const char *const HINT_SAVE[5]  = { "选", "帧", "后", "保", "存" };
            static const char *const HINT_WRONG[5] = { "切", "回", "待", "选", "段" };
            uint32_t extra_cnt = (s_pending_cnt > 1u) ? (s_pending_cnt - 1u) : 0u;
            uint8_t disp_mode = *(const volatile uint8_t *)(uintptr_t)ADDR_LV_DISP_MODE;
            if (disp_mode != 2u) {
                s_pick_stage    = 0u;
                s_pb_cur_is_vid = 0u;
                fmt_draw_vert_hud(0xFFFFFFFFu, 0x93C5FDCCu, 0x2563EBFFu, HINT_PB, 5u, extra_cnt);
            } else {
                if (s_pick_stage == 0u) {
                    s_pick_stage   = 1u;
                    s_pick_pb_tick = fmt_tick_ms();
                }
                int has_pb_probe   = (s_pb_cur_stem[0] != '\0' || !s_pb_cur_is_vid);
                int cur_is_pending = (s_pb_cur_is_vid && s_pb_cur_stem[0] &&
                                      pending_find_stem(s_pb_cur_stem) >= 0);
                if (has_pb_probe && s_pb_cur_stem[0] != '\0' && !cur_is_pending) {
                    fmt_draw_vert_hud(0xFFFFFFFFu, 0xFDBA74EEu, 0xF97316FFu, HINT_WRONG, 5u, extra_cnt);
                } else if (s_pick_stage == 1u) {
                    fmt_draw_vert_hud(0xFFFFFFFFu, 0x93C5FDCCu, 0x2563EBFFu, HINT_PLAY, 5u, extra_cnt);
                } else {
                    fmt_draw_vert_hud(0xFFFFFFFFu, 0x6EE7B7CCu, 0x059669FFu, HINT_SAVE, 5u, extra_cnt);
                }
            }
            return;
        }
        /* Live Workshop Dual Side-by-Side 208x136 Preview Cards in empty area below Row 4 (0ms ghosting on tab switch!) */
        if (ui_open && on_live_tab && s_vid_cnt > 0u) {
            /* Lazily allocate dual 208x136 RGBA buffers from 16 MiB managed DRAM heap (0 B .bss!) */
#ifdef S5_DIR_ATTR_DIR
            if (!s_vid_rgba && s_api && s_api->heap_alloc)
                s_vid_rgba = (uint32_t *)s_api->heap_alloc(THUMB_RGBA_BYTES, 128u);
            if (!s_cov_rgba && s_api && s_api->heap_alloc)
                s_cov_rgba = (uint32_t *)s_api->heap_alloc(THUMB_RGBA_BYTES, 128u);
#endif
            uint32_t vi = (s_vid_sel >= 0 && (uint32_t)s_vid_sel < s_vid_cnt) ? (uint32_t)s_vid_sel : 0u;
            const char *vpath = s_vid_list[vi].path;
            const char *vname = s_vid_list[vi].name;

            /* Decode selected video preview once when path changes */
            if (s_vid_rgba && vpath[0] && !ff_streq_ci(vpath, s_vid_drawn_path)) {
                ff_strcpy(s_vid_drawn_path, vpath, PATH_CAP);
                s_vid_thumb_ok = fmt_decode_preview_thumb(&s_s5_io, vpath, 1, s_vid_rgba) ? 1u : 0u;
            }

            /* Decode matched cover preview once when path changes */
            const char *cpath = 0;
            const char *cname = 0;
            if (s_match_cnt > 0u) {
                uint32_t mi = (s_jpg_sel >= 0 && (uint32_t)s_jpg_sel < s_match_cnt) ? (uint32_t)s_jpg_sel : 0u;
                uint8_t ji  = s_match_jpgs[mi];
                cpath = s_jpg_list[ji].path;
                cname = s_jpg_list[ji].name;
                if (s_cov_rgba && cpath[0] && !ff_streq_ci(cpath, s_cov_drawn_path)) {
                    ff_strcpy(s_cov_drawn_path, cpath, PATH_CAP);
                    s_cov_thumb_ok = fmt_decode_preview_thumb(&s_s5_io, cpath, 0, s_cov_rgba) ? 1u : 0u;
                }
            } else {
                s_cov_drawn_path[0] = '\0';
                s_cov_thumb_ok      = 0u;
            }

            int32_t sh = (surf_h > 0) ? surf_h : 640;

            /* Left Card: Video Preview (x=342, y=462, w=286, h=168) */
            s_api->gfx_fill_rrect(342, 462, 286, 168, 8, 0xFFFFFF30u);
            s_api->gfx_fill_rrect(343, 463, 284, 166, 7, 0x101218F4u);
            s_api->gfx_fill_rrect(351, 471,   4,  14, 2, 0xF5B82EFFu);
            s_api->gfx_draw_text(360, 466, 1u, S5_UI_COL_WHITE, "视频预览");
            if (vname && vname[0]) {
                int32_t nw = s_api->gfx_measure_text(1u, vname);
                s_api->gfx_draw_text(618 - nw, 466, 1u, S5_UI_COL_MUTED, vname);
            }
            if (s_vid_rgba && s_vid_thumb_ok) {
                fmt_draw_rgba8888(381, 490, (int32_t)THUMB_W, (int32_t)THUMB_H, sh, s_vid_rgba);
            } else {
                s_api->gfx_fill_rrect(354, 490, 262, 136, 5, 0x262B36FFu);
                int32_t tw = s_api->gfx_measure_text(1u, "无内嵌预览");
                s_api->gfx_draw_text(354 + (262 - tw) / 2, 548, 1u, S5_UI_COL_MUTED, "无内嵌预览");
            }

            /* Right Card: Matched Cover Preview (x=638, y=462, w=286, h=168) */
            s_api->gfx_fill_rrect(638, 462, 286, 168, 8, 0xFFFFFF30u);
            s_api->gfx_fill_rrect(639, 463, 284, 166, 7, 0x101218F4u);
            s_api->gfx_fill_rrect(647, 471,   4,  14, 2, (s_match_cnt > 0u) ? 0x34D399FFu : 0x6B7280FFu);
            s_api->gfx_draw_text(656, 466, 1u, S5_UI_COL_WHITE, "封面预览");
            if (cname && cname[0]) {
                int32_t nw = s_api->gfx_measure_text(1u, cname);
                s_api->gfx_draw_text(914 - nw, 466, 1u, S5_UI_COL_MUTED, cname);
            }
            if (s_match_cnt > 0u && s_cov_rgba && s_cov_thumb_ok) {
                fmt_draw_rgba8888(677, 490, (int32_t)THUMB_W, (int32_t)THUMB_H, sh, s_cov_rgba);
            } else {
                /* Gray placeholder box with clear 2-line prompt when no cover frame has been saved yet */
                s_api->gfx_fill_rrect(650, 490, 262, 136, 5, 0x2A2F3AFFu);
                const char *l1 = (s_match_cnt > 0u) ? "无内嵌预览" : "暂无封面";
                const char *l2 = (s_match_cnt > 0u) ? ""           : "请保存帧画面作为封面图";
                int32_t w1 = s_api->gfx_measure_text(1u, l1);
                if (l2[0]) {
                    int32_t w2 = s_api->gfx_measure_text(1u, l2);
                    s_api->gfx_draw_text(650 + (262 - w1) / 2, 530, 1u, S5_UI_COL_WHITE, l1);
                    s_api->gfx_draw_text(650 + (262 - w2) / 2, 562, 1u, S5_UI_COL_MUTED, l2);
                } else {
                    s_api->gfx_draw_text(650 + (262 - w1) / 2, 548, 1u, S5_UI_COL_MUTED, l1);
                }
            }
            return;
        }
        /* Idle: hide HUD so EGL swap & poll tick incur ZERO overhead during shooting/video/playback! */
        if (s_hud_id >= 0)
            (void)s_api->ui_set_hud_visible(s_hud_id, 0);
        return;
    }

    /* 2. Active conversion progress: unified left-edge vertical vivid RED bar + vertical label! */
    static const char *const ROWS_LIVE[4] = { "实", "况", "合", "成" };
    static const char *const ROWS_RW2[4]  = { "S5", "M2", "转", "码" };
    static const char *const ROWS_HSP[4]  = { "H",  "E",  "I",  "F"  };
    static const char *const ROWS_SCAN[4]  = { "扫", "描", "媒", "体" };
    static const char *const ROWS_BATCH[4] = { "批", "量", "转", "码" };
    static const char *const ROWS_LOCK[4]  = { "锁", "定", "回", "放" };
    static const char *const ROWS_PROC[4]  = { "后", "台", "处", "理" };

    const char *const *rows = ROWS_PROC;
    if (s_play_warn_ticks > 0u) {
        rows = ROWS_LOCK;
    } else {
        uint32_t jt = s_cur_job_type;
        if (jt == JOB_HSP) rows = ROWS_HSP;
        else if (jt == JOB_RW2) rows = ROWS_RW2;
        else if (jt == JOB_SCAN_SD) rows = ROWS_SCAN;
        else if (jt == JOB_BATCH_IMGS) rows = ROWS_BATCH;
        else if (jt == JOB_LIVE_AUTO || jt == JOB_LIVE_PAIR || jt == JOB_LIVE_MANUAL) rows = ROWS_LIVE;
        else if (jt == JOB_BATCH_LIVE) rows = ROWS_LIVE;
    }
    uint32_t rim_col  = (s_play_warn_ticks > 0u) ? 0xFDBA74EEu : 0xFEF08AEEu;
    uint32_t fill_col = (s_play_warn_ticks > 0u) ? 0xF97316FFu : 0xFACC15FFu;
    fmt_draw_vert_hud(s_prog_pct, rim_col, fill_col, rows, 4u, qcnt);
}

static int fmt_hud_key(void *ctx, uint32_t key) {
    (void)ctx;
    /* Hardware-level PLAY button shield while SD write is active -> prevents Playback FS crash/corruption! */
    if ((s_busy || queue_count() > 0u) && s_cur_job_type != JOB_SCAN_SD && key == S5_UI_KEY_PLAY) {
        s_play_warn_ticks = 8u;
        if (s_api) s_api->fw_commit_ui();
        return 1;
    }
    /* Advance Pick-A-Frame guidance when user presses Up / Center / Set in Playback to start playing video */
    if (s_pending_cnt > 0u && s_pick_stage == 1u &&
        (key == S5_UI_KEY_UP || key == S5_UI_KEY_CENTER || key == S5_UI_KEY_SET)) {
        s_pick_stage = 2u;
        if (s_api) s_api->fw_commit_ui();
    }
    return 0;
}

/* Always-visible session marker (separate from the progress HUD, which stays silent when idle). */
static void liveph_live_hud_render(void *ctx, int32_t surf_w, int32_t surf_h) {
    (void)ctx; (void)surf_h;
    if (!s_api || !s_live_auto || s_stopping) return;
    if (!s_worker_init_done) fmt_ensure_worker();
    if (s_live_hud_shutter_req) {
        s_live_hud_shutter_req = 0u;
        live_phys_key_click(PHYS_BIT_SHUTTER_ANY, 300u);
    }
    const char *label = "LIVE 3s";
    int32_t tw = s_api->gfx_measure_text(1u, label);
    int32_t bw = tw + 26;
    if (bw < 110) bw = 110;
    int32_t x = surf_w - bw - 14;
    int32_t y = 136;
    if (x < 0) x = 0;
    s_api->gfx_fill_rrect(x - 1, y - 1, bw + 2, 32, 16, 0xFCA5A5CCu);
    s_api->gfx_fill_rrect(x, y, bw, 30, 15,
                          s_rec_active ? 0x991B1BEEu : 0x1F2937E8u);
    s_api->gfx_draw_text(x + (bw - tw) / 2, y + 7, 1u, S5_UI_COL_WHITE, label);
}

/* ---- UI Callbacks ---- */
static int fmt_is_hsp_mode_now(void) {
    uint8_t ps = *(const volatile uint8_t *)(uintptr_t)ADDR_PHOTO_STYLE;
    return (s_hsp_mode_active != 0u) || (ps == 0x0Bu);
}

static int32_t ff_get_i32(void *ctx) { return *(int32_t *)ctx; }
static void    ff_set_bool(void *ctx, int32_t v) {
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    /* Only spawn worker when toggled live inside open UI (never during boot cfg_load!) */
    if (en && s_api && s_api->ui_is_open()) fmt_ensure_worker();
}
static void    ff_set_rw2_auto(void *ctx, int32_t v) {
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    if (en && s_api && s_api->ui_is_open()) {
        fmt_ensure_worker();
        if (fmt_is_hsp_mode_now()) {
            static const S5UiDialogSpec hsp_warn = {
                .title       = "检测到 HSP(HLG) 模式",
                .message     = "HSP模式RAW在LUMIX Lab易偏暗\n建议关闭HLG照片改用常规RAW",
                .btn_left    = "我知道了",
                .btn_right   = 0,
                .default_btn = 0u,
                .ctx         = 0,
                .on_result   = 0,
            };
            s_api->ui_show_dialog(&hsp_warn);
        }
    }
}
static void    ff_set_live_auto(void *ctx, int32_t v) {
    int32_t en = v ? 1 : 0;
    if (en == s_live_auto) return;
    /* Never alter a recording that is already in flight. */
    if (s_rec_active || s_rec_any || (*(const volatile uint8_t *)(uintptr_t)ADDR_MOVIE_REC_FLAG) != 0u) {
        if (s_api && s_api->ui_toast) s_api->ui_toast("录制中不能切换实况模式", 1200u);
        return;
    }
    *(int32_t *)ctx = en;
    if (en && s_api) {
        fmt_ensure_worker();
    } else if (!en) {
        s_rec_active       = 0u;
        s_rec_stop_phase   = 0u;
        s_rec_fd           = 0u;
    }
    if (s_api && s_live_hud >= 0 && s_api->ui_set_hud_visible)
        (void)s_api->ui_set_hud_visible(s_live_hud, en ? 1 : 0);
    if (s_api && s_api->ui_toast)
        s_api->ui_toast(en ? "实况3秒：开" : "实况3秒：关", 1000u);
    if (s_api) s_api->fw_commit_ui();
}
static void    ff_set_plat(void *ctx, int32_t v) {
    if (v == 6) v = LIVE_PLAT_BOTH; /* Seamless upgrade from legacy 7-slot config */
    else if (v >= LIVE_PLAT_COUNT) v = LIVE_PLAT_ANDROID;
    if (v < 0) v = 0;
    *(int32_t *)ctx = v;
}
/* "合成时机" is only controllable while 自动取第一帧做封面 is ON. */
static void ff_set_synth_when(void *ctx, int32_t v) {
    if (!s_auto_cover) {
        if (s_api && s_api->ui_toast) s_api->ui_toast("请先开启「自动取第一帧做封面」", 1800u);
        return;
    }
    if (v < 0 || v > 1) v = 0;
    *(int32_t *)ctx = v;
}
__attribute__((unused)) static void ff_set_live_defer(void *ctx, int32_t v) { *(int32_t *)ctx = v ? 1 : 0; }

static int liveph_live_key_toggle(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (!ev || !(ev->ev_flags & S5_KEY_EV_PRESS)) return S5_KEY_PASS;
    ff_set_live_auto(&s_live_auto, s_live_auto ? 0 : 1);
    return S5_KEY_CONSUME;
}
__attribute__((unused))
static void    ff_set_cover(void *ctx, int32_t v) {
    if (v < 0 || v >= LIVE_COVER_COUNT) v = 0;
    *(int32_t *)ctx = v;
}

static void ff_set_vid_sel(void *ctx, int32_t v) {
    (void)ctx;
    s_live_page_tick = fmt_tick_ms();
    if (s_vid_cnt == 0u) { s_vid_sel = 0; s_match_cnt = 0u; return; }
    int32_t n = (int32_t)s_vid_cnt;
    if (v < 0) v = n - 1;
    if (v >= n) v = 0;
    s_vid_sel = v;
    rebuild_matched_covers();
    fmt_schedule_thumb(s_vid_list[v].path, 1);
    if (s_api) s_api->ui_invalidate();
}

static void ff_set_jpg_sel(void *ctx, int32_t v) {
    (void)ctx;
    s_live_page_tick = fmt_tick_ms();
    if (s_match_cnt == 0u) {
        s_jpg_sel = 0;
        /* Clicking "无封面(请回放存帧)" directly arms this video as pending & jumps straight into Playback! */
        if (s_vid_cnt > 0u && s_api) {
            uint32_t vi = (s_vid_sel >= 0 && (uint32_t)s_vid_sel < s_vid_cnt) ? (uint32_t)s_vid_sel : 0u;
            pending_add(s_vid_list[vi].drv, s_vid_list[vi].path, s_vid_list[vi].epoch);
            s_pick_stage      = 0u;
            s_jump_pb_pending = 1u;
            fmt_ensure_worker();
            if (s_worker_tid > 0)
                (void)((rtos_wup_tsk_t)(uintptr_t)FN_WUP_TSK)(s_worker_tid);
            s_api->ui_close(0);
        }
        return;
    }
    int32_t n = (int32_t)s_match_cnt;
    if (v < 0) v = n - 1;
    if (v >= n) v = 0;
    s_jpg_sel = v;
    if (s_api) s_api->fw_commit_ui();
}

static void ff_fmt_vid_sel(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    s_live_rendered_frame = 1u;
    s_live_page_tick      = fmt_tick_ms();
    /* Auto-scan SD card automatically when entering Live Workshop (native dir_list needs ZERO anchor!) */
    int can_scan = s_scan_has_anchor;
#ifdef S5_DIR_ATTR_DIR
    if (s_api && s_api->dir_list) can_scan = 1;
#endif
    if (s_scan_dirty && can_scan && !s_busy && queue_count() == 0u && s_api && s_api->ui_is_open()) {
        s_scan_dirty = 0u;
        fmt_ensure_worker();
        (void)queue_push(JOB_SCAN_SD, 1u, (s_scan_drv == 'B') ? s_drv_b : s_drv_a, "", "");
    }
    uint32_t pos = 0u;
    if (s_vid_cnt == 0u) {
        ff_strcat(buf, &pos, cap, can_scan ? "正在扫描媒体..." : "无(请先回放看一眼视频)");
        return;
    }
    uint32_t idx = (s_vid_sel >= 0 && (uint32_t)s_vid_sel < s_vid_cnt) ? (uint32_t)s_vid_sel : 0u;
    /* Only ensure HUD is enabled so single-owner EGL thread decodes & blits preview (ZERO SD I/O here!) */
    if (!s_busy && queue_count() == 0u && s_api && s_api->ui_is_open() && s_hud_id >= 0)
        (void)s_api->ui_set_hud_visible(s_hud_id, 1);
    ff_strcat(buf, &pos, cap, s_vid_list[idx].name);
    ff_strcat(buf, &pos, cap, " (");
    ff_strcat_u32(buf, &pos, cap, idx + 1u);
    ff_strcat(buf, &pos, cap, "/");
    ff_strcat_u32(buf, &pos, cap, s_vid_cnt);
    ff_strcat(buf, &pos, cap, ")");
}

static void ff_fmt_jpg_sel(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (s_vid_cnt == 0u) {
        ff_strcat(buf, &pos, cap, "无视频");
        return;
    }
    if (s_match_cnt == 0u) {
        ff_strcat(buf, &pos, cap, "无封面(请回放存帧)");
        return;
    }
    uint32_t idx = (s_jpg_sel >= 0 && (uint32_t)s_jpg_sel < s_match_cnt) ? (uint32_t)s_jpg_sel : 0u;
    uint8_t ji = s_match_jpgs[idx];
    ff_strcat(buf, &pos, cap, s_jpg_list[ji].name);
    if (s_match_cnt == 1u) {
        ff_strcat(buf, &pos, cap, " (已锁)");
    } else {
        ff_strcat(buf, &pos, cap, " (");
        ff_strcat_u32(buf, &pos, cap, idx + 1u);
        ff_strcat(buf, &pos, cap, "/");
        ff_strcat_u32(buf, &pos, cap, s_match_cnt);
        ff_strcat(buf, &pos, cap, ")");
    }
}

__attribute__((unused))
static void ff_act_scan_sd(void *ctx) {
    (void)ctx;
    fmt_ensure_worker();
    if (!s_scan_has_anchor) {
        if (s_api) s_api->ui_toast("请先在回放看一眼视频或拍1张再扫描", 2000u);
        return;
    }
    int ok = queue_push(JOB_SCAN_SD, 1u, (s_scan_drv == 'B') ? s_drv_b : s_drv_a, "", "");
    if (s_api) {
        if (ok) s_api->ui_toast(0, 0); /* Centered capsule HUD immediately shows live scan progress */
        else    s_api->ui_toast("后台队列已满", 1600u);
    }
}

static void ff_act_batch_imgs(void *ctx) {
    (void)ctx;
    fmt_ensure_worker();
    int ok = queue_push(JOB_BATCH_IMGS, 1u, s_drv_a, "", "");
    if (s_api) {
        if (ok) s_api->ui_toast(0, 0);
        else    s_api->ui_toast("转换队列已满", 1600u);
    }
}

static void ff_act_batch_live(void *ctx) {
    (void)ctx;
    fmt_ensure_worker();
    int ok = queue_push(JOB_BATCH_LIVE, 1u, s_drv_a, "", "");
    if (s_api) {
        if (ok) s_api->ui_toast(0, 0);
        else    s_api->ui_toast("转换队列已满", 1600u);
    }
}

__attribute__((unused))
static void ff_act_manual_latest(void *ctx) {
    (void)ctx;
    fmt_ensure_worker();
    int queued = 0;
    if (s_last_hsp[0] && (s_hsp_auto || (!s_rw2_auto && !s_live_auto))) {
        queued += queue_push(JOB_HSP, 1u, s_last_hsp_drv, s_last_hsp, 0);
    }
    if (s_last_rw2[0] && s_rw2_auto) {
        char cjpg[PATH_CAP]; make_companion_jpg_path(s_last_rw2, cjpg, PATH_CAP);
        queued += queue_push(JOB_RW2, 1u, s_last_rw2_drv, s_last_rw2, cjpg);
    }
    if (s_last_vid[0] && s_live_auto) {
        const char *cov = s_last_jpg[0] ? s_last_jpg : "";
        queued += queue_push(JOB_LIVE_MANUAL, 1u, s_last_vid_drv, s_last_vid, cov);
    }
    if (s_api) {
        if (queued) s_api->ui_toast(0, 0);
        else        s_api->ui_toast("请先拍摄照片或视频", 1600u);
    }
}

static void ff_act_manual_hsp(void *ctx) {
    (void)ctx;
    fmt_ensure_worker();
    if (!s_last_hsp[0]) {
        if (s_api) s_api->ui_toast("尚未捕获到 .HSP 文件", 1600u);
        return;
    }
    int ok = queue_push(JOB_HSP, 1u, s_last_hsp_drv, s_last_hsp, 0);
    if (s_api) {
        if (ok) s_api->ui_toast(0, 0);
        else    s_api->ui_toast("转换队列已满", 1600u);
    }
}

static void ff_act_manual_rw2(void *ctx) {
    (void)ctx;
    fmt_ensure_worker();
    if (!s_last_rw2[0]) {
        if (s_api) s_api->ui_toast("尚未捕获到 .RW2 文件", 1600u);
        return;
    }
    char cjpg[PATH_CAP]; make_companion_jpg_path(s_last_rw2, cjpg, PATH_CAP);
    int ok = queue_push(JOB_RW2, 1u, s_last_rw2_drv, s_last_rw2, cjpg);
    if (s_api) {
        if (ok) s_api->ui_toast(0, 0);
        else    s_api->ui_toast("转换队列已满", 1600u);
    }
}

static void ff_act_manual_live(void *ctx) {
    (void)ctx;
    fmt_ensure_worker();
    const char *vid = 0;
    uint32_t vdrv = 0xFFFFFFFFu;
    if (s_vid_cnt > 0u) {
        uint32_t vidx = (s_vid_sel >= 0 && (uint32_t)s_vid_sel < s_vid_cnt) ? (uint32_t)s_vid_sel : 0u;
        vid  = s_vid_list[vidx].path;
        vdrv = s_vid_list[vidx].drv;
    } else if (s_pending_cnt > 0u) {
        vid  = s_pending_vids[s_pending_cnt - 1u].path;
        vdrv = s_pending_vids[s_pending_cnt - 1u].drv;
    } else if (s_last_vid[0]) {
        vid  = s_last_vid;
        vdrv = s_last_vid_drv;
    }
    if (!vid || !vid[0]) {
        if (s_api) s_api->ui_toast("请先回放浏览或拍摄目标视频", 1800u);
        return;
    }
    rebuild_matched_covers();
    if (s_match_cnt == 0u) {
        if (s_api) s_api->ui_toast("该视频未保存封面，请先回放保存帧", 2000u);
        return;
    }
    uint32_t midx = (s_jpg_sel >= 0 && (uint32_t)s_jpg_sel < s_match_cnt) ? (uint32_t)s_jpg_sel : 0u;
    const char *cov = s_jpg_list[s_match_jpgs[midx]].path;
    int ok = queue_push(JOB_LIVE_MANUAL, 1u, vdrv, vid, cov);
    if (ok) {
        char vstem[16];
        path_extract_stem(vid, vstem, sizeof(vstem));
        pending_remove_stem(vstem);
    }
    if (s_api) {
        if (ok) s_api->ui_toast(0, 0); /* Centered capsule HUD pops right on top of menu & auto-hides on finish! */
        else    s_api->ui_toast("转换队列已满", 1600u);
    }
}

static void ff_act_clear_queue(void *ctx) {
    (void)ctx;
    s_q_head = s_q_tail;
    pending_clear_all();
    s_auto_cover_armed = 0u;
    s_last_live_stem[0] = '\0';
    s_hud_done_active = 0u;
    ff_strcpy(s_last_result, "队列已清空", sizeof(s_last_result));
    if (s_api) {
        if (s_hud_id >= 0 && !s_busy) (void)s_api->ui_set_hud_visible(s_hud_id, 0);
        s_api->fw_commit_ui();
        s_api->ui_invalidate();
        s_api->ui_toast("待转换队列与选帧缓存已清空", 1600u);
    }
}

static void ff_fmt_engine(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (s_worker_init_done && s_worker_stk[0] != WORKER_CANARY) {
        ff_strcat(buf, &pos, cap, "栈警! ");
    }
    if (s_busy) {
        ff_strcat(buf, &pos, cap, "转换 ");
        ff_strcat_u32(buf, &pos, cap, s_prog_pct);
        ff_strcat(buf, &pos, cap, "% 队");
    } else if (s_paused) {
        ff_strcat(buf, &pos, cap, "已暂停 队");
    } else {
        ff_strcat(buf, &pos, cap, "空闲 队");
    }
    ff_strcat_u32(buf, &pos, cap, queue_count());
}

static void ff_fmt_hsp_stat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    ff_strcat(buf, &pos, cap, "成");
    ff_strcat_u32(buf, &pos, cap, s_hsp_ok);
    ff_strcat(buf, &pos, cap, " / 败");
    ff_strcat_u32(buf, &pos, cap, s_hsp_err);
}

static void ff_fmt_rw2_stat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    ff_strcat(buf, &pos, cap, "成");
    ff_strcat_u32(buf, &pos, cap, s_rw2_ok);
    ff_strcat(buf, &pos, cap, " / 败");
    ff_strcat_u32(buf, &pos, cap, s_rw2_err);
}

static void ff_fmt_live_stat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (s_pending_cnt > 0u) {
        char bn[20]; path_basename(s_pending_vids[s_pending_cnt - 1u].path, bn, sizeof(bn));
        ff_strcat(buf, &pos, cap, "待选(");
        ff_strcat_u32(buf, &pos, cap, s_pending_cnt);
        ff_strcat(buf, &pos, cap, ") ");
        ff_strcat(buf, &pos, cap, bn);
        return;
    }
    ff_strcat(buf, &pos, cap, "成");
    ff_strcat_u32(buf, &pos, cap, s_live_ok);
    ff_strcat(buf, &pos, cap, " / 败");
    ff_strcat_u32(buf, &pos, cap, s_live_err);
}

static void ff_fmt_last_media(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    ff_strcpy(buf, s_last_media[0] ? s_last_media : "尚未捕获", cap);
}

static void ff_fmt_last_res(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    ff_strcpy(buf, s_last_result[0] ? s_last_result : "就绪", cap);
}

static void ff_fmt_version(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    ff_strcpy(buf, "V0.9.6", cap);
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api = api;
    s_live_kv = api->kv_open_self ? api->kv_open_self() : S5_KV_INVALID_HANDLE;
    ff_strcpy(s_last_result, "就绪", sizeof(s_last_result));

    /* Seed Live Photo sequence counter from camera RTC clock to avoid filename collisions */
    const volatile uint8_t *rtc = (const volatile uint8_t *)(uintptr_t)ADDR_LIVE_CLOCK;
    uint32_t seed = ((uint32_t)rtc[3] * 10000u) + ((uint32_t)rtc[4] * 100u) + (uint32_t)rtc[5];
    s_live_seq = (seed > 0u) ? (seed * 10u) : 1u;

    /* 1. Power-off teardown hook FIRST */
    if (api->hook_inline(VA_POWER_OFF_DRAM_SLEEP, (void *)fmt_hook_power_off,
                         &s_id_pwr, (void **)&s_next_pwr) != S5_HOOK_OK)
        return -2;

    /* 2. Hook central FS open/close BL sites + native 3s REC limit BL + LiveView physical key dispatcher */
    if (api->hook_bl(VA_FS_OPEN_BL_1, (void *)hook_fs_open_1, &s_id_open1, (void **)&s_next_open1) != S5_HOOK_OK ||
        api->hook_bl(VA_FS_OPEN_BL_2, (void *)hook_fs_open_2, &s_id_open2, (void **)&s_next_open2) != S5_HOOK_OK ||
        api->hook_bl(VA_FS_CLOSE_BL,  (void *)hook_fs_close,  &s_id_close, (void **)&s_next_close) != S5_HOOK_OK) {
        if (s_id_open1 != S5_HOOK_INVALID_ID) (void)api->hook_remove(s_id_open1);
        if (s_id_open2 != S5_HOOK_INVALID_ID) (void)api->hook_remove(s_id_open2);
        return -3;
    }
    if (api->hook_bl(VA_REC_LIMIT_BL, (void *)hook_rec_limit,
                     &s_id_rec_limit, (void **)&s_next_rec_limit) != S5_HOOK_OK) {
        (void)api->hook_remove(s_id_open1); s_id_open1 = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_open2); s_id_open2 = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_close); s_id_close = S5_HOOK_INVALID_ID;
        return -4;
    }
    if (api->hook_inline(VA_PHYS_DISPATCH_ALT, (void *)fmt_hook_phys_alt,
                         &s_id_phys_alt, (void **)&s_next_phys_alt) != S5_HOOK_OK) {
        (void)api->hook_remove(s_id_rec_limit); s_id_rec_limit = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_open1);     s_id_open1     = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_open2);     s_id_open2     = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_close);     s_id_close     = S5_HOOK_INVALID_ID;
        return -5;
    }
    /* Headless cover capture: supplyVideoSource (4-arg, safe inline hook) */
    if (api->hook_inline(VA_SUPPLY_VIDEO, (void *)hook_svg,
                         &s_id_svg, (void **)&s_next_svg) != S5_HOOK_OK) {
        (void)api->hook_remove(s_id_phys_alt);  s_id_phys_alt  = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_rec_limit); s_id_rec_limit = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_open1);     s_id_open1     = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_open2);     s_id_open2     = S5_HOOK_INVALID_ID;
        (void)api->hook_remove(s_id_close);     s_id_close     = S5_HOOK_INVALID_ID;
        return -6;
    }

    /* 3. Resolve A:/B: volume handles & register bottom red progress bar HUD (hidden while idle!) */
    fmt_refresh_drv_handles();
    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_FMTF,
        .name          = "格式工厂进度",
        .refresh_ms    = 250u,
        .ctx           = 0,
        .on_render     = fmt_hud_render,
        .on_key        = fmt_hud_key,
    };
    s_hud_id = api->ui_register_hud(&hud_spec);
    static const S5UiHudSpec live_hud_spec = {
        .plugin_fourcc = FOURCC_FMTF,
        .name          = "实况3秒状态",
        .refresh_ms    = 250u,
        .ctx           = 0,
        .on_render     = liveph_live_hud_render,
        .on_key        = 0,
    };
    s_live_hud = api->ui_register_hud(&live_hud_spec);
    if (s_live_hud >= 0) (void)api->ui_set_hud_visible(s_live_hud, 0);

    /* 4. Register Luminol UI: "格式工厂" -> "功能开关" / "实况工坊" / "手动补转" / "运行状态" */
    S5UiHandle l1 = api->ui_add_l1_tab("格式工厂", FOURCC_FMTF);
    if (l1 < 0) return -10;

    S5UiHandle l2_ctl = api->ui_add_l2_tab(l1, "功能开关");
    if (l2_ctl < 0) return -11;

    static const char *const EXT_LABELS[2]   = { ".HIF(全兼容)", ".HEIC(exFAT)" };
    static const char *const PREV_LABELS[2]  = { "仅小预览", "优先同号JPG" };
    static const char *const PLAT_LABELS[LIVE_PLAT_COUNT] = {
        "苹果 iOS",
        "安卓通用",
        "iOS+安卓双输出",
    };
    static const char *const FMT_LABELS[2] = { "JPG", "HEIC" };
    static const char *const SYNTH_LABELS[2] = { "拍完自动合成", "稍后批量合成" };

    static const S5UiItemSpec ctl_items[6] = {
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "HSP自动转HEIF",
            .ctx = &s_hsp_auto, .get_val = ff_get_i32, .set_val = ff_set_bool,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "HEIF输出后缀",
            .enum_labels = EXT_LABELS, .enum_count = 2u,
            .ctx = &s_hsp_ext_heic, .get_val = ff_get_i32, .set_val = ff_set_bool,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 3u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "RW2自动转S5M2",
            .ctx = &s_rw2_auto, .get_val = ff_get_i32, .set_val = ff_set_rw2_auto,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 4u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "S5M2预览策略",
            .enum_labels = PREV_LABELS, .enum_count = 2u,
            .ctx = &s_rw2_use_jpg, .get_val = ff_get_i32, .set_val = ff_set_bool,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 5u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "实况3秒模式(本次开机有效)",
            .ctx = &s_live_auto, .get_val = ff_get_i32, .set_val = ff_set_live_auto,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 6u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "暂停后台队列",
            .ctx = &s_paused, .get_val = ff_get_i32, .set_val = ff_set_bool,
        },
    };
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (api->ui_register_item(l2_ctl, &ctl_items[i]) < 0) return -12;
    }

    S5UiHandle l2_live = api->ui_add_l2_tab(l1, "实况工坊");
    if (l2_live < 0) return -15;
    s_l2_live = l2_live;

    static const S5UiItemSpec live_items[10] = {
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 17u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "选择视频文件",
            .int_min = -1, .int_max = (int16_t)MEDIA_LIST_MAX, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_vid_sel, .get_val = ff_get_i32, .set_val = ff_set_vid_sel, .format_val = ff_fmt_vid_sel,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 18u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "对应封面JPG",
            .int_min = -1, .int_max = (int16_t)MEDIA_LIST_MAX, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_jpg_sel, .get_val = ff_get_i32, .set_val = ff_set_jpg_sel, .format_val = ff_fmt_jpg_sel,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 10u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "目标设备格式",
            .enum_labels = PLAT_LABELS, .enum_count = LIVE_PLAT_COUNT,
            .ctx = &s_live_platform, .get_val = ff_get_i32, .set_val = ff_set_plat,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 12u, .kind = S5_UI_ACTION,
            .label = "开始合成实况",
            .on_action = ff_act_manual_live,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 15u, .kind = S5_UI_ACTION,
            .label = "清空队列与缓存",
            .on_action = ff_act_clear_queue,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 27u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "自动取第一帧做封面",
            .ctx = &s_auto_cover, .get_val = ff_get_i32, .set_val = ff_set_bool,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 28u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "苹果照片格式",
            .enum_labels = FMT_LABELS, .enum_count = 2u,
            .ctx = &s_apple_heic, .get_val = ff_get_i32, .set_val = ff_set_bool,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 29u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "安卓照片格式",
            .enum_labels = FMT_LABELS, .enum_count = 2u,
            .ctx = &s_android_heic, .get_val = ff_get_i32, .set_val = ff_set_bool,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 30u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "合成时机",
            .enum_labels = SYNTH_LABELS, .enum_count = 2u,
            .ctx = &s_live_defer, .get_val = ff_get_i32, .set_val = ff_set_synth_when,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 31u, .kind = S5_UI_ACTION,
            .label = "批量合成实况",
            .on_action = ff_act_batch_live,
        },
    };
    for (uint32_t i = 0u; i < 10u; ++i) {
        if (api->ui_register_item(l2_live, &live_items[i]) < 0) return -16;
    }

    S5UiHandle l2_man = api->ui_add_l2_tab(l1, "图片工坊");
    if (l2_man < 0) return -18;

    static const S5UiItemSpec man_items[4] = {
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 7u, .kind = S5_UI_ACTION,
            .label = "补转全部未转图片",
            .on_action = ff_act_batch_imgs,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 13u, .kind = S5_UI_ACTION,
            .label = "补转最新一张HSP",
            .on_action = ff_act_manual_hsp,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 14u, .kind = S5_UI_ACTION,
            .label = "补转最新一张RW2",
            .on_action = ff_act_manual_rw2,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 19u, .kind = S5_UI_ACTION,
            .label = "清空队列与缓存",
            .on_action = ff_act_clear_queue,
        },
    };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (api->ui_register_item(l2_man, &man_items[i]) < 0) return -19;
    }

    S5UiHandle l2_stat = api->ui_add_l2_tab(l1, "运行状态");
    if (l2_stat < 0) return -20;

    static const S5UiItemSpec stat_items[7] = {
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 20u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "后台引擎状态", .format_val = ff_fmt_engine,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 21u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "HSP转HEIF统计", .format_val = ff_fmt_hsp_stat,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 22u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "RW2转S5M2统计", .format_val = ff_fmt_rw2_stat,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 23u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "视频转实况统计", .format_val = ff_fmt_live_stat,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 24u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "最近捕获媒体", .format_val = ff_fmt_last_media,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 25u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "最近执行结果", .format_val = ff_fmt_last_res,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 26u, .kind = S5_UI_INFO,
            .label = "插件版本", .format_val = ff_fmt_version,
        },
    };
    for (uint32_t i = 0u; i < 7u; ++i) {
        if (api->ui_register_item(l2_stat, &stat_items[i]) < 0) return -21;
    }

    if (api->key_register_action) {
        static const S5KeyActionSpec live_act = {
            .plugin_fourcc   = FOURCC_FMTF,
            .action_id       = 30u,
            .long_press_ms   = 0u,
            .label           = "实况 3 秒模式（本次开机）",
            .default_key_id  = S5_KEY_ID_DELETE, /* physical Fn1 / delete-back, LiveView only */
            .default_hold_id = 0u,
            .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask         = S5_KEY_EV_PRESS,
            .priority        = 20,
            .ctx             = 0,
            .on_action       = liveph_live_key_toggle,
        };
        s_act_live = api->key_register_action(&live_act);
        static const S5KeyActionSpec rec_act = {
            .plugin_fourcc   = FOURCC_FMTF,
            .action_id       = 31u,
            .long_press_ms   = 0u,
            .label           = "实况：一键静帧+视频",
            .default_key_id  = S5_KEY_ID_MOVIE,
            .default_hold_id = 0u,
            .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask         = S5_KEY_EV_PRESS,
            .priority        = 20,
            .ctx             = 0,
            .on_action       = liveph_rec_key_action,
        };
        s_act_rec = api->key_register_action(&rec_act);
    }

    api->trace_push('M');
    api->log_str("[fmtfac] Format Factory ready: HSP->HEIF + S5->S5M2 RW2 + Live Photo Workshop\n");
    return 0;
}
#endif /* FMTFAC_HOST_TEST */

/* ---- Luminol ABI v3 adapter for the imported live-photo engine ---- */
#ifndef S5_HOST_TEST
static S5CoreApi g_lph_api_store;
static int lph_v3_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &g_lph_api_store) != 0) return -1;
    return s5_plugin_init(&g_lph_api_store);
}
static void lph_v3_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (!s_api || s_live_kv == S5_KV_INVALID_HANDLE || !s_api->kv_get_blob) return;
    LphLiveJournal j;
    uint32_t got = 0u;
    if (s_api->kv_get_blob(s_live_kv, "job", &j, (uint32_t)sizeof(j), &got) != 0 ||
        got != (uint32_t)sizeof(j) || j.magic != LPH_JOURNAL_MAGIC ||
        !j.src[0] || !j.cover[0]) {
        if (got != 0u) live_journal_clear();
        return;
    }
    /* recorder temp name (.mvd/.mdt -> .MOV) + LFN-safe existence check */
    resolve_video_path(&s_s5_io, j.src, sizeof(j.src));
    if (!live_file_ok(j.src) || !live_file_ok(j.cover)) {
        /* src/cover gone: drop any deterministic final left by a direct-to-LIVE abort */
        live_cleanup_expected(j.seq, j.fmt, path_drive_letter(j.src));
        live_journal_clear();
        return;
    }
    if (j.fmt < LIVE_PLAT_COUNT) s_live_platform = (int32_t)j.fmt;
    (void)queue_push(JOB_LIVE_PAIR, 1u, 0xFFFFFFFFu, j.src, j.cover);
    fmt_ensure_worker();
    if (s_api->ui_toast) s_api->ui_toast("检测到未完成实况，正在自动恢复", 1800u);
}
static void lph_v3_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_stopping = 1u;
    s_abort_flag = 1u;
    s_live_auto = 0;
    s_auto_cover_armed = 0u;
    s_live_pre_rec_req = 0u;
    s_live_pre_still_wait = 0u;
    s_live_pre_cover_ready = 0u;
    s_live_pre_inject_rec = 0u;
    s_live_rec_bypass_until = 0u;
    s_live_hud_shutter_req = 0u;
    s_hd_pending = 0u;
    s_hd_arm = 0u;
    if (s_api && s_api->hook_remove && s_id_svg != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_id_svg);
        s_id_svg = S5_HOOK_INVALID_ID;
    }
    if (s_api && s_api->key_unregister_action) {
        if (s_act_live != S5_KEY_INVALID_HANDLE) (void)s_api->key_unregister_action(s_act_live);
        if (s_act_rec  != S5_KEY_INVALID_HANDLE) (void)s_api->key_unregister_action(s_act_rec);
        s_act_live = S5_KEY_INVALID_HANDLE;
        s_act_rec  = S5_KEY_INVALID_HANDLE;
    }
    if (reason == S5_DEINIT_UNLOAD && s_api && s_api->yield_ms) {
        for (uint32_t i = 0u; i < 600u &&
                               (s_busy || (s_worker_tid > 0 && !s_worker_exited)); ++i)
            s_api->yield_ms(5u);
    }
}
static const S5PluginDesc g_lph_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "liveph",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = lph_v3_on_register,
    .on_config_ready = lph_v3_on_config_ready,
    .on_deinit       = lph_v3_on_deinit,
};
__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) { return &g_lph_desc; }
#endif
