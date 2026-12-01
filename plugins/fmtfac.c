/* Format Factory Plugin: fmtfac.s5p (strict FAT32 8.3 name)
 *
 * Clean-slate Luminol relocatable plugin for Panasonic LUMIX DC-S5 (MC801 V2.90)
 * integrating 3 streaming format conversion engines + background uITRON worker:
 *   1. HLG Photo (.HSP) -> .HIF / .HEIC lossless HEVC re-mux
 *      - O(1) RAM streaming Annex-B NAL scan + SPS/hvcC + BT.2020/HLG nclx + self-contained EXIF
 *      - FAT32 8.3 safe (.HIF default) with optional .HEIC on exFAT (auto-fallback to .HIF on 0xA402)
 *   2. DC-S5 .RW2 (RawFormat 6) -> DC-S5M2 .RW2 (RawFormat 8 / pana8) streaming transcoder
 *      - Embedded audited 6 KiB S5M2 container skeleton + shooting EXIF/IFD0 transplant
 *      - Zero-shift APP1 EXIF model patch ("DC-S5M2" + MakerNote dialect)
 *      - Reuses companion camera-encoded .JPG for PREVIEW_FULL (0x0127) when shooting RAW+JPG
 *      - 2-pass streaming pana6 -> pana8 (2 Bayer rows in RAM, ~80 KiB total, zero 48 MB buffer!)
 *   3. Video (.MP4 / .MOV) -> Live Photo / Motion Photo (zero video re-encoding)
 *      - Platform selectable: Apple iOS Live Photo (.JPG + .MOV UUID + still-image-time),
 *        Android / Xiaohongshu Motion Photo (single .JPG with GCamera XMP + appended MP4), or Both
 *      - Cover selectable: Default (embedded video JPEG or latest JPG) or Pick-A-Frame
 *        (user saves any frame via S5 Playback "Save Video Frame" -> auto-pairs with pending video!)
 *   4. Background uITRON worker + FS open/close BL hooks (0x063E3CA8 / 0x063E3CD8 / 0x063E3DCA)
 *      - 100% outside Luminol's 49 redline regions; zero re-entrancy (worker calls FS directly)
 *      - Safe power-off teardown @ 0x0644F9BE waits for active write flush before LPDDR4 sleep
 */

#include <stdint.h>
#ifndef FMTFAC_HOST_TEST
#include "s5_plugin_abi.h"
#endif
#include "fmtfac_shell.h"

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

#define S5_FS_READ_MODE             0x0001u
#define S5_FS_TRUNC_MODE            0x0200u
#define S5_FS_CREATE_MODE           0x0800u
#define S5_FS_SEEK_SET              1u

/* Verified 3-Core SMP uITRON RTOS addresses (same as lut17.c) */
#define ADDR_RTOS_MAX_TID           0x08AA7FD4u
#define ADDR_RTOS_TCB_TBL           0x08E15798u
#define ADDR_RTOS_TICK_MS           0x08AB6394u /* Verified 1ms monotonic RTOS tick counter (0x068E8090; 0x08AB6398 is ISR depth!) */
#define ADDR_MOVIE_REC_FLAG         0x08AA45A4u /* Verified u8: !=0 while movie recording active (0x066B3552) */
#define ADDR_LIVE_CLOCK             0x08AA047Au /* u16 yr, u8 mon,day,hr,min,sec */
#define ADDR_PHOTO_STYLE            0x08CC1864u /* Verified V2.90 RAM: 0x0A=V-Log, 0x0B=Like2100(HLG) */
#define ADDR_SHUTTER_STATE          0x08AA819Cu /* Verified V2.90 u16: bit0=half-press, bit8=full-press */
#define PHYS_BIT_KEY_MOVIE          0x00000800u /* Verified 0x06F10054[5]: physical REC button bitmask */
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
#define BIG_COPY_CHUNK              131072u /* 128 KiB zero-copy DMA burst for Live Photo, HSP & 64K JPEG APP1 */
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

#define THUMB_W                     160u
#define THUMB_H                     120u
#define THUMB_RGBA_BYTES            (THUMB_W * THUMB_H * 4u) /* 76,800 B @ s_big_buf[0] (128B aligned!) */
#define THUMB_JPEG_MAX              (BIG_COPY_CHUNK - THUMB_RGBA_BYTES) /* 54,272 B @ s_big_buf[76800] */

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
typedef uint32_t (*fw_fs_parse_t)(const char *, uint32_t *, const char **, uint16_t *);
typedef uint32_t (*fw_fs_open_t)(uint32_t, uint32_t *, const char *, uint32_t);
typedef uint32_t (*fw_fs_seek_t)(uint32_t, uint32_t, uint32_t);
typedef uint32_t (*fw_fs_rw_t)(uint32_t, void *, uint32_t, uint32_t, uint32_t, uint32_t *);
typedef uint32_t (*fw_fs_close_t)(uint32_t, uint32_t);
typedef int32_t  (*fw_fs_mkdir_t)(const char *);

