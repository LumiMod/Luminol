#include "s5_sdk.h"
#include "s5_heap_abi.h"
#include "s5_kv_abi.h"

/* 64-byte aligned (Cortex-A7 L1 D-Cache line) DMA bounce buffer for fast FAT32/exFAT hardware DMA.
 * Allocated lazily on s5_heap (16 KiB) after s5_heap_init() to keep Core .bss small;
 * falls back to a 512 B static buffer before heap init or after shutdown. */
static uint8_t       s_dma_fallback[512] __attribute__((aligned(64)));
static uint8_t      *s_dma_heap_buf = 0;

static uint8_t *fs_dma_buf_get(uint32_t *out_sz) {
    uint8_t *p = __atomic_load_n(&s_dma_heap_buf, __ATOMIC_ACQUIRE);
    if (p) {
        *out_sz = 16384u;
        return p;
    }
    *out_sz = (uint32_t)sizeof(s_dma_fallback);
    return s_dma_fallback;
}

void s5_fs_dma_init(void) {
    if (__atomic_load_n(&s_dma_heap_buf, __ATOMIC_ACQUIRE)) return;
    void *p = s5_heap_alloc_for_owner(16384u, 64u, -1);
    if (p) __atomic_store_n(&s_dma_heap_buf, (uint8_t *)p, __ATOMIC_RELEASE);
}

void s5_fs_dma_shutdown(void) {
    __atomic_store_n(&s_dma_heap_buf, (uint8_t *)0, __ATOMIC_RELEASE);
}
static S5TaskMutex   s_fs_io_lock = S5_TASK_MUTEX_INIT;
static S5IrqSpinlock s_log_lock   = S5_IRQ_SPINLOCK_INIT;
static S5TryLock     s_log_flush_lock = S5_TRYLOCK_INIT;
static volatile uint32_t s_log_enabled    = 0u; /* Default OFF: 0 RAM/SD/USB/Net log writes until enabled */
static volatile uint32_t s_log_sd_disabled = 0u; /* Set to 1 on shutdown / dram_sleep poweroff to block SD flushes */
static volatile uint32_t s_log_boot_drive = 0u; /* 0 = A:\, 1 = B:\ */
static s5_log_section_fn s_log_hdr_cb     = 0;
static s5_log_section_fn s_log_ui_cb      = 0;

/* Fast 16-entry nibble IEEE 802.3 CRC32 table (64 B .rodata, ~4x faster than bit-loop) */
static const uint32_t s_crc32_nib[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t s5_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        crc = (crc >> 4) ^ s_crc32_nib[crc & 0xFu];
        crc = (crc >> 4) ^ s_crc32_nib[crc & 0xFu];
    }
    return crc;
}

uint32_t s5_crc32_fast(const uint8_t *buf, uint32_t len) {
    return ~s5_crc32_update(0xFFFFFFFFu, buf, len);
}

static void fs_io_lock(void) {
    s5_mutex_lock(&s_fs_io_lock);
}

static void fs_io_unlock(void) {
    s5_mutex_unlock(&s_fs_io_lock);
}

static uint32_t log_lock_acquire(void) {
    return s5_irq_lock_acquire(&s_log_lock);
}

static void log_lock_release(uint32_t saved_cpsr) {
    s5_irq_lock_release(&s_log_lock, saved_cpsr);
}

#ifndef S5_HOST_TEST
void *memset(void *dst, int c, unsigned int n) {
    uint8_t *p = (uint8_t *)dst;
    uint8_t b = (uint8_t)c;
    if (n >= 16u && (((uintptr_t)p & 3u) == 0u)) {
        uint32_t w = (uint32_t)b;
        w |= w << 8;
        w |= w << 16;
        uint32_t *wp = (uint32_t *)p;
        while (n >= 4u) { *wp++ = w; n -= 4u; }
        p = (uint8_t *)wp;
    }
    while (n--) *p++ = b;
    return dst;
}
void *memcpy(void *dst, const void *src, unsigned int n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (n >= 16u && ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u)) {
        uint32_t *wd = (uint32_t *)d;
        const uint32_t *ws = (const uint32_t *)s;
        while (n >= 4u) { *wd++ = *ws++; n -= 4u; }
        d = (uint8_t *)wd;
        s = (const uint8_t *)ws;
    }
    while (n--) *d++ = *s++;
    return dst;
}
#endif

