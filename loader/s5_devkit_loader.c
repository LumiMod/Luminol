/* Ultra-Minimal Stage-1 Bootstrap Loader @ 0x070FA000 (co-resident with Safe-To-Flash Gate v2.2 @ 0x070F8000).
 *
 * Design philosophy:
 *   - ZERO hardcoded UI / EGL / LUT / Menu / JPEG hooks in NAND, ZERO VFS/SD driver hooks!
 *   - Primary auto-boot trigger: TID 285 100 Hz UI heartbeat (0x06475E62, strictly post-Ch4),
 *     edge-detecting stock VFS mount handles (0x08C97CB0/0x08C97CB4) to boot A:\S5_DK.BIN
 *     (fallback B:\S5_DK.BIN) <= 10 ms after SD mount with zero key press required.
 *   - Fallback triggers: soft key dispatch (0x064759C6) and physical button gate (0x06642F5C).
 *   - 100% of ALL feature hooks are installed dynamically at runtime by the SD module's
 *     clean-slate Dynamic Hook Engine (s5_hook.c), with zero NAND reflashing!
 *   - Includes warm-reboot boot-loop breaker (0x07202000) & SD hot-insert auto-boot retry.
 */
#include <stdint.h>
#include "s5_devkit_abi.h"
#include "s5_fw_api.h"

/* Strictly FAT32 8.3 filenames (<= 8 chars base, <= 3 chars ext) — required by Panasonic
 * FAT32 parser @ 0x06678908 which returns 0xA402 for any non-8.3 path on SDHC FAT32 cards! */
static const char *const DEVKIT_PATHS[2] = { "A:\\S5_DK.BIN", "B:\\S5_DK.BIN" };

static void ldr_dcache_clean(uint32_t addr, uint32_t bytes) {
    uint32_t p = addr & ~31u;
    uint32_t end = (addr + bytes + 31u) & ~31u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void ldr_dcache_clean_inv(uint32_t addr, uint32_t bytes) {
    uint32_t p = addr & ~31u;
    uint32_t end = (addr + bytes + 31u) & ~31u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void ldr_icache_sync_smp(uint32_t addr, uint32_t bytes) {
    ldr_dcache_clean(addr, bytes);
    uint32_t z = 0u;
    __asm__ volatile(
        "mcr p15, 0, %0, c7, c1, 0\n\t" /* ICIALLUIS */
        "mcr p15, 0, %0, c7, c5, 0\n\t" /* ICIALLU   */
        "mcr p15, 0, %0, c7, c1, 6\n\t" /* BPIALLIS  */
        "mcr p15, 0, %0, c7, c5, 6\n\t" /* BPIALL    */
        "dsb sy\n\t"
        "isb"
        :: "r"(z) : "memory"
    );
}

#define VA_LOADER_SYSTIM_MS   0x08AB6394u
#define VA_STOCK_MOUNT_DRV_A  0x08C97CB0u /* Slot 1 (A:) mounted VFS handle (0 = unmounted) */
#define VA_STOCK_MOUNT_DRV_B  0x08C97CB4u /* Slot 2 (B:) mounted VFS handle (0 = unmounted) */

/* 16-entry nibble-wise IEEE 802.3 CRC32 table (64 B .rodata, ~4x faster than bit-by-bit) */
static const uint32_t LDR_CRC32_NIB[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

static uint32_t ldr_crc32(const uint8_t *buf, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= buf[i];
        crc = (crc >> 4) ^ LDR_CRC32_NIB[crc & 0xFu];
        crc = (crc >> 4) ^ LDR_CRC32_NIB[crc & 0xFu];
    }
    return ~crc;
}

static void ldr_copy_fast(uint8_t *dst, const uint8_t *src, uint32_t n) {
    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)(void *)dst;
        const uint32_t *sw = (const uint32_t *)(const void *)src;
        uint32_t nw = n >> 2;
        for (uint32_t w = 0u; w < nw; ++w)
            dw[w] = sw[w];
        i = nw << 2;
    }
    for (; i < n; ++i)
        dst[i] = src[i];
}