static void *s5_io_open_r(const char *path) {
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
            uint32_t chunk = (len - total > BIG_COPY_CHUNK) ? BIG_COPY_CHUNK : (len - total);
            uint8_t *p = out + total;
            if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)p, chunk);
            uint32_t stat[2] = { 0u, 0u };
            if (fn_read(fd, p, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u)
                break;
            if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)p, (stat[1] + 31u) & ~31u);
            total += stat[1];
            if (stat[1] < chunk) break;
        }
        return total;
    }

    while (total < len) {
        uint32_t chunk = (len - total > DMA_BOUNCE_CAP) ? DMA_BOUNCE_CAP : (len - total);
        if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_dma_buf, (chunk + 31u) & ~31u);
        uint32_t stat[2] = { 0u, 0u };
        if (fn_read(fd, s_dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u)
            break;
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
            uint32_t chunk = (len - off > BIG_COPY_CHUNK) ? BIG_COPY_CHUNK : (len - off);
            const uint8_t *p = in + off;
            if (s_api) s_api->dcache_clean((uint32_t)(uintptr_t)p, (chunk + 31u) & ~31u);
            uint32_t stat[2] = { 0u, 0u };
            if (fn_write(fd, (void *)(uintptr_t)p, 0u, chunk, 0u, stat) != 0u || stat[1] != chunk)
                return 0;
            off += chunk;
        }
        return 1;
    }

    while (off < len) {
        uint32_t chunk = (len - off > DMA_BOUNCE_CAP) ? DMA_BOUNCE_CAP : (len - off);
        ff_memcpy(s_dma_buf, in + off, chunk);
        if (s_api) s_api->dcache_clean((uint32_t)(uintptr_t)s_dma_buf, (chunk + 31u) & ~31u);
        uint32_t stat[2] = { 0u, 0u };
        if (fn_write(fd, s_dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] != chunk)
            return 0;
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
    uint32_t image_data_len, uint32_t exif_tiff_len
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
    uint32_t item_cnt = 1u + has_exif;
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
        wr_be16(buf + p, 9u);  p += 2u; /* BT.2020 */
        wr_be16(buf + p, 18u); p += 2u; /* HLG */
        wr_be16(buf + p, 9u);  p += 2u; /* BT.2020 NCL */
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

        /* clli (Content Light Level Information: 1000 nits MaxCLL, 400 nits MaxFALL -> HDR display hint) */
        uint32_t s_cl = p;
        p = box_begin(buf, p, "clli");
        wr_be16(buf + p, 1000u); p += 2u;
        wr_be16(buf + p,  400u); p += 2u;
        box_end(buf, s_cl, p);

        box_end(buf, s_ipco, p);

        uint32_t s_ipma = p;
        p = fullbox_begin(buf, p, "ipma", 0u, 0u);
        wr_be32(buf + p, 1u); p += 4u;
        wr_be16(buf + p, 1u); p += 2u;
        buf[p++] = 5u;
        buf[p++] = 0x81u; buf[p++] = 0x02u; buf[p++] = 0x03u; buf[p++] = 0x04u; buf[p++] = 0x05u;
        box_end(buf, s_ipma, p);
    }
    box_end(buf, s_iprp, p);

    /* iref (cdsc) */
    if (has_exif) {
        uint32_t s_iref = p;
        p = fullbox_begin(buf, p, "iref", 0u, 0u);
        uint32_t s_cdsc = p;
        p = box_begin(buf, p, "cdsc");
        wr_be16(buf + p, 2u); p += 2u;
        wr_be16(buf + p, 1u); p += 2u;
        wr_be16(buf + p, 1u); p += 2u;
        box_end(buf, s_cdsc, p);
        box_end(buf, s_iref, p);
    }

    box_end(buf, s_meta, p);

    /* mdat header */
    uint32_t data_start = p + 8u;
    wr_be32(buf + iloc_off1_pos, data_start);
    if (has_exif)
        wr_be32(buf + iloc_off2_pos, data_start + image_data_len);

    uint32_t mdat_total = 8u + image_data_len + exif_item_len;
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
                                         s_hsp_hvcc, hvcc_len, img_len, exif_tiff_len);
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