void s5_dcache_clean(uint32_t addr, uint32_t bytes) {
#ifdef S5_HOST_TEST
    (void)addr; (void)bytes;
#else
    uint32_t p = addr & ~31u;
    uint32_t end = (addr + bytes + 31u) & ~31u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

void s5_dcache_clean_inv(uint32_t addr, uint32_t bytes) {
#ifdef S5_HOST_TEST
    (void)addr; (void)bytes;
#else
    uint32_t p = addr & ~31u;
    uint32_t end = (addr + bytes + 31u) & ~31u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* Invalidate-only (DCIMVAC, c7, c6, 1) for 64B-aligned DMA RX buffers after DMA completes */
void s5_dcache_inval(uint32_t addr, uint32_t bytes) {
#ifdef S5_HOST_TEST
    (void)addr; (void)bytes;
#else
    uint32_t p = addr & ~63u;
    uint32_t end = (addr + bytes + 63u) & ~63u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

void s5_icache_sync_smp(uint32_t addr, uint32_t bytes) {
#ifdef S5_HOST_TEST
    (void)addr; (void)bytes;
#else
    s5_dcache_clean(addr, bytes);
    uint32_t z = 0u;
    __asm__ volatile(
        "mcr p15, 0, %0, c7, c1, 0\n\t"  /* ICIALLUIS */
        "mcr p15, 0, %0, c7, c1, 6\n\t"  /* BPIALLIS  */
        "mcr p15, 0, %0, c7, c5, 0\n\t"  /* ICIALLU   */
        "mcr p15, 0, %0, c7, c5, 6\n\t"  /* BPIALL    */
        "dsb sy\n\t"
        "isb"
        :: "r"(z) : "memory"
    );
#endif
}

void s5_yield_ms(uint32_t ms) {
    (void)s5_fw_rtos_dly_tsk(ms);
}

static uint32_t u8_to_ieee754_norm(uint8_t v) {
    if (v == 0u) return 0x00000000u;
    if (v == 255u) return 0x3F800000u;
    uint32_t m = (uint32_t)v;
    int exp = 127 - 1;
    while ((m & 0x80u) == 0u) {
        m <<= 1;
        exp--;
    }
    return ((uint32_t)exp << 23) | ((m & 0x7Fu) << 16);
}

void s5_gfx_rect_rgba8(int32_t x, int32_t y, int32_t w, int32_t h,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint32_t color[4] = {
        u8_to_ieee754_norm(r), u8_to_ieee754_norm(g),
        u8_to_ieee754_norm(b), u8_to_ieee754_norm(a),
    };
    uint32_t prev_clear[4] = { 0u, 0u, 0u, 0u };
    int32_t prev = s5_fw_vg_geti(0x1131u); /* VG_SCISSORING = 0x1131 */
    s5_fw_vg_getfv(0x1121u, 4, prev_clear);
    if (prev != 0) s5_fw_vg_seti(0x1131u, 0);
    s5_fw_vg_setfv(0x1121u, 4, color);
    s5_fw_vg_clear(x, y, w, h);
    s5_fw_vg_setfv(0x1121u, 4, prev_clear);
    if (prev != 0) s5_fw_vg_seti(0x1131u, prev);
}

s5_key_t s5_decode_phys_key(const uint32_t *pkt) {
    if (!pkt) return S5_KEY_NONE;
    /* Hardware-verified bitmasks from DC-S5 V2.9 03_program.bin @ 0x06F10054..0x06F10278:
     *   b0 (pkt[1]/pkt[2]): 0x01=LEFT, 0x02=RIGHT, 0x04=UP, 0x08=DOWN, 0x10=CENTER,
     *                       0x20=PLAY, 0x40=DISP, 0x80=DELETE, 0x2000=Q.MENU,
     *                       0x04000000=CTRL_DIAL_L (UP), 0x08000000=CTRL_DIAL_R (DOWN)
     *   b1 (pkt[5]):        0x55=FRONT/REAR/GRIP DIAL_L, 0xAA=DIAL_R, 0x00200000=SET
     *   b2 (pkt[9]/pkt[10]): 0x01|0x20=JOY_L, 0x02|0x40=JOY_R, 0x04|0x80=JOY_U,
     *                        0x08|0x100=JOY_D, 0x10|0x200=JOY_CENTER */
    uint32_t b0_trig = pkt[1], b0_rep = pkt[2], b1_trig = pkt[5], b2_trig = pkt[9], b2_rep = pkt[10];
    uint32_t b0_nav = b0_trig | b0_rep;
    uint32_t b2_nav = b2_trig | b2_rep;
    if ((b0_nav & 0x04u) || (b2_nav & 0x84u) || (b0_trig & 0x04000000u)) return S5_KEY_UP;
    if ((b0_nav & 0x08u) || (b2_nav & 0x108u) || (b0_trig & 0x08000000u)) return S5_KEY_DOWN;
    if ((b0_nav & 0x01u) || (b2_nav & 0x21u) || (b1_trig & 0x55u))       return S5_KEY_LEFT;
    if ((b0_nav & 0x02u) || (b2_nav & 0x42u) || (b1_trig & 0xAAu))       return S5_KEY_RIGHT;
    if ((b0_trig & 0x10u) || (b2_trig & 0x210u) || (b1_trig & 0x00200000u)) return S5_KEY_CENTER;
    if ((b0_trig & 0x000020A0u) || (b1_trig & 0x00004000u))              return S5_KEY_BACK;
    return S5_KEY_NONE;
}

void s5_file_mkdir_parents(const char *path) {
    if (!path) return;
    char dir[64];
    uint32_t n = 0u;
    while (n < 63u && path[n]) {
        dir[n] = path[n];
        n++;
    }
    dir[n] = '\0';
    /* Expect A:\... or B:\...; create each parent directory before the final filename */
    if (n <= 3u || dir[1] != ':' || dir[2] != '\\') return;
    fs_io_lock();
    for (uint32_t i = 3u; i < n; ++i) {
        if (dir[i] == '\\') {
            dir[i] = '\0';
            (void)s5_fw_fs_mkdir(dir);
            dir[i] = '\\';
        }
    }
    fs_io_unlock();
}

/* Red Line #2 hardware guard: NEVER allow creating MC801E.UPD (factory mode skips
 * Phase C calibration preservation). Rejects drive-relative "A:MC801E.UPD", leading/trailing
 * spaces or dots, and FAT32 space-padded "MC801E .UPD". Allows A:\S5_DK.BIN and A:\MC801.UPD. */
static int s5_file_is_mc801e_upd(const char *path) {
    if (!path) return 0;
    const char *p = path;
    if (p[0] && p[1] == ':') {
        p += 2;
        while (*p == '\\' || *p == '/') p++;
    }
    while (*p) {
        const char *seg = p;
        while (*p && *p != '\\' && *p != '/') p++;
        uint32_t s = 0u;
        uint32_t e = (uint32_t)(p - seg);
        while (s < e && seg[s] == ' ') s++;
        while (e > s && (seg[e - 1u] == ' ' || seg[e - 1u] == '.')) e--;
        /* Locate dot separating stem and extension (if any) */
        uint32_t dot = e;
        for (uint32_t k = s; k < e; ++k) {
            if (seg[k] == '.') { dot = k; break; }
        }
        if (dot > s && dot + 1u < e) {
            uint32_t stem_end = dot;
            while (stem_end > s && seg[stem_end - 1u] == ' ') stem_end--;
            uint32_t ext_start = dot + 1u;
            while (ext_start < e && seg[ext_start] == ' ') ext_start++;
            if (stem_end - s == 6u && e - ext_start == 3u) {
                static const char k_stem[6] = { 'M','C','8','0','1','E' };
                static const char k_ext[3]  = { 'U','P','D' };
                int eq = 1;
                for (uint32_t i = 0u; i < 6u; ++i) {
                    char c = seg[s + i];
                    if (c >= 'a' && c <= 'z') c = (char)(c - ('a' - 'A'));
                    if (c != k_stem[i]) { eq = 0; break; }
                }
                for (uint32_t i = 0u; eq && i < 3u; ++i) {
                    char c = seg[ext_start + i];
                    if (c >= 'a' && c <= 'z') c = (char)(c - ('a' - 'A'));
                    if (c != k_ext[i]) { eq = 0; break; }
                }
                if (eq) return 1;
            }
        }
        while (*p == '\\' || *p == '/') p++;
    }
    return 0;
}

int s5_file_stream_open(const char *path, int create_dirs, uint32_t *out_fd) {
    if (!path || !out_fd) return S5_ERR_INVAL;
    *out_fd = 0u;
    if (s5_file_is_mc801e_upd(path))
        return S5_ERR_INVAL;
    if (create_dirs)
        s5_file_mkdir_parents(path);
    uint32_t drv = 0u, fd = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    fs_io_lock();
    if (s5_fw_fs_parse_path(path, &drv, &rel, &flag) != 0u) {
        fs_io_unlock();
        return S5_ERR_IO;
    }
    if (s5_fw_fs_open(drv, &fd, rel, S5_FS_MODE_CREATE) != 0u) {
        if (s5_fw_fs_open(drv, &fd, rel, S5_FS_MODE_TRUNC) != 0u) {
            fs_io_unlock();
            return S5_ERR_IO;
        }
    }
    (void)s5_fw_fs_seek(fd, 0u, 1u);
    fs_io_unlock();
    *out_fd = fd;
    return S5_OK;
}

int s5_file_stream_write(uint32_t fd, const void *data, uint32_t len) {
    if (len == 0u) return S5_OK;
    if (!data) return S5_ERR_INVAL;
    const uint8_t *src = (const uint8_t *)data;
    uint32_t off = 0u;
    fs_io_lock();
    uint32_t dma_sz = 0u;
    uint8_t *dma_buf = fs_dma_buf_get(&dma_sz);
    while (off < len) {
        uint32_t chunk = (len - off > dma_sz) ? dma_sz : (len - off);
        __builtin_memcpy(dma_buf, src + off, chunk);
        s5_dcache_clean((uint32_t)(uintptr_t)dma_buf, chunk);
        uint32_t stat[2] = { 0u, 0u };
        if (s5_fw_fs_write(fd, dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] != chunk) {
            fs_io_unlock();
            return S5_ERR_IO;
        }
        off += chunk;
    }
    fs_io_unlock();
    return S5_OK;
}

int s5_file_open(const char *path, uint32_t flags, uint32_t *out_fd) {
    if (!path || !out_fd) return S5_ERR_INVAL;
    *out_fd = 0u;
    if ((flags & S5_FOPEN_WRITE) != 0u)
        return s5_file_stream_open(path, ((flags & S5_FOPEN_MKDIR) != 0u) ? 1 : 0, out_fd);

    uint32_t drv = 0u, fd = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    fs_io_lock();
    if (s5_fw_fs_parse_path(path, &drv, &rel, &flag) != 0u) {
        fs_io_unlock();
        return S5_ERR_IO;
    }
    if (s5_fw_fs_open(drv, &fd, rel, S5_FS_MODE_READ) != 0u) {
        fs_io_unlock();
        return S5_ERR_IO;
    }
    fs_io_unlock();
    *out_fd = fd;
    return S5_OK;
}

int s5_file_stream_seek(uint32_t fd, int32_t offset, uint32_t whence) {
    uint32_t hw_whence = 0u;
    if (whence == S5_SEEK_SET) {
        if (offset < 0) return S5_ERR_INVAL;
        hw_whence = 1u;
    } else if (whence == S5_SEEK_CUR) {
        hw_whence = 2u;
    } else if (whence == S5_SEEK_END) {
        if (offset > 0) return S5_ERR_INVAL;
        hw_whence = 4u;
    } else {
        return S5_ERR_INVAL;
    }
    fs_io_lock();
    uint32_t rc = s5_fw_fs_seek(fd, (uint32_t)offset, hw_whence);
    fs_io_unlock();
    return (rc == 0u) ? S5_OK : S5_ERR_IO;
}

void s5_file_stream_close(uint32_t fd) {
    fs_io_lock();
    (void)s5_fw_fs_close(fd, 0u);
    fs_io_unlock();
}

int s5_file_stream_read_ex(uint32_t fd, void *dst, uint32_t len, uint32_t *out_read) {
    if (out_read) *out_read = 0u;
    if (!dst && len > 0u) return S5_ERR_INVAL;
    if (len == 0u) return S5_OK;
    uint8_t *out = (uint8_t *)dst;
    uint32_t off = 0u;
    int rc = S5_OK;
    fs_io_lock();
    uint32_t dma_sz = 0u;
    uint8_t *dma_buf = fs_dma_buf_get(&dma_sz);
    while (off < len) {
        uint32_t rem = len - off;
#ifndef S5_HOST_TEST
        /* Fast zero-copy direct-DMA path for 64B-aligned Bank-0 Cached RAM (0x07000000..0x3FFFFFFF):
         * reads up to 64 KiB per SD IPC directly into dst, eliminating 16 KiB bounce & memcpy. */
        uintptr_t cur = (uintptr_t)(out + off);
        if ((cur & 63u) == 0u && cur >= 0x07000000u && cur < 0x40000000u && rem >= 64u) {
            uint32_t max_b0 = (uint32_t)(0x40000000u - cur);
            uint32_t chunk = (rem < max_b0) ? rem : max_b0;
            if (chunk > 65536u) chunk = 65536u;
            chunk &= ~63u;
            if (chunk >= 64u) {
                s5_dcache_clean_inv((uint32_t)cur, chunk);
                uint32_t stat[2] = { 0u, 0u };
                uint32_t frc = s5_fw_fs_read(fd, out + off, 0u, chunk, 0u, stat);
                if (frc != 0u) { rc = S5_ERR_IO; break; }
                if (stat[1] == 0u) break;
                uint32_t got = (stat[1] > chunk) ? chunk : stat[1];
                s5_dcache_clean_inv((uint32_t)cur, chunk);
                off += got;
                if (got < chunk) break;
                continue;
            }
        }
#endif
        uint32_t chunk = (rem > dma_sz) ? dma_sz : rem;
        s5_dcache_clean_inv((uint32_t)(uintptr_t)dma_buf, chunk);
        uint32_t stat[2] = { 0u, 0u };
        uint32_t frc = s5_fw_fs_read(fd, dma_buf, 0u, chunk, 0u, stat);
        if (frc != 0u) { rc = S5_ERR_IO; break; }
        if (stat[1] == 0u) break;
        uint32_t got = (stat[1] > chunk) ? chunk : stat[1];
        s5_dcache_clean_inv((uint32_t)(uintptr_t)dma_buf, got);
        __builtin_memcpy(out + off, dma_buf, got);
        off += got;
        if (got < chunk) break;
    }
    fs_io_unlock();
    if (out_read) *out_read = off;
    return rc;
}

uint32_t s5_file_stream_read(uint32_t fd, void *dst, uint32_t len) {
    uint32_t got = 0u;
    (void)s5_file_stream_read_ex(fd, dst, len, &got);
    return got;
}

int s5_file_write_all(const char *path, const void *data, uint32_t len) {
    uint32_t fd = 0u;
    int rc = s5_file_stream_open(path, 0, &fd);
    if (rc != S5_OK) return rc;
    rc = s5_file_stream_write(fd, data, len);
    s5_file_stream_close(fd);
    return rc;
}

int s5_file_read_chunk(const char *path, uint32_t offset, void *dst, uint32_t max_len,
                       uint32_t *out_read, uint32_t *out_eof) {
    uint32_t drv = 0u, fd = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    if (out_read) *out_read = 0u;
    if (out_eof) *out_eof = 0u;
    if (!path || (!dst && max_len > 0u)) return S5_ERR_INVAL;
    fs_io_lock();
    if (s5_fw_fs_parse_path(path, &drv, &rel, &flag) != 0u) {
        fs_io_unlock();
        return S5_ERR_IO;
    }
    if (s5_fw_fs_open(drv, &fd, rel, S5_FS_MODE_READ) != 0u) {
        fs_io_unlock();
        return S5_ERR_IO;
    }
    if (offset > 0u && s5_fw_fs_seek(fd, offset, 1u) != 0u) {
        s5_fw_fs_close(fd, 0u);
        fs_io_unlock();
        if (out_eof) *out_eof = 1u;
        return S5_OK;
    }
    uint8_t *out = (uint8_t *)dst;
    uint32_t total = 0u;
    uint32_t eof = 0u;
    uint32_t dma_sz = 0u;
    uint8_t *dma_buf = fs_dma_buf_get(&dma_sz);
    while (total < max_len) {
        uint32_t rem = max_len - total;
#ifndef S5_HOST_TEST
        uintptr_t cur = (uintptr_t)(out + total);
        if ((cur & 63u) == 0u && cur >= 0x07000000u && cur < 0x40000000u && rem >= 64u) {
            uint32_t max_b0 = (uint32_t)(0x40000000u - cur);
            uint32_t chunk = (rem < max_b0) ? rem : max_b0;
            if (chunk > 65536u) chunk = 65536u;
            chunk &= ~63u;
            if (chunk >= 64u) {
                s5_dcache_clean_inv((uint32_t)cur, chunk);
                uint32_t stat[2] = { 0u, 0u };
                if (s5_fw_fs_read(fd, out + total, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u) {
                    eof = 1u;
                    break;
                }
                uint32_t got = (stat[1] > chunk) ? chunk : stat[1];
                s5_dcache_clean_inv((uint32_t)cur, chunk);
                total += got;
                if (got < chunk) {
                    eof = 1u;
                    break;
                }
                continue;
            }
        }
#endif
        uint32_t chunk = (rem > dma_sz) ? dma_sz : rem;
        s5_dcache_clean_inv((uint32_t)(uintptr_t)dma_buf, chunk);
        uint32_t stat[2] = { 0u, 0u };
        if (s5_fw_fs_read(fd, dma_buf, 0u, chunk, 0u, stat) != 0u || stat[1] == 0u) {
            eof = 1u;
            break;
        }
        uint32_t got = (stat[1] > chunk) ? chunk : stat[1];
        s5_dcache_clean_inv((uint32_t)(uintptr_t)dma_buf, got);
        __builtin_memcpy(out + total, dma_buf, got);
        total += got;
        if (got < chunk) {
            eof = 1u;
            break;
        }
    }
    s5_fw_fs_close(fd, 0u);
    fs_io_unlock();
    if (out_read) *out_read = total;
    if (out_eof) *out_eof = eof;
    return S5_OK;
}

int s5_file_read_all(const char *path, void *dst, uint32_t max_len, uint32_t *out_read) {
    return s5_file_read_chunk(path, 0u, dst, max_len, out_read, 0);
}

static int is_fat83_char(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return 1;
    if (c == '_' || c == '-') return 1;
    return 0;
}

int s5_file_validate_83(const char *path) {
    if (!path) return S5_ERR_INVAL;
    if (!((path[0] == 'A' || path[0] == 'B') && path[1] == ':' && path[2] == '\\'))
        return S5_ERR_INVAL;
    uint32_t total_len = 0u;
    while (path[total_len]) {
        if (++total_len >= 64u) return S5_ERR_INVAL;
    }
    const char *p = path + 3;
    if (*p == '\0') return S5_ERR_INVAL;
    while (*p) {
        const char *seg_start = p;
        uint32_t base_len = 0u, ext_len = 0u;
        int in_ext = 0;
        while (*p && *p != '\\') {
            if (*p == '/') return S5_ERR_INVAL;
            if (*p == '.') {
                if (in_ext || base_len == 0u) return S5_ERR_INVAL;
                in_ext = 1;
            } else {
                if (!is_fat83_char(*p)) return S5_ERR_INVAL;
                if (!in_ext) {
                    if (++base_len > 8u) return S5_ERR_INVAL;
                } else {
                    if (++ext_len > 3u) return S5_ERR_INVAL;
                }
            }
            p++;
        }
        if (base_len == 0u) return S5_ERR_INVAL;
        if (in_ext && ext_len == 0u) return S5_ERR_INVAL; /* Reject trailing dot (e.g. A:\FOO.) */
        /* Defense-in-depth: NEVER allow creating/accessing factory-mode MC801E.UPD */
        if (base_len == 6u && ext_len == 3u) {
            static const char k_mc801e[] = "MC801E.UPD";
            int is_factory_upd = 1;
            for (uint32_t i = 0u; i < 10u; ++i) {
                char c = seg_start[i];
                if (c >= 'a' && c <= 'z') c = (char)(c - ('a' - 'A'));
                if (c != k_mc801e[i]) { is_factory_upd = 0; break; }
            }
            if (is_factory_upd) return S5_ERR_INVAL;
        }
        if (*p == '\\') {
            if (in_ext) return S5_ERR_INVAL; /* Directory segments must not have extension */
            p++;
            if (*p == '\0') return S5_ERR_INVAL;
        }
    }
    return S5_OK;
}

/* Native 20-byte specification struct for s5_fw_fs_find_first (0x065D3C72) */
typedef struct {
    const char *pattern;
    uint16_t    flags;
    uint16_t    max_count;
    uint32_t    reserved;
    void       *cb;
    void       *cb_ctx;
} S5FwFindSpec;

typedef struct {
    s5_dir_cb cb;
    void     *ctx;
    int       count;
} S5DirBridge;

static uint16_t dir_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t dir_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static volatile uint32_t s_dir_list_busy = 0u;

static int dir_fw_cb(const uint8_t *raw128, const uintptr_t *info) {
    if (!raw128 || !info || !info[1]) return 0;
    S5DirBridge *br = (S5DirBridge *)info[1];
    S5DirEntry ent;
    /* Prefer full path basename @ +0x0D..+0x4B (preserves >12-char exFAT names); fallback to +0x00..+0x0B */
    const char *src = (const char *)(raw128 + 0x0Du);
    const char *base = src;
    for (uint32_t i = 0u; i < 63u && src[i] != '\0'; ++i) {
        if (src[i] == '\\' || src[i] == '/') base = src + i + 1u;
    }
    if (base[0] == '\0') base = (const char *)raw128;
    uint32_t n = 0u;
    while (n + 1u < S5_DIR_NAME_MAX && base[n] != '\0') {
        ent.name[n] = base[n];
        n++;
    }
    ent.name[n] = '\0';
    if (ent.name[0] == '\0' ||
        (ent.name[0] == '.' && (ent.name[1] == '\0' || (ent.name[1] == '.' && ent.name[2] == '\0')))) {
        return 1;
    }
    uint32_t sz_lo = dir_rd32(raw128 + 0x50u);
    uint32_t sz_hi = dir_rd32(raw128 + 0x54u);
    ent.size   = ((uint64_t)sz_hi << 32) | (uint64_t)sz_lo;
    ent.attr   = dir_rd32(raw128 + 0x58u);
    ent.year   = dir_rd16(raw128 + 0x5Cu);
    ent.month  = dir_rd16(raw128 + 0x5Eu);
    ent.day    = dir_rd16(raw128 + 0x60u);
    ent.hour   = dir_rd16(raw128 + 0x62u);
    ent.minute = dir_rd16(raw128 + 0x64u);
    ent.second = dir_rd16(raw128 + 0x66u);
    br->count++;
    /* Release s_fs_io_lock while executing user callback so callbacks can safely
     * open/read files without self-deadlocking; recursive s5_dir_list() is rejected
     * with S5_ERR_BUSY via s_dir_list_busy! */
    fs_io_unlock();
    int cont = br->cb(&ent, br->ctx) ? 1 : 0;
    fs_io_lock();
    return cont;
}

int s5_dir_list(const char *dir_path, s5_dir_cb cb, void *ctx) {
    if (!dir_path || !cb) return S5_ERR_INVAL;
    if (!((dir_path[0] == 'A' || dir_path[0] == 'B') && dir_path[1] == ':' && dir_path[2] == '\\'))
        return S5_ERR_INVAL;

    /* Validate FAT32 strict 8.3 directory segments and build "<dir>\*.*" within 63 chars
     * (stock 0x063E9110 copies "A:" + pattern into a fixed 64-byte stack buffer;
     *  on <=32 GB FAT32 SDHC, "*" matches extensionless dirs only whereas "*.*"
     *  matches both dirs and files uniformly on FAT32 and exFAT!) */
    char pat[64];
    pat[0] = dir_path[0];
    pat[1] = ':';
    pat[2] = '\\';
    uint32_t plen = 3u;
    const char *p = dir_path + 3;
    while (*p) {
        uint32_t seg = 0u;
        while (*p && *p != '\\') {
            if (!is_fat83_char(*p) || ++seg > 8u || plen + 5u >= sizeof(pat))
                return S5_ERR_INVAL;
            pat[plen++] = *p++;
        }
        if (seg == 0u) return S5_ERR_INVAL; /* Reject empty segment ("A:\\\\MODS") */
        if (*p == '\\') {
            pat[plen++] = '\\';
            p++;
        }
    }
    if (pat[plen - 1u] != '\\') {
        if (plen + 4u >= sizeof(pat)) return S5_ERR_INVAL;
        pat[plen++] = '\\';
    }
    if (plen + 3u >= sizeof(pat)) return S5_ERR_INVAL;
    pat[plen++] = '*';
    pat[plen++] = '.';
    pat[plen++] = '*';
    pat[plen]   = '\0';

    uint32_t drv = 0u, hnd = 0u, found = 0u, extra = 0u;
    const char *rel = 0;
    uint16_t flag = 0u;
    fs_io_lock();
    if (s_dir_list_busy) {
        fs_io_unlock();
        return S5_ERR_BUSY;
    }
    if (s5_fw_fs_parse_path(pat, &drv, &rel, &flag) != 0u) {
        fs_io_unlock();
        return S5_ERR_IO;
    }
    s_dir_list_busy = 1u;
    S5DirBridge br;
    br.cb    = cb;
    br.ctx   = ctx;
    br.count = 0;

    S5FwFindSpec spec;
    spec.pattern   = rel;
    spec.flags     = 3u; /* bit0=skip ".", bit1=skip ".." */
    spec.max_count = 0u; /* 0 -> stock promotes to 0xFFFF streaming via cb */
    spec.reserved  = 0u; /* MUST be 0 (checked by 0x063E4C30) */
    spec.cb        = (void *)(uintptr_t)dir_fw_cb;
    spec.cb_ctx    = &br;

    uint32_t rc = s5_fw_fs_find_first(drv, &spec, &hnd, 0, &found, 0, &extra);
    (void)s5_fw_fs_find_close(hnd, extra);
    s_dir_list_busy = 0u;
    fs_io_unlock();

    if (rc != 0u && rc != 0xA508u) return S5_ERR_IO;
    return br.count;
}

static int validate_dir_path_83(const char *dir_path) {
    if (!dir_path) return S5_ERR_INVAL;
    if (!((dir_path[0] == 'A' || dir_path[0] == 'B') && dir_path[1] == ':' && dir_path[2] == '\\'))
        return S5_ERR_INVAL;
    uint32_t len = 3u;
    const char *p = dir_path + 3;
    while (*p) {
        uint32_t seg = 0u;
        while (*p && *p != '\\') {
            if (!is_fat83_char(*p) || ++seg > 8u || ++len >= 63u)
                return S5_ERR_INVAL;
            p++;
        }
        if (seg == 0u) return S5_ERR_INVAL;
        if (*p == '\\') {
            if (++len >= 63u) return S5_ERR_INVAL;
            p++;
        }
    }
    return S5_OK;
}

int s5_file_unlink(const char *path) {
    if (s5_file_validate_83(path) != S5_OK)
        return S5_ERR_INVAL;
    fs_io_lock();
    int32_t rc = s5_fw_fs_unlink(path);
    fs_io_unlock();
    return (rc == 0) ? S5_OK : S5_ERR_IO;
}

int s5_file_exists(const char *path) {
    if (s5_file_validate_83(path) != S5_OK)
        return 0;
    fs_io_lock();
    int32_t rc = s5_fw_fs_file_exists(path);
    fs_io_unlock();
    return (rc != 0) ? 1 : 0;
}

int s5_dir_exists(const char *dir_path) {
    if (validate_dir_path_83(dir_path) != S5_OK)
        return 0;
    fs_io_lock();
    int32_t rc = s5_fw_fs_dir_exists(dir_path);
    fs_io_unlock();
    return (rc != 0) ? 1 : 0;
}

static uint8_t s_fstat_buf[0x240] __attribute__((aligned(8)));

int s5_file_size64(uint32_t fd, uint64_t *out_size) {
    if (!out_size) return S5_ERR_INVAL;
    fs_io_lock();
    /* Call raw FAT/exFAT fstat (0x063EBA6E) directly on the 0x067DC0D4 fd;
     * 64-bit file size is populated at stat_buf + 0x208 for both FAT32 & exFAT. */
    uint32_t rc = s5_fw_fs_fstat_raw(fd, s_fstat_buf);
    uint64_t sz = 0u;
    if (rc == 0u) {
        uint32_t lo = *(const uint32_t *)(const void *)(s_fstat_buf + 0x208u);
        uint32_t hi = *(const uint32_t *)(const void *)(s_fstat_buf + 0x20Cu);
        sz = ((uint64_t)hi << 32) | (uint64_t)lo;
    }
    fs_io_unlock();
    if (rc != 0u) return S5_ERR_IO;
    *out_size = sz;
    return S5_OK;
}

/* Verified 1 ms monotonic RTOS wall-clock tick (0x08AB6394, incremented by Core-0 timer ISR). */
#define S5_RTOS_SYSTIM_MS_VA 0x08AB6394u

uint32_t s5_sys_tick_ms(void) {
#ifdef S5_HOST_TEST
    return 0u;
#else
    return *(const volatile uint32_t *)(uintptr_t)S5_RTOS_SYSTIM_MS_VA;
#endif
}

void s5_fmt_str(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    if (!buf || !pos || cap == 0u) return;
    if (s) {
        while (*s && *pos < cap - 1u) buf[(*pos)++] = *s++;
    }
    if (*pos < cap) buf[*pos] = '\0';
}

void s5_fmt_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    if (!buf || !pos || cap == 0u) return;
    char tmp[12];
    uint32_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < sizeof(tmp));
    while (n > 0u && *pos < cap - 1u)
        buf[(*pos)++] = tmp[--n];
    if (*pos < cap) buf[*pos] = '\0';
}

/* Warm-reboot-persistent ring log @ 0x07202040 (S5_PERSIST_LOG_ADDR: header 16B + 4 KiB ring body) */
typedef struct {
    uint32_t magic;
    uint32_t head;
    uint32_t capacity;
    uint32_t seq;
} S5RingLogHdr;

#define S5_RING_LOG_MAGIC   0x474C3553u /* "S5LG" */
#define S5_RING_LOG_CAP     4096u
#define S5_RING_LOG_MAX_MSG 256u        /* Bound IRQ spinlock hold time (< 20 us) */
#define S5_LOG_SD_BUF_CAP   8192u       /* Unified A:\S5_DK.LOG scratch buffer (Core + UI + 4K Ring) */

#ifdef S5_HOST_TEST
static uint8_t s_host_ring[sizeof(S5RingLogHdr) + S5_RING_LOG_CAP];
#endif

int s5_log_is_enabled(void) {
    return (__atomic_load_n(&s_log_enabled, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

void s5_log_set_enabled(int enabled) {
    __atomic_store_n(&s_log_enabled, enabled ? 1u : 0u, __ATOMIC_RELEASE);
}

void s5_log_load_cfg(void) {
    if (g_kv_state.entry_count == 0u) {
        s5_log_set_enabled(0);
        return;
    }
    int32_t v = 0;
    S5KvHandle h = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    if (h != S5_KV_INVALID_HANDLE && s5_kv_get_i32(h, S5_KV_KEY_DEBUG_LOG, &v) == S5_KV_OK)
        s5_log_set_enabled(v ? 1 : 0);
    else
        s5_log_set_enabled(0);
}

void s5_log_set_boot_drive(uint32_t drive_idx) {
    __atomic_store_n(&s_log_sd_disabled, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_log_boot_drive, (drive_idx != 0u) ? 1u : 0u, __ATOMIC_RELEASE);
}

uint32_t s5_log_get_boot_drive(void) {
    return __atomic_load_n(&s_log_boot_drive, __ATOMIC_ACQUIRE);
}

void s5_log_register_header_cb(s5_log_section_fn fn) {
    __atomic_store_n(&s_log_hdr_cb, fn, __ATOMIC_RELEASE);
}

void s5_log_register_ui_cb(s5_log_section_fn fn) {
    __atomic_store_n(&s_log_ui_cb, fn, __ATOMIC_RELEASE);
}

void s5_log_str(const char *msg) {
    if (!msg || !s5_log_is_enabled()) return;
    uint32_t irq_flags = log_lock_acquire();
#ifdef S5_HOST_TEST
    volatile S5RingLogHdr *hdr = (volatile S5RingLogHdr *)s_host_ring;
    volatile uint8_t *body = (volatile uint8_t *)(s_host_ring + sizeof(S5RingLogHdr));
#else
    volatile S5RingLogHdr *hdr = (volatile S5RingLogHdr *)(uintptr_t)S5_PERSIST_LOG_ADDR;
    volatile uint8_t *body = (volatile uint8_t *)(uintptr_t)(S5_PERSIST_LOG_ADDR + sizeof(S5RingLogHdr));
#endif
    if (hdr->magic != S5_RING_LOG_MAGIC || hdr->capacity != S5_RING_LOG_CAP) {
        hdr->head = 0u;
        hdr->capacity = S5_RING_LOG_CAP;
        hdr->seq = 0u;
        hdr->magic = S5_RING_LOG_MAGIC;
    }
    uint32_t h0 = hdr->head % S5_RING_LOG_CAP;
    uint32_t h = h0;
    uint32_t written = 0u;
    while (*msg && written < S5_RING_LOG_MAX_MSG) {
        body[h] = (uint8_t)(*msg++);
        h = (h + 1u) % S5_RING_LOG_CAP;
        written++;
    }
    hdr->head = h;
    hdr->seq++;
#ifndef S5_HOST_TEST
    s5_dcache_clean(S5_PERSIST_LOG_ADDR, (uint32_t)sizeof(S5RingLogHdr));
    if (written > 0u) {
        uint32_t body_base = S5_PERSIST_LOG_ADDR + (uint32_t)sizeof(S5RingLogHdr);
        if (written >= S5_RING_LOG_CAP) {
            s5_dcache_clean(body_base, S5_RING_LOG_CAP);
        } else if (h0 + written <= S5_RING_LOG_CAP) {
            s5_dcache_clean(body_base + h0, written);
        } else {
            uint32_t first = S5_RING_LOG_CAP - h0;
            s5_dcache_clean(body_base + h0, first);
            s5_dcache_clean(body_base, written - first);
        }
    }
#else
    (void)h0;
    (void)written;
#endif
    log_lock_release(irq_flags);
}

uint32_t s5_log_read_linear(char *dst, uint32_t cap, uint32_t *out_seq) {
    if (out_seq) *out_seq = 0u;
    if (!dst || cap == 0u) return 0u;
    uint32_t irq_flags = log_lock_acquire();
#ifdef S5_HOST_TEST
    const volatile S5RingLogHdr *hdr = (const volatile S5RingLogHdr *)s_host_ring;
    const volatile uint8_t *body = (const volatile uint8_t *)(s_host_ring + sizeof(S5RingLogHdr));
#else
    const volatile S5RingLogHdr *hdr = (const volatile S5RingLogHdr *)(uintptr_t)S5_PERSIST_LOG_ADDR;
    const volatile uint8_t *body = (const volatile uint8_t *)(uintptr_t)(S5_PERSIST_LOG_ADDR + sizeof(S5RingLogHdr));
#endif
    if (hdr->magic != S5_RING_LOG_MAGIC || hdr->capacity != S5_RING_LOG_CAP) {
        dst[0] = '\0';
        log_lock_release(irq_flags);
        return 0u;
    }
    uint32_t head = hdr->head % S5_RING_LOG_CAP;
    if (out_seq) *out_seq = hdr->seq;

    /* Determine whether the ring has wrapped by checking if body[head] != 0 */
    uint32_t start = (body[head] != 0u) ? head : 0u;
    uint32_t avail = (body[head] != 0u) ? S5_RING_LOG_CAP : head;
    uint32_t n = (avail < cap) ? avail : cap;
    uint32_t skip = avail - n;
    for (uint32_t i = 0u; i < n; ++i) {
        uint8_t c = body[(start + skip + i) % S5_RING_LOG_CAP];
        dst[i] = (c == 0u) ? ' ' : (char)c;
    }
    log_lock_release(irq_flags);
    return n;
}

void s5_log_clear(void) {
    uint32_t irq_flags = log_lock_acquire();
#ifdef S5_HOST_TEST
    volatile S5RingLogHdr *hdr = (volatile S5RingLogHdr *)s_host_ring;
    volatile uint8_t *body = (volatile uint8_t *)(s_host_ring + sizeof(S5RingLogHdr));
#else
    volatile S5RingLogHdr *hdr = (volatile S5RingLogHdr *)(uintptr_t)S5_PERSIST_LOG_ADDR;
    volatile uint8_t *body = (volatile uint8_t *)(uintptr_t)(S5_PERSIST_LOG_ADDR + sizeof(S5RingLogHdr));
#endif
    for (uint32_t i = 0u; i < S5_RING_LOG_CAP; ++i)
        body[i] = 0u;
    hdr->head = 0u;
    hdr->capacity = S5_RING_LOG_CAP;
    hdr->seq = 0u;
    hdr->magic = S5_RING_LOG_MAGIC;
#ifndef S5_HOST_TEST
    s5_dcache_clean(S5_PERSIST_LOG_ADDR, (uint32_t)sizeof(S5RingLogHdr) + S5_RING_LOG_CAP);
#endif
    log_lock_release(irq_flags);
}

int s5_log_flush_sd(void) {
    if (!s5_log_is_enabled() || __atomic_load_n(&s_log_sd_disabled, __ATOMIC_ACQUIRE) != 0u)
        return S5_OK;
    if (!s5_trylock_acquire(&s_log_flush_lock))
        return S5_ERR_BUSY;
    /* Post-lock Dekker re-check: pairs with s5_log_disable_sd()/s5_log_shutdown() + s5_sync_dmb() */
    if (!s5_log_is_enabled() || __atomic_load_n(&s_log_sd_disabled, __ATOMIC_ACQUIRE) != 0u) {
        s5_trylock_release(&s_log_flush_lock);
        return S5_OK;
    }

    char *buf = (char *)s5_heap_alloc_for_owner(S5_LOG_SD_BUF_CAP, 64u, -1);
    if (!buf) {
        s5_trylock_release(&s_log_flush_lock);
        return S5_ERR_IO;
    }

    uint32_t pos = 0u;
    const uint32_t cap = S5_LOG_SD_BUF_CAP;
    buf[0] = '\0';

    s5_log_section_fn hdr_cb = __atomic_load_n(&s_log_hdr_cb, __ATOMIC_ACQUIRE);
    if (hdr_cb) {
        hdr_cb(buf, &pos, cap);
        if (pos >= cap) pos = cap - 1u;
        buf[pos] = '\0';
    }

    s5_log_section_fn ui_cb = __atomic_load_n(&s_log_ui_cb, __ATOMIC_ACQUIRE);
    if (ui_cb && pos < cap && (cap - pos) > 32u) {
        if (pos > 0u && buf[pos - 1u] != '\n')
            s5_fmt_str(buf, &pos, cap, "\n");
        ui_cb(buf, &pos, cap);
        if (pos >= cap) pos = cap - 1u;
        buf[pos] = '\0';
    }

    if (pos < cap && (cap - pos) > 32u) {
        if (pos > 0u && buf[pos - 1u] != '\n')
            s5_fmt_str(buf, &pos, cap, "\n");
        s5_fmt_str(buf, &pos, cap, "=== S5_RING_LOG ===\n");
        uint32_t avail = (pos < cap && (cap - pos) > 2u) ? (cap - pos - 2u) : 0u;
        if (avail > 0u) {
            uint32_t seq = 0u;
            uint32_t got = s5_log_read_linear(buf + pos, avail, &seq);
            pos += got;
            if (pos >= cap) pos = cap - 1u;
            buf[pos] = '\0';
            if (got > 0u && buf[pos - 1u] != '\n' && (cap - pos) > 1u) {
                buf[pos++] = '\n';
                buf[pos] = '\0';
            }
        }
    }

    uint32_t drv = s5_log_get_boot_drive();
    const char *primary  = (drv != 0u) ? "B:\\S5_DK.LOG" : "A:\\S5_DK.LOG";
    const char *fallback = (drv != 0u) ? "A:\\S5_DK.LOG" : "B:\\S5_DK.LOG";
    int rc = s5_file_write_all(primary, buf, pos);
    if (rc != S5_OK)
        rc = s5_file_write_all(fallback, buf, pos);

    s5_heap_free(buf);
    s5_trylock_release(&s_log_flush_lock);
    return rc;
}

void s5_log_disable_sd(void) {
    __atomic_store_n(&s_log_sd_disabled, 1u, __ATOMIC_RELEASE);
    s5_sync_dmb();
}

void s5_log_drain_flushes(void) {
    /* Full StoreLoad barrier pairs with s5_trylock_acquire(&s_log_flush_lock) + post-lock re-check */
    s5_sync_dmb();
    for (uint32_t w = 0u; __atomic_load_n(&s_log_flush_lock.busy, __ATOMIC_ACQUIRE) != 0u && w < 250u; ++w)
        s5_yield_ms(2u);
}

void s5_log_shutdown(void) {
    s5_log_disable_sd();
    s5_log_set_enabled(0);
    s5_log_register_header_cb(0);
    s5_log_register_ui_cb(0);
    /* Drain any active s5_log_flush_sd() BEFORE s5_heap_shutdown() frees the Bank-0 slab */
    s5_log_drain_flushes();
}

void s5_log_shutdown_poweroff(void) {
    /* Pure-RAM dram_sleep teardown: 0 sleeps, 0 locks */
    s5_log_disable_sd();
    s5_log_set_enabled(0);
    s5_log_register_header_cb(0);
    s5_log_register_ui_cb(0);
}