static void ldr_zero_fast(uint8_t *dst, uint32_t n) {
    uint32_t i = 0u;
    if (((uintptr_t)dst & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)(void *)dst;
        uint32_t nw = n >> 2;
        for (uint32_t w = 0u; w < nw; ++w)
            dw[w] = 0u;
        i = nw << 2;
    }
    for (; i < n; ++i)
        dst[i] = 0u;
}

static volatile S5BootstrapEnv *ldr_get_env(void) {
    volatile S5BootstrapEnv *env = (volatile S5BootstrapEnv *)(uintptr_t)S5_BOOT_ENV_ADDR;
    if (env->magic != S5_DK_ENV_MAGIC) {
        volatile uint8_t *p = (volatile uint8_t *)env;
        for (uint32_t i = 0u; i < sizeof(S5BootstrapEnv); ++i)
            p[i] = 0u;
        env->abi_major        = S5_DK_ABI_MAJOR;
        env->abi_minor        = S5_DK_ABI_MINOR;
        env->struct_size      = (uint32_t)sizeof(S5BootstrapEnv);
        env->dcache_clean     = ldr_dcache_clean;
        env->dcache_clean_inv = ldr_dcache_clean_inv;
        env->icache_sync_smp  = ldr_icache_sync_smp;
        env->crc32            = ldr_crc32;
        env->dma_bounce_buf   = (void *)(uintptr_t)S5_LOADER_DMA_BUF_ADDR;
        env->dma_bounce_size  = S5_LOADER_DMA_BUF_SIZE;
        __asm__ volatile("dmb sy" ::: "memory");
        env->magic = S5_DK_ENV_MAGIC;
        ldr_dcache_clean(S5_BOOT_ENV_ADDR, (uint32_t)sizeof(S5BootstrapEnv));
    }
    return env;
}

static uint32_t ldr_fs_read_dma(uint32_t fd, uint8_t *io, uint32_t len) {
    ldr_dcache_clean_inv((uint32_t)(uintptr_t)io, len);
    uint32_t stat[2] = { 0u, 0u };
    if (s5_fw_fs_read(fd, io, 0u, len, 0u, stat) != 0u)
        return 0u;
    ldr_dcache_clean_inv((uint32_t)(uintptr_t)io, len);
    return stat[1];
}