static int fmt_convert_video_live(
    const FmtIo *io, const char *vid_path, const char *explicit_cover_jpg,
    const char *fallback_cover_jpg, int platform, uint32_t seq_id,
    char *actual_out, uint32_t out_cap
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
        path_build_out(drv, "LIVE", stem_l, ".JPG", out_jpg, sizeof(out_jpg));
        path_build_out(drv, "LIVE", stem_l, ".MOV", out_mov, sizeof(out_mov));
        rc = fmt_live_apple_jpg(io, cov_h, cov_off, cov_len, uuid, out_jpg);
        if (rc == 0)
            rc = fmt_live_apple_mov(io, vid_h, uuid, out_mov);
        if (rc == 0 && actual_out) ff_strcpy(actual_out, out_mov, out_cap);
    }
    if (rc == 0 && platform != LIVE_PLAT_APPLE) {
        int and_plat = (platform == LIVE_PLAT_BOTH) ? LIVE_PLAT_ANDROID : platform;
        path_build_out(drv, "LIVE", stem_m_lfn, ".JPG", out_jpg, sizeof(out_jpg));
        rc = fmt_live_android(io, cov_h, cov_off, cov_len, vid_h, out_jpg, and_plat);
        if (rc == -2) {
            /* FAT32 8.3 fallback on <=32GB SDHC cards */
            path_build_out(drv, "LIVE", stem_m_83, ".JPG", out_jpg, sizeof(out_jpg));
            rc = fmt_live_android(io, cov_h, cov_off, cov_len, vid_h, out_jpg, and_plat);
        }
        if (rc == 0 && actual_out) ff_strcpy(actual_out, out_jpg, out_cap);
    }

    if (!cov_is_vid) io->close(cov_h);
    io->close(vid_h);
    return rc;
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

            /* Rasterize MCU pixels directly into bottom-up 160x120 RGBA8888 */
            for (uint32_t py = 0u; py < mcu_h; ++py) {
                uint32_t sy = my * mcu_h + py;
                if (sy >= d->h) break;
                uint32_t dy = (THUMB_H - 1u) - ((sy * THUMB_H) / d->h);
                uint32_t *drow = out_rgba + dy * THUMB_W;
                uint32_t cy = (d->max_v == 2u) ? (py >> 1) : py;
                for (uint32_t px = 0u; px < mcu_w; ++px) {
                    uint32_t sx = mx * mcu_w + px;
                    if (sx >= d->w) break;
                    uint32_t dx = (sx * THUMB_W) / d->w;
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
                    drow[dx] = (uint32_t)jpg_clamp8(rv)
                             | ((uint32_t)jpg_clamp8(gv) << 8)
                             | ((uint32_t)jpg_clamp8(bv) << 16)
                             | 0xFF000000u;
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
static int fmt_decode_preview_thumb(const FmtIo *io, const char *path, int is_video) {
    if (!path || !path[0]) return 0;
    void *h = io->open_r(path);
    if (!h && path[1] == ':' && (path[0] == 'A' || path[0] == 'B' || path[0] == 'a' || path[0] == 'b')) {
        char alt[PATH_CAP];
        ff_strcpy(alt, path, PATH_CAP);
        alt[0] = (alt[0] == 'A' || alt[0] == 'a') ? 'B' : 'A';
        h = io->open_r(alt);
    }
    if (!h) return 0;

    uint8_t *jbuf = s_big_buf + THUMB_RGBA_BYTES;
    uint32_t jlen = 0u;

    if (is_video) {
        uint32_t toff = 0u, tlen = 0u;
        if (mp4_find_embedded_jpeg(io, h, &toff, &tlen) && tlen >= 512u && tlen <= THUMB_JPEG_MAX) {
            if (io_read_at(io, h, toff, jbuf, tlen))
                jlen = tlen;
        }
    } else {
        /* Scan first 54 KiB of .JPG APP1 Exif for embedded IFD1 thumbnail (marker-aware EOI!) */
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
    return jpeg_decode_thumb_160x120(jbuf, jlen, (uint32_t *)(void *)s_big_buf);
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

/* Single-owner EGL-thread preview state (ZERO KeyPoller<->EGL concurrency on s_big_buf/s_exif_buf!) */
static volatile uint32_t s_thumb_ready     = 0u; /* 1 = s_big_buf[0..76799] holds valid 160x120 RGBA8888 */
static volatile uint32_t s_thumb_failed    = 0u; /* 1 = file had no decodable embedded thumb */
static volatile uint32_t s_thumb_is_vid    = 0u;
static volatile uint32_t s_thumb_want_seq  = 0u; /* Bumped by UI/KeyPoller; decoded ONLY by EGL thread */
static volatile uint32_t s_thumb_drawn_seq = 0u; /* Owned exclusively by fmt_hud_render (EGL thread!) */
static volatile uint32_t s_thumb_want_vid  = 1u;
static char              s_thumb_want_path[PATH_CAP];
static char              s_thumb_name[20];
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

/* Read-only .bss snapshot captured at t>=200ms during 3s recording for Path A 0ms HD video-frame calibration */
static volatile uint8_t  s_yuv_probe_state    = 0u; /* 0=idle, 1=captured(pending write), 2=done */
static char              s_yuv_probe_drv      = 'A';
static uint32_t          s_probe_lcd[28];           /* 0x090E44C4[0..0x6F] */
static uint32_t          s_probe_hdmi[28];          /* 0x090E456C[0..0x6F] */
static uint32_t          s_probe_evf[28];           /* 0x090E4614[0..0x6F] */
static uint32_t          s_probe_ch[4][24];         /* 0x090DB808 + ch*0x2190 + 0x1870[0..0x5F] */

/* Latest captured media paths + raw volume handles (for manual trigger & frame-pick pairing) */
static char     s_last_hsp[PATH_CAP];
static char     s_last_rw2[PATH_CAP];
static char     s_last_jpg[PATH_CAP];
static char     s_last_vid[PATH_CAP];
static char     s_pending_vid[PATH_CAP];
static uint32_t s_last_hsp_drv     = 0xFFFFFFFFu;
static uint32_t s_last_rw2_drv     = 0xFFFFFFFFu;
static uint32_t s_last_jpg_drv     = 0xFFFFFFFFu;
static uint32_t s_last_vid_drv     = 0xFFFFFFFFu;
static uint32_t s_pending_vid_drv  = 0xFFFFFFFFu;
static char     s_last_media[32];
static char     s_last_result[48];
static char     s_last_live_stem[16];  /* Strict 1x-per-video deduplication for auto Live Photo */
static char     s_close_tmp[PATH_CAP]; /* static scratch for ultra-thin hook_fs_close */
static char     s_close_aux[PATH_CAP];
static char     s_open_tmp[PATH_CAP];  /* static scratch for ultra-thin read-sniffer in hook_fs_open */

/* In-Camera SD Card Media Catalog for Live Photo Workshop (auto-populated on Playback/Record/Scan) */
typedef struct {
    uint32_t drv;
    char     path[PATH_CAP];
    char     name[20];
} MediaEntry;

static MediaEntry s_vid_list[MEDIA_LIST_MAX];
static uint32_t   s_vid_cnt = 0u;
static int32_t    s_vid_sel = 0;

static MediaEntry s_jpg_list[MEDIA_LIST_MAX];
static uint32_t   s_jpg_cnt = 0u;
static int32_t    s_jpg_sel = 0;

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
static int32_t s_live_platform = LIVE_PLAT_APPLE;
static int32_t s_live_cover    = LIVE_COVER_DEFAULT;
static int32_t s_paused        = 0;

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

static uint32_t fmt_rtc_total_sec(void) {
    const volatile uint8_t *rtc = (const volatile uint8_t *)(uintptr_t)ADDR_LIVE_CLOCK;
    return ((uint32_t)rtc[3] * 3600u) + ((uint32_t)rtc[4] * 60u) + (uint32_t)rtc[5];
}

static uint32_t fmt_elapsed_ms_since(uint32_t start_tick, uint32_t start_sec) {
    uint32_t t = fmt_tick_ms();
    if (t != 0u || start_tick != 0u)
        return t - start_tick;
    uint32_t now_s = fmt_rtc_total_sec();
    uint32_t ds = (now_s >= start_sec) ? (now_s - start_sec) : (now_s + 86400u - start_sec);
    return ds * 1000u;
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
    uint32_t shift_end = (found > 0) ? (uint32_t)found : ((n < MEDIA_LIST_MAX) ? n : (MEDIA_LIST_MAX - 1u));
    for (uint32_t i = shift_end; i > 0u; --i)
        list[i] = list[i - 1u];
    list[0].drv = drv;
    ff_strcpy(list[0].path, full_path, PATH_CAP);
    path_basename(full_path, list[0].name, sizeof(list[0].name));
    if (found < 0 && n < MEDIA_LIST_MAX) *cnt = n + 1u;
    if (*sel < 0 || (uint32_t)(*sel) >= *cnt) *sel = 0;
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
                }
            } else {
                catalog_add_entry(s_jpg_list, &s_jpg_cnt, &s_jpg_sel, drv, s_open_tmp);
                ff_strcpy(s_last_jpg, s_open_tmp, PATH_CAP);
                s_last_jpg_drv = drv;
            }
        }
        return;
    }

    /* Live Photo 3-second recording limiter: arm on first DCIM video write open when s_live_auto is ON! */
    if (kind == 4u && s_live_auto && !s_paused) {
        char vstem[16];
        path_extract_stem(rel, vstem, sizeof(vstem));
        if (!s_rec_active || !ff_streq_ci(vstem, s_rec_stem)) {
            ff_strcpy(s_rec_stem, vstem, sizeof(s_rec_stem));
            s_rec_fd         = fd;
            s_rec_stop_phase = 0u;
            s_rec_start_tick = fmt_tick_ms();
            s_rec_start_sec  = fmt_rtc_total_sec();
            s_yuv_probe_drv   = drv_handle_to_letter(drv);
            s_yuv_probe_state = 0u; /* Arm 1x read-only .bss display-plane probe for this clip */
            __asm__ volatile("dmb" ::: "memory");
            s_rec_active     = 1u;
            if (s_api) {
                if (s_hud_id >= 0) (void)s_api->ui_set_hud_visible(s_hud_id, 1);
                s_api->fw_commit_ui();
            }
        }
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
            if (kind == 1u) {
                s_hsp_mode_active = 1u;
                ff_strcpy(s_last_hsp, s_close_tmp, PATH_CAP);
                s_last_hsp_drv = drv;
                if (s_hsp_auto && !s_paused) (void)queue_push(JOB_HSP, 0u, drv, s_close_tmp, 0);
            } else if (kind == 2u) {
                ff_strcpy(s_last_rw2, s_close_tmp, PATH_CAP);
                s_last_rw2_drv = drv;
                if (s_rw2_auto && !s_paused) {
                    make_companion_jpg_path(s_close_tmp, s_close_aux, PATH_CAP);
                    (void)queue_push(JOB_RW2, 0u, drv, s_close_tmp, s_close_aux);
                }
            } else if (kind == 3u) {
                s_hsp_mode_active = 0u;
                ff_strcpy(s_last_jpg, s_close_tmp, PATH_CAP);
                s_last_jpg_drv = drv;
                catalog_add_entry(s_jpg_list, &s_jpg_cnt, &s_jpg_sel, drv, s_close_tmp);
                if (s_live_auto && !s_paused && s_live_cover == LIVE_COVER_PICK_FRAME && s_pending_vid[0]) {
                    (void)queue_push(JOB_LIVE_PAIR, 0u, s_pending_vid_drv, s_pending_vid, s_close_tmp);
                    s_pending_vid[0] = '\0';
                    s_pending_vid_drv = 0xFFFFFFFFu;
                }
            } else if (kind == 4u) {
                /* Only disarm 3s limiter when primary recording fd closes OR >=800ms elapsed (ignores early temp files!) */
                uint32_t rec_ms = fmt_elapsed_ms_since(s_rec_start_tick, s_rec_start_sec);
                if (fd == s_rec_fd || rec_ms >= 800u) {
                    s_rec_active     = 0u;
                    s_rec_stop_phase = 0u;
                    s_rec_fd         = 0u;
                }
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
                            ff_strcpy(s_pending_vid, s_close_tmp, PATH_CAP);
                            s_pending_vid_drv = drv;
                            ff_strcpy(s_last_result, "待选帧(回放保存帧)", sizeof(s_last_result));
                            if (s_api) {
                                if (s_hud_id >= 0) (void)s_api->ui_set_hud_visible(s_hud_id, 1);
                                s_api->fw_commit_ui();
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

/* Probe neighbor DCF media files around last observed folder/number (runs safely on Core 1 worker!) */
static void scan_sd_neighbors(const FmtIo *io) {
    if (!s_scan_has_anchor) {
        ff_strcpy(s_last_result, "请先回放看一眼目标视频或拍1张", sizeof(s_last_result));
        return;
    }
    uint32_t drv_h = (s_scan_drv == 'B') ? s_drv_b : s_drv_a;
    uint32_t start_n = (s_scan_num > 40u) ? (s_scan_num - 40u) : 1u;
    uint32_t end_n   = (s_scan_num + 10u < 9999u) ? (s_scan_num + 10u) : 9999u;
    uint32_t span = (end_n - start_n) + 1u;
    uint32_t found_v = 0u, found_j = 0u;
    char cand[PATH_CAP];

    for (uint32_t n = start_n; n <= end_n && !s_stopping; ++n) {
        uint32_t done = n - start_n;
        fmt_set_progress(5u + (done * 90u) / (span ? span : 1u));
        static const char *const EXTS[3] = { ".MOV", ".MP4", ".JPG" };
        static const char PREFS[2] = { 'P', '_' };
        for (uint32_t ei = 0u; ei < 3u && !s_stopping; ++ei) {
            for (uint32_t pi = 0u; pi < 2u; ++pi) {
                /* Videos only start with 'P' on Panasonic; JPG can be 'P' (sRGB) or '_' (AdobeRGB) */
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
        uint32_t seq = s_live_seq++;
        fmt_set_progress(15u);
        int rc = fmt_convert_video_live(&s_s5_io, src_path, explicit_cov, fallback_cov,
                                        s_live_platform, seq, actual, sizeof(actual));
        fmt_set_progress(100u);
        if (rc == 0) {
            s_live_ok++;
            uint32_t pos = 0u;
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), "OK LIVE/");
            char bn[24]; path_basename(actual, bn, sizeof(bn));
            ff_strcat(s_last_result, &pos, sizeof(s_last_result), bn);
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

static void fmt_worker_entry(uint32_t exinf) {
    (void)exinf;
    rtos_tslp_tsk_t fn_tslp = (rtos_tslp_tsk_t)(uintptr_t)FN_TSLP_TSK;
    for (;;) {
        if (s_stopping) {
            (void)fn_tslp(200);
            continue;
        }
        /* Yield cleanly while a video is actively recording (zero SD contention with the VCL recorder!) */
        if (s_rec_active) {
            if (s_api) s_api->fw_commit_ui();
            (void)fn_tslp(200);
            continue;
        }
        /* Path A calibration: flush the read-only display-plane snapshot to SD AFTER recording ends */
        if (s_yuv_probe_state == 1u) {
            fmt_flush_yuv_probe(&s_s5_io);
            s_yuv_probe_state = 2u;
        }
        if (s_q_head == s_q_tail) {
            (void)fn_tslp(250);
            continue;
        }
        FmtJob job = s_jobs[s_q_head];
        __asm__ volatile("dmb" ::: "memory");
        s_q_head = (s_q_head + 1u) & (JOB_QUEUE_CAP - 1u);

        /* Invalidate thumbnail preview before touching shared s_big_buf workspace! */
        s_thumb_ready     = 0u;
        s_thumb_failed    = 0u;
        s_thumb_drawn_seq = 0u;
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

        /* Wall-clock 3.0s emerald completion banner -> guaranteed clean auto-hide even when untouched! */
        if (!s_stopping && s_q_head == s_q_tail) {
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
                int keep_pick = (s_pending_vid[0] && s_live_auto && s_live_cover == LIVE_COVER_PICK_FRAME);
                int in_live_ws = (s_api && s_api->ui_is_open() &&
                                  s_api->struct_size >= sizeof(S5CoreApi) && s_api->ui_get_current_page &&
                                  s_api->ui_get_current_page() == s_l2_live);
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
        }
    }
}

static volatile uint8_t s_worker_init_done = 0u;

/* Always called on safe Core 0 UI thread (NEVER inside FS/recording hooks!) */
static void fmt_ensure_worker(void) {
    if (s_worker_init_done) return;
    s_worker_init_done = 1u;

    /* Plant 64-byte stack-bottom canary */
    for (uint32_t i = 0u; i < 16u; ++i)
        s_worker_stk[i] = WORKER_CANARY;

    uint32_t max_tid = *(const volatile uint32_t *)(uintptr_t)ADDR_RTOS_MAX_TID;
    if (max_tid < 16u || max_tid > 2048u) return; /* Skip in single-core mock/QEMU */
    const volatile uint32_t *tcb_tbl = (const volatile uint32_t *)(uintptr_t)ADDR_RTOS_TCB_TBL;

    int32_t free_tid = -1;
    for (int32_t tid = (int32_t)max_tid; tid >= 16; --tid) {
        if (tcb_tbl[tid - 1] == 0u) {
            free_tid = tid;
            break;
        }
    }
    if (free_tid < 0) return;

    S5Ctsk ctsk;
    ctsk.tskatr  = 0u;
    ctsk.exinf   = 0u;
    ctsk.task    = (void *)(uintptr_t)fmt_worker_entry;
    ctsk.itskpri = 130u; /* Elevated background priority: faster SDMMC/CPU throughput without impacting UI/AF */
    ctsk.stksz   = sizeof(s_worker_stk);
    ctsk.stk     = s_worker_stk;

    if (((rtos_cre_tsk_t)(uintptr_t)FN_CRE_TSK)(free_tid, &ctsk) != 0)
        return;
    if (((rtos_set_aff_t)(uintptr_t)FN_SET_TSK_AFFINITY)(free_tid, 1u << 1) != 0)
        return;
    if (((rtos_sta_tsk_t)(uintptr_t)FN_STA_TSK)(free_tid, 0u) == 0)
        s_worker_tid = free_tid;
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
    }
    if (s_next_pwr) s_next_pwr();
}

/* Helper: Render unified left-edge vertical progress HUD (0% overlap with top icons or bottom exposure bar!)
 *   - Top percentage pill (x=6, y=104)
 *   - Slim vertical bar along far left edge (x=18, y=134..546, fills bottom-up in true vivid color)
 *   - Vertical stacked label right beside bar (x=32, 1 token per line, matches user sketch!) */
static void fmt_draw_vert_hud(
    uint32_t pct, uint32_t rim_col, uint32_t fill_col,
    const char *const *rows, uint32_t nrows, uint32_t qcnt
) {
    if (pct > 100u) pct = 100u;

    /* 1. Top percentage badge (y=104..128) */
    char pbuf[12];
    uint32_t pp = 0u;
    ff_strcat_u32(pbuf, &pp, sizeof(pbuf), pct);
    ff_strcat(pbuf, &pp, sizeof(pbuf), "%");
    int32_t ptw = s_api->gfx_measure_text(1u, pbuf);
    int32_t pw  = ptw + 14;
    if (pw < 44) pw = 44;
    s_api->gfx_fill_rrect(6, 104, pw, 24, 6, 0x101218DCu);
    s_api->gfx_draw_text(6 + (pw - ptw) / 2, 106, 1u, S5_UI_COL_WHITE, pbuf);

    /* 2. Far-left slim vertical bar track & bottom-up fill (x=18, y=134..546, h=412) */
    const int32_t bx = 18, by = 134, bw = 10, bh = 412;
    s_api->gfx_fill_rrect(bx - 1, by - 1, bw + 2, bh + 2, 6, rim_col);
    s_api->gfx_fill_rrect(bx,     by,     bw,     bh,     5, 0x181014DCu);
    int32_t fh = (int32_t)((412u * pct) / 100u);
    if (pct > 0u && fh < 10) fh = 10;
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

    /* 4. Optional queue counter badge below bar (y=550..572, safely above bottom exposure bar y>=582!) */
    if (qcnt > 0u) {
        char qbuf[12];
        uint32_t qp = 0u;
        ff_strcat(qbuf, &qp, sizeof(qbuf), "+");
        ff_strcat_u32(qbuf, &qp, sizeof(qbuf), qcnt);
        int32_t qtw = s_api->gfx_measure_text(1u, qbuf);
        int32_t qw  = qtw + 14;
        if (qw < 36) qw = 36;
        s_api->gfx_fill_rrect(6, 550, qw, 22, 6, 0x101218DCu);
        s_api->gfx_draw_text(6 + (qw - qtw) / 2, 551, 1u, S5_UI_COL_WHITE, qbuf);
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

    int ui_open = s_api->ui_is_open();

    /* 0B. Live Photo 3.00-second recording limiter & banner (TRUE 1ms hardware tick 0x08AB6394 — EGL-FPS independent!) */
    if (s_rec_active && !ui_open) {
        uint32_t elapsed_ms = fmt_elapsed_ms_since(s_rec_start_tick, s_rec_start_sec);

        /* Path A: 1x pure read-only snapshot of display-plane .bss state at 200ms into recording */
        if (s_yuv_probe_state == 0u && elapsed_ms >= 200u) {
            fmt_capture_yuv_probe();
            __asm__ volatile("dmb" ::: "memory");
            s_yuv_probe_state = 1u;
        }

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
            /* Left-edge vivid emerald completion bar (100% + 完成, 0% overlap with bottom exposure bar!) */
            static const char *const DONE_ROWS[4] = { "转", "换", "完", "成" };
            static const char *const FAIL_ROWS[4] = { "转", "换", "失", "败" };
            int is_ok = (s_hud_done_msg[0] == 'O' && s_hud_done_msg[1] == 'K') ||
                        (s_hud_done_msg[0] == (char)0xE6 && s_hud_done_msg[1] == (char)0x89); /* "扫" */
            fmt_draw_vert_hud(100u,
                              is_ok ? 0x4ADE80EEu : 0xFBBF24EEu,
                              is_ok ? 0x16A34AFFu : 0xD97706FFu,
                              is_ok ? DONE_ROWS : FAIL_ROWS, 4u, 0u);
            return;
        }
        if (s_pending_vid[0] && s_live_auto && s_live_cover == LIVE_COVER_PICK_FRAME && !ui_open) {
            /* Left-edge sky-blue Pick-A-Frame vertical indicator */
            static const char *const PICK_ROWS[4] = { "回", "放", "选", "帧" };
            fmt_draw_vert_hud(100u, 0x93C5FDCCu, 0x2563EBFFu, PICK_ROWS, 4u, 0u);
            return;
        }
        /* Live Workshop 160x120 Color Thumbnail Preview Card (SINGLE-OWNER EGL-THREAD DECODE -> ZERO RACE!) */
        if (ui_open &&
            s_api->struct_size >= sizeof(S5CoreApi) && s_api->ui_get_current_page && s_api->gfx_draw_rgba8888 &&
            s_api->ui_get_current_page() == s_l2_live) {
            if (s_thumb_want_seq == 0u && s_vid_cnt > 0u) {
                uint32_t vi = (s_vid_sel >= 0 && (uint32_t)s_vid_sel < s_vid_cnt) ? (uint32_t)s_vid_sel : 0u;
                ff_strcpy(s_thumb_want_path, s_vid_list[vi].path, PATH_CAP);
                s_thumb_want_vid = 1u;
                s_thumb_want_seq = 1u;
            }
            if (s_thumb_drawn_seq != s_thumb_want_seq && s_thumb_want_path[0]) {
                uint32_t req_seq = s_thumb_want_seq;
                int      req_vid = s_thumb_want_vid ? 1 : 0;
                char     req_path[PATH_CAP];
                ff_strcpy(req_path, s_thumb_want_path, PATH_CAP);
                __asm__ volatile("dmb" ::: "memory");
                path_basename(req_path, s_thumb_name, sizeof(s_thumb_name));
                s_thumb_is_vid = req_vid ? 1u : 0u;
                if (fmt_decode_preview_thumb(&s_s5_io, req_path, req_vid)) {
                    s_thumb_ready  = 1u;
                    s_thumb_failed = 0u;
                } else {
                    s_thumb_ready  = 0u;
                    s_thumb_failed = 1u;
                }
                s_thumb_drawn_seq = req_seq;
            }
            if (s_thumb_ready || s_thumb_failed) {
                uint32_t acc = s_thumb_is_vid ? 0xF5B82EFFu : 0x34D399FFu;
                s_api->gfx_fill_rrect(164, 386, 164, 182, 8, 0xFFFFFF38u);
                s_api->gfx_fill_rrect(165, 387, 162, 180, 7, 0x101218F4u);
                s_api->gfx_fill_rrect(171, 395,   5,  14, 2, acc);
                s_api->gfx_draw_text(181, 390, 1u, S5_UI_COL_WHITE, s_thumb_is_vid ? "视频预览" : "封面预览");
                if (s_thumb_ready) {
                    s_api->gfx_draw_rgba8888(166, 416, (int32_t)THUMB_W, (int32_t)THUMB_H, (const uint32_t *)(void *)s_big_buf);
                } else {
                    s_api->gfx_fill_rrect(172, 422, 148, 108, 4, 0x1C2028FFu);
                    s_api->gfx_draw_text(196, 466, 1u, S5_UI_COL_MUTED, "无内嵌预览");
                }
                s_api->gfx_draw_text(170, 540, 1u, S5_UI_COL_MUTED, s_thumb_name);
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
    static const char *const ROWS_SCAN[4] = { "扫", "描", "媒", "体" };
    static const char *const ROWS_LOCK[4] = { "锁", "定", "回", "放" };
    static const char *const ROWS_PROC[4] = { "后", "台", "处", "理" };

    const char *const *rows = ROWS_PROC;
    if (s_play_warn_ticks > 0u) {
        rows = ROWS_LOCK;
    } else {
        uint32_t jt = s_cur_job_type;
        if (jt == JOB_HSP) rows = ROWS_HSP;
        else if (jt == JOB_RW2) rows = ROWS_RW2;
        else if (jt == JOB_SCAN_SD) rows = ROWS_SCAN;
        else if (jt == JOB_LIVE_AUTO || jt == JOB_LIVE_PAIR || jt == JOB_LIVE_MANUAL) rows = ROWS_LIVE;
    }
    uint32_t rim_col  = (s_play_warn_ticks > 0u) ? 0xFBBF24EEu : 0xFF6B81DDu;
    uint32_t fill_col = (s_play_warn_ticks > 0u) ? 0xF59E0BFFu : 0xFF1E38FFu;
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
    return 0;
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
    *(int32_t *)ctx = en;
    if (en && s_api && s_api->ui_is_open()) {
        fmt_ensure_worker();
        static const S5UiDialogSpec live_lim_dlg = {
            .title       = "实况照片拍摄模式",
            .message     = "限制时长3秒（原生硬限+到时自动停）\n按红键立即开录，封面在回放存帧自动配对",
            .btn_left    = "我知道了",
            .btn_right   = 0,
            .default_btn = 0u,
            .ctx         = 0,
            .on_result   = 0,
        };
        s_api->ui_show_dialog(&live_lim_dlg);
    } else if (!en) {
        s_rec_active       = 0u;
        s_rec_stop_phase   = 0u;
        s_rec_fd           = 0u;
    }
}
static void    ff_set_plat(void *ctx, int32_t v) {
    if (v == 6) v = LIVE_PLAT_BOTH; /* Seamless upgrade from legacy 7-slot config */
    else if (v >= LIVE_PLAT_COUNT) v = LIVE_PLAT_ANDROID;
    if (v < 0) v = 0;
    *(int32_t *)ctx = v;
}
static void    ff_set_cover(void *ctx, int32_t v) {
    if (v < 0 || v >= LIVE_COVER_COUNT) v = 0;
    *(int32_t *)ctx = v;
}

static void ff_set_vid_sel(void *ctx, int32_t v) {
    (void)ctx;
    if (s_vid_cnt == 0u) { s_vid_sel = 0; return; }
    int32_t n = (int32_t)s_vid_cnt;
    if (v < 0) v = n - 1;
    if (v >= n) v = 0;
    s_vid_sel = v;
    fmt_schedule_thumb(s_vid_list[v].path, 1);
}

static void ff_set_jpg_sel(void *ctx, int32_t v) {
    (void)ctx;
    if (s_jpg_cnt == 0u) { s_jpg_sel = 0; return; }
    int32_t n = (int32_t)s_jpg_cnt;
    if (v < 0) v = n - 1;
    if (v >= n) v = 0;
    s_jpg_sel = v;
    fmt_schedule_thumb(s_jpg_list[v].path, 0);
}

static void ff_fmt_vid_sel(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (s_vid_cnt == 0u) {
        ff_strcat(buf, &pos, cap, "无(请扫描或回放浏览)");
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
    if (s_jpg_cnt == 0u) {
        ff_strcat(buf, &pos, cap, "无(请回放存帧)");
        return;
    }
    uint32_t idx = (s_jpg_sel >= 0 && (uint32_t)s_jpg_sel < s_jpg_cnt) ? (uint32_t)s_jpg_sel : 0u;
    ff_strcat(buf, &pos, cap, s_jpg_list[idx].name);
    ff_strcat(buf, &pos, cap, " (");
    ff_strcat_u32(buf, &pos, cap, idx + 1u);
    ff_strcat(buf, &pos, cap, "/");
    ff_strcat_u32(buf, &pos, cap, s_jpg_cnt);
    ff_strcat(buf, &pos, cap, ")");
}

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
    } else if (s_pending_vid[0]) {
        vid  = s_pending_vid;
        vdrv = s_pending_vid_drv;
    } else if (s_last_vid[0]) {
        vid  = s_last_vid;
        vdrv = s_last_vid_drv;
    }
    if (!vid || !vid[0]) {
        if (s_api) s_api->ui_toast("请先扫描或回放浏览目标视频", 1800u);
        return;
    }
    const char *cov = "";
    {
        if (s_jpg_cnt > 0u) {
            uint32_t jidx = (s_jpg_sel >= 0 && (uint32_t)s_jpg_sel < s_jpg_cnt) ? (uint32_t)s_jpg_sel : 0u;
            cov = s_jpg_list[jidx].path;
        } else if (s_last_jpg[0]) {
            cov = s_last_jpg;
        }
    }
    int ok = queue_push(JOB_LIVE_MANUAL, 1u, vdrv, vid, cov);
    if (ok) { s_pending_vid[0] = '\0'; s_pending_vid_drv = 0xFFFFFFFFu; }
    if (s_api) {
        if (ok) s_api->ui_toast(0, 0); /* Centered capsule HUD pops right on top of menu & auto-hides on finish! */
        else    s_api->ui_toast("转换队列已满", 1600u);
    }
}

static void ff_act_clear_queue(void *ctx) {
    (void)ctx;
    s_q_head = s_q_tail;
    s_pending_vid[0] = '\0';
    s_pending_vid_drv = 0xFFFFFFFFu;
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
    if (s_pending_vid[0]) {
        char bn[20]; path_basename(s_pending_vid, bn, sizeof(bn));
        ff_strcat(buf, &pos, cap, "待选帧 ");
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
    static const char *const COVER_LABELS[LIVE_COVER_COUNT] = {
        "回放存帧(0ms同步)",
        "选定SD卡高清图",
    };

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
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "视频自动转实况",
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

    static const S5UiItemSpec live_items[7] = {
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 16u, .kind = S5_UI_ACTION,
            .label = "扫描SD卡媒体",
            .on_action = ff_act_scan_sd,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 17u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "选择视频文件",
            .int_min = -1, .int_max = (int16_t)MEDIA_LIST_MAX, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_vid_sel, .get_val = ff_get_i32, .set_val = ff_set_vid_sel, .format_val = ff_fmt_vid_sel,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 10u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "目标设备格式",
            .enum_labels = PLAT_LABELS, .enum_count = LIVE_PLAT_COUNT,
            .ctx = &s_live_platform, .get_val = ff_get_i32, .set_val = ff_set_plat,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 11u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "实况封面来源",
            .enum_labels = COVER_LABELS, .enum_count = LIVE_COVER_COUNT,
            .ctx = &s_live_cover, .get_val = ff_get_i32, .set_val = ff_set_cover,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 18u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "选择封面JPG",
            .int_min = -1, .int_max = (int16_t)MEDIA_LIST_MAX, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_jpg_sel, .get_val = ff_get_i32, .set_val = ff_set_jpg_sel, .format_val = ff_fmt_jpg_sel,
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
    };
    for (uint32_t i = 0u; i < 7u; ++i) {
        if (api->ui_register_item(l2_live, &live_items[i]) < 0) return -16;
    }

    S5UiHandle l2_man = api->ui_add_l2_tab(l1, "手动补转");
    if (l2_man < 0) return -18;

    static const S5UiItemSpec man_items[4] = {
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 7u, .kind = S5_UI_ACTION,
            .label = "手动补转最新",
            .on_action = ff_act_manual_latest,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 13u, .kind = S5_UI_ACTION,
            .label = "手动转最新HSP",
            .on_action = ff_act_manual_hsp,
        },
        {
            .plugin_fourcc = FOURCC_FMTF, .item_id = 14u, .kind = S5_UI_ACTION,
            .label = "手动转最新RW2",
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

    api->trace_push('M');
    api->log_str("[fmtfac] Format Factory ready: HSP->HEIF + S5->S5M2 RW2 + Live Photo Workshop\n");
    return 0;
}
#endif /* FMTFAC_HOST_TEST */