static void ldr_try_bootstrap_locked(volatile S5BootstrapEnv *env) {
    if (env->loaded || env->safe_mode)
        return;

    /* Warm-Reboot Boot-Loop Breaker @ 0x07202000 (S5_BOOT_GUARD_ADDR) */
    volatile S5BootGuard *bg = (volatile S5BootGuard *)(uintptr_t)S5_BOOT_GUARD_ADDR;
    if (bg->magic == S5_BOOT_GUARD_MAGIC && bg->consecutive_fail >= S5_BOOT_GUARD_MAX_FAILS) {
        env->safe_mode = 1u;
        env->load_err  = S5_LOAD_ERR_SAFE_MODE;
        ldr_dcache_clean(S5_BOOT_ENV_ADDR, (uint32_t)sizeof(S5BootstrapEnv));
        return;
    }

    env->probe_attempts++;
    uint8_t *io = (uint8_t *)(uintptr_t)S5_LOADER_DMA_BUF_ADDR;
    uint8_t last_err = S5_LOAD_ERR_NOT_FOUND;

    for (uint8_t d = 0u; d < 2u; ++d) {
        uint32_t t_s1 = *(const volatile uint32_t *)(uintptr_t)VA_LOADER_SYSTIM_MS;
        uint32_t drv = 0u, fd = 0u;
        const char *rel = 0;
        uint16_t flag = 0u;
        if (s5_fw_fs_parse_path(DEVKIT_PATHS[d], &drv, &rel, &flag) != 0u)
            continue;
        if (s5_fw_fs_open(drv, &fd, rel, S5_FS_MODE_READ) != 0u)
            continue;

        uint32_t got = ldr_fs_read_dma(fd, io, (uint32_t)sizeof(S5DevKitHeader));
        if (got != sizeof(S5DevKitHeader)) {
            s5_fw_fs_close(fd, 0u);
            last_err = S5_LOAD_ERR_BAD_HDR;
            continue;
        }

        S5DevKitHeader hdr;
        uint8_t *hdst = (uint8_t *)&hdr;
        for (uint32_t i = 0u; i < sizeof(S5DevKitHeader); ++i)
            hdst[i] = io[i];

        if (hdr.magic != S5_DK_HDR_MAGIC ||
            hdr.abi_major != S5_DK_ABI_MAJOR ||
            hdr.load_addr != S5_MOD_LOAD_ADDR ||
            hdr.payload_size == 0u ||
            hdr.payload_size > S5_MOD_MAX_SIZE ||
            hdr.bss_size > S5_MOD_MAX_SIZE - hdr.payload_size ||
            hdr.entry_addr < S5_MOD_LOAD_ADDR ||
            hdr.entry_addr >= S5_MOD_LOAD_ADDR + hdr.payload_size ||
            !(hdr.entry_addr & 1u)) {
            s5_fw_fs_close(fd, 0u);
            last_err = S5_LOAD_ERR_BAD_HDR;
            continue;
        }

        uint8_t *dst = (uint8_t *)(uintptr_t)S5_MOD_LOAD_ADDR;
        uint32_t rem = hdr.payload_size;
        uint32_t off = 0u;
        while (rem > 0u) {
            uint32_t chunk = (rem > S5_LOADER_DMA_BUF_SIZE) ? S5_LOADER_DMA_BUF_SIZE : rem;
            uint32_t n = ldr_fs_read_dma(fd, io, chunk);
            if (n == 0u || n > chunk) break;
            ldr_copy_fast(dst + off, io, n);
            off += n;
            rem -= n;
        }
        s5_fw_fs_close(fd, 0u);

        if (off != hdr.payload_size) {
            last_err = S5_LOAD_ERR_IO;
            continue;
        }

        uint32_t crc = ldr_crc32(dst, hdr.payload_size);
        if (crc != hdr.crc32) {
            last_err = S5_LOAD_ERR_BAD_CRC;
            continue;
        }

        ldr_zero_fast(dst + hdr.payload_size, hdr.bss_size);

        ldr_icache_sync_smp(S5_MOD_LOAD_ADDR, hdr.payload_size + hdr.bss_size);

        if (bg->magic != S5_BOOT_GUARD_MAGIC) {
            bg->magic = S5_BOOT_GUARD_MAGIC;
            bg->consecutive_fail = 0u;
            bg->total_boots = 0u;
        }
        bg->consecutive_fail++;
        bg->total_boots++;
        bg->last_crc32 = crc;
        ldr_dcache_clean(S5_BOOT_GUARD_ADDR, (uint32_t)sizeof(S5BootGuard));

        env->drive_idx = d;
        env->mod_size  = hdr.payload_size;
        env->mod_crc32 = crc;
        env->load_err  = S5_LOAD_OK;
        env->stage1_ms = *(const volatile uint32_t *)(uintptr_t)VA_LOADER_SYSTIM_MS - t_s1;

        s5_devkit_entry_fn entry = (s5_devkit_entry_fn)(uintptr_t)hdr.entry_addr;
        if (entry(env) == 0) {
            bg->consecutive_fail = 0u;
            ldr_dcache_clean(S5_BOOT_GUARD_ADDR, (uint32_t)sizeof(S5BootGuard));
            __asm__ volatile("dmb sy" ::: "memory");
            env->loaded = 1u;
            ldr_dcache_clean(S5_BOOT_ENV_ADDR, (uint32_t)sizeof(S5BootstrapEnv));
            return;
        }
        last_err = S5_LOAD_ERR_BAD_HDR;
    }

    env->load_err = last_err;
    ldr_dcache_clean(S5_BOOT_ENV_ADDR, (uint32_t)sizeof(S5BootstrapEnv));
}

static void ldr_try_bootstrap(void) {
    volatile S5BootstrapEnv *env = (volatile S5BootstrapEnv *)(uintptr_t)S5_BOOT_ENV_ADDR;
    if (env->magic == S5_DK_ENV_MAGIC) {
        __asm__ volatile("dmb ish" ::: "memory");
        if (env->loaded || env->safe_mode)
            return;
    }

    volatile uint32_t *lock = (volatile uint32_t *)(uintptr_t)S5_LOADER_LOCK_ADDR;
    if (__sync_lock_test_and_set(lock, 1u) != 0u)
        return;
    env = ldr_get_env();
    ldr_try_bootstrap_locked(env);
    __sync_lock_release(lock);
}

/* Primary Auto-Boot Trigger: uiTSK 100 Hz Heartbeat @ 0x06475E62 (TID 285, strictly post-Ch4).
 * Edge-detects stock VFS mount handles (0x08C97CB0/0x08C97CB4) for zero-key cold/hot auto-boot
 * within <= 10 ms and zero FS I/O when a mounted card lacks S5_DK.BIN. */
__attribute__((section(".text.ldr_ui_heartbeat_boot")))
void ldr_ui_heartbeat_boot(void) {
    volatile S5BootstrapEnv *env = (volatile S5BootstrapEnv *)(uintptr_t)S5_BOOT_ENV_ADDR;
    uint32_t env_ready = (env->magic == S5_DK_ENV_MAGIC);
    if (env_ready) {
        __asm__ volatile("dmb ish" ::: "memory");
        if (env->loaded || env->safe_mode) {
            s5_fw_ui_heartbeat();
            return;
        }
    }

    uint32_t da = *(const volatile uint32_t *)(uintptr_t)VA_STOCK_MOUNT_DRV_A;
    uint32_t db = *(const volatile uint32_t *)(uintptr_t)VA_STOCK_MOUNT_DRV_B;
    uint32_t prev_a = env_ready ? env->last_drv_a : 0u;
    uint32_t prev_b = env_ready ? env->last_drv_b : 0u;
    uint32_t mount_edge = ((da != 0u && da != prev_a) || (db != 0u && db != prev_b));
    uint32_t unmount_edge = (env_ready && ((da == 0u && prev_a != 0u) || (db == 0u && prev_b != 0u)));

    if (mount_edge || unmount_edge) {
        volatile uint32_t *lock = (volatile uint32_t *)(uintptr_t)S5_LOADER_LOCK_ADDR;
        if (__sync_lock_test_and_set(lock, 1u) == 0u) {
            env = ldr_get_env();
            if (!env->loaded && !env->safe_mode) {
                da = *(const volatile uint32_t *)(uintptr_t)VA_STOCK_MOUNT_DRV_A;
                db = *(const volatile uint32_t *)(uintptr_t)VA_STOCK_MOUNT_DRV_B;
                uint32_t do_boot = ((da != 0u && da != env->last_drv_a) ||
                                    (db != 0u && db != env->last_drv_b));
                if (do_boot) {
                    env->last_drv_a = da;
                    env->last_drv_b = db;
                    ldr_dcache_clean(S5_BOOT_ENV_ADDR, (uint32_t)sizeof(S5BootstrapEnv));
                    ldr_try_bootstrap_locked(env);
                } else {
                    if (da == 0u) env->last_drv_a = 0u;
                    if (db == 0u) env->last_drv_b = 0u;
                    ldr_dcache_clean(S5_BOOT_ENV_ADDR, (uint32_t)sizeof(S5BootstrapEnv));
                }
            }
            __sync_lock_release(lock);
        }
    }

    s5_fw_ui_heartbeat();
}

/* Fallback Bootstrap Trigger #1: Soft Key Dispatch @ 0x064759C6 (transparent passthrough to stock) */
__attribute__((section(".text.ldr_soft_key_boot")))
void ldr_soft_key_boot(uint32_t *ev) {
    if (ev && ev[1] == 1u)
        ldr_try_bootstrap();
    s5_fw_key_dispatch(ev);
}

/* Minimal Bootstrap Trigger #2: Physical Button Gate @ 0x06642F5C (transparent passthrough to stock 0x066BFD22) */
int ldr_phys_key_boot(void) {
    ldr_try_bootstrap();
    return s5_fw_phys_key_gate();
}
