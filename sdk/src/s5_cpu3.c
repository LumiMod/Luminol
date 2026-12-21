/* Luminol CPU3 Linux Stage-2 Hot-Loader & S5BD Bundle Reader (RTOS Core)
 *
 * Reads CPU3 Stage-2 ELF & companion assets from the S5BD v1 container
 * appended to A:\S5_DK.BIN (or B:\S5_DK.BIN), stages them into s5_heap DRAM
 * with D-cache clean + barrier, and dispatches the 16 B S5Cpu3BootMsg doorbell
 * to CPU3 Stage-1 loader (/usr/pvc/bin/s5ldr @ /dev/icc2, 0xC002).
 */
#include "s5_cpu3.h"
#include "s5_sdk.h"
#include "s5_heap_abi.h"
#include "s5_sched_abi.h"

#define S5_CPU3_AUTOSTART_POLL_MS   50u
#define S5_CPU3_AUTOSTART_MAX_POLLS 300u /* 15 s bounded wait */

typedef struct {
    void         *stage2_buf;
    uint32_t      bundle_off;
    uint32_t      launch_tick_ms;
    S5SchedHandle autostart_timer;
    uint16_t      autostart_polls;
    uint8_t       drive_idx;
    uint8_t       initialized;
    uint8_t       launched_once;
    uint8_t       healthy_acked;
    uint8_t       consecutive_fail;
    uint8_t       autostart_done;
    uint8_t       autostart_found;
    uint8_t       autostart_launched;
    uint8_t       launch_in_flight;
    char          autostart_name[16];
    char          active_name[16];
} S5Cpu3State;

_Static_assert(sizeof(S5Cpu3State) <= 80u, "S5Cpu3State .bss budget exceeded");

static S5Cpu3State s_cpu3;
static S5TaskMutex s_cpu3_lock;

#ifdef S5_HOST_TEST
static volatile uint32_t *s_host_state2    = 0;
static const uint8_t     *s_host_bundle    = 0;
static uint32_t           s_host_bundle_sz = 0u;
static uint32_t           s_host_mock_phys = 0u;

void s5_cpu3_host_reset(void) {
    uint8_t *p = (uint8_t *)&s_cpu3;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(s_cpu3); ++i) p[i] = 0u;
    s_cpu3.autostart_timer = S5_SCHED_INVALID_HANDLE;
    s5_mutex_init(&s_cpu3_lock);
    s_host_state2    = 0;
    s_host_bundle    = 0;
    s_host_bundle_sz = 0u;
    s_host_mock_phys = 0u;
}

void s5_cpu3_host_set_state(volatile uint32_t *state2) {
    s_host_state2 = state2;
}

int s5_cpu3_host_has_state(void) {
    return (s_host_state2 != 0) ? 1 : 0;
}

void s5_cpu3_host_set_bundle(const uint8_t *buf, uint32_t len) {
    s_host_bundle    = buf;
    s_host_bundle_sz = buf ? len : 0u;
}

void s5_cpu3_host_set_mock_phys(uint32_t phys_addr) {
    s_host_mock_phys = phys_addr;
}

static inline void cpu3_dmb(void) {}
#else
static inline void cpu3_dmb(void) {
    __asm__ volatile("dmb sy" ::: "memory");
}
#endif

static const char *cpu3_dk_path(void) {
    return (s_cpu3.drive_idx == 1u) ? "B:\\S5_DK.BIN" : "A:\\S5_DK.BIN";
}

static int cpu3_name_eq(const char entry_name[16], const char *target) {
    if (!target || !target[0]) return 0;
    for (uint32_t i = 0u; i < 16u; ++i) {
        char a = entry_name[i];
        char b = target[i];
        if (a != b) return 0;
        if (a == '\0') return 1;
    }
    return (target[16] == '\0') ? 1 : 0;
}

static int cpu3_validate_dir(const S5BundleHeader *hdr, const S5BundleEntry *entries) {
    if (hdr->magic != S5_BUNDLE_MAGIC ||
        hdr->version != S5_BUNDLE_VERSION ||
        hdr->entry_count == 0u ||
        hdr->entry_count > S5_BUNDLE_MAX_ENTRIES) {
        return S5_CPU3_ERR_BAD_BUNDLE;
    }

    uint32_t dir_bytes = (uint32_t)sizeof(S5BundleHeader) +
                         (uint32_t)hdr->entry_count * (uint32_t)sizeof(S5BundleEntry);
    if (hdr->total_size < dir_bytes)
        return S5_CPU3_ERR_BAD_BUNDLE;

    /* Verify IEEE 802.3 CRC32 over header(hdr_crc32=0) + entries[0..entry_count) */
    S5BundleHeader hdr_zero = *hdr;
    hdr_zero.hdr_crc32 = 0u;
    uint32_t crc = 0xFFFFFFFFu;
    crc = s5_crc32_update(crc, (const uint8_t *)&hdr_zero, (uint32_t)sizeof(hdr_zero));
    crc = s5_crc32_update(crc, (const uint8_t *)entries,
                          (uint32_t)hdr->entry_count * (uint32_t)sizeof(S5BundleEntry));
    if ((~crc) != hdr->hdr_crc32)
        return S5_CPU3_ERR_BAD_BUNDLE;

    /* Fail-closed structural audit of all entries: bounds, alignment, overflow, overlap */
    for (uint32_t i = 0u; i < (uint32_t)hdr->entry_count; ++i) {
        uint32_t off_i = entries[i].data_off;
        uint32_t sz_i  = entries[i].data_size;
        if (entries[i].name[0] == '\0' || entries[i].name[15] != '\0')
            return S5_CPU3_ERR_BAD_BUNDLE;
        if (sz_i == 0u || sz_i > S5_C3_ELF_MAX_SIZE)
            return S5_CPU3_ERR_BAD_BUNDLE;
        if ((off_i & 15u) != 0u)
            return S5_CPU3_ERR_BAD_BUNDLE;
        if (off_i < dir_bytes)
            return S5_CPU3_ERR_BAD_BUNDLE;
        uint32_t end_i = off_i + sz_i;
        if (end_i <= off_i || end_i > hdr->total_size)
            return S5_CPU3_ERR_BAD_BUNDLE;

        for (uint32_t j = 0u; j < i; ++j) {
            uint32_t off_j = entries[j].data_off;
            uint32_t end_j = off_j + entries[j].data_size;
            if (!(end_i <= off_j || end_j <= off_i))
                return S5_CPU3_ERR_BAD_BUNDLE;
        }
    }
    return S5_CPU3_OK;
}

/* Read & validate the S5BD directory from either host mock buffer or A:/B:\S5_DK.BIN.
 * When reading from SD and out_fd != 0, returns with *out_fd STILL OPEN on success
 * (caller MUST close *out_fd immediately after reading payload); on failure closes FD. */
static int cpu3_open_and_read_dir(S5BundleHeader *out_hdr, S5BundleEntry *out_entries,
                                  uint32_t *out_fd, int *out_is_mem) {
    if (out_fd) *out_fd = 0u;
    if (out_is_mem) *out_is_mem = 0;

#ifdef S5_HOST_TEST
    if (s_host_bundle != 0) {
        if (s_host_bundle_sz == 0u)
            return S5_CPU3_ERR_NOT_FOUND;
        if (s_host_bundle_sz < (uint32_t)sizeof(S5BundleHeader))
            return S5_CPU3_ERR_BAD_BUNDLE;
        const uint8_t *src = s_host_bundle;
        uint8_t *hd = (uint8_t *)out_hdr;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(S5BundleHeader); ++i) hd[i] = src[i];
        if (out_hdr->magic != S5_BUNDLE_MAGIC ||
            out_hdr->version != S5_BUNDLE_VERSION ||
            out_hdr->entry_count == 0u ||
            out_hdr->entry_count > S5_BUNDLE_MAX_ENTRIES) {
            return S5_CPU3_ERR_BAD_BUNDLE;
        }
        uint32_t ent_bytes = (uint32_t)out_hdr->entry_count * (uint32_t)sizeof(S5BundleEntry);
        uint32_t dir_bytes = (uint32_t)sizeof(S5BundleHeader) + ent_bytes;
        if (dir_bytes > s_host_bundle_sz || out_hdr->total_size > s_host_bundle_sz)
            return S5_CPU3_ERR_BAD_BUNDLE;
        uint8_t *ed = (uint8_t *)out_entries;
        for (uint32_t i = 0u; i < ent_bytes; ++i) ed[i] = src[sizeof(S5BundleHeader) + i];
        int vrc = cpu3_validate_dir(out_hdr, out_entries);
        if (vrc != S5_CPU3_OK)
            return vrc;
        if (out_is_mem) *out_is_mem = 1;
        return S5_CPU3_OK;
    }
#endif

    if (!s_cpu3.initialized || s_cpu3.bundle_off == 0u || s_cpu3.bundle_off > 0x7FFFFFFFu)
        return S5_CPU3_ERR_NOT_FOUND;

    uint32_t fd = 0u;
    if (s5_file_open(cpu3_dk_path(), S5_FOPEN_READ, &fd) != S5_OK)
        return S5_CPU3_ERR_IO_OOM;

    if (s5_file_stream_seek(fd, (int32_t)s_cpu3.bundle_off, S5_SEEK_SET) != S5_OK) {
        s5_file_stream_close(fd);
        return S5_CPU3_ERR_NOT_FOUND;
    }

    uint32_t got = s5_file_stream_read(fd, out_hdr, (uint32_t)sizeof(S5BundleHeader));
    if (got == 0u) {
        s5_file_stream_close(fd);
        return S5_CPU3_ERR_NOT_FOUND; /* Plain S5_DK.BIN with no S5BD trailer */
    }
    if (got != (uint32_t)sizeof(S5BundleHeader)) {
        s5_file_stream_close(fd);
        return S5_CPU3_ERR_BAD_BUNDLE;
    }
    if (out_hdr->magic != S5_BUNDLE_MAGIC ||
        out_hdr->version != S5_BUNDLE_VERSION ||
        out_hdr->entry_count == 0u ||
        out_hdr->entry_count > S5_BUNDLE_MAX_ENTRIES) {
        s5_file_stream_close(fd);
        return S5_CPU3_ERR_BAD_BUNDLE;
    }

    uint32_t ent_bytes = (uint32_t)out_hdr->entry_count * (uint32_t)sizeof(S5BundleEntry);
    if (s5_file_stream_read(fd, out_entries, ent_bytes) != ent_bytes) {
        s5_file_stream_close(fd);
        return S5_CPU3_ERR_BAD_BUNDLE;
    }

    int vrc = cpu3_validate_dir(out_hdr, out_entries);
    if (vrc != S5_CPU3_OK) {
        s5_file_stream_close(fd);
        return vrc;
    }

    if (out_fd) {
        *out_fd = fd;
    } else {
        s5_file_stream_close(fd);
    }
    return S5_CPU3_OK;
}

int s5_cpu3_is_loader_present(void) {
#ifdef S5_HOST_TEST
    if (!s_host_state2) return 0;
    return (s_host_state2[1] == S5_C3_MAGIC) ? 1 : 0;
#else
    cpu3_dmb();
    uint32_t marker = *(const volatile uint32_t *)(uintptr_t)S5_C3_MARKER_PHYS;
    cpu3_dmb();
    return (marker == S5_C3_MAGIC) ? 1 : 0;
#endif
}

int32_t s5_cpu3_get_status(void) {
#ifdef S5_HOST_TEST
    if (!s_host_state2) return S5_C3_ST_IDLE;
    return (int32_t)s_host_state2[0];
#else
    cpu3_dmb();
    int32_t st = *(const volatile int32_t *)(uintptr_t)S5_C3_STATUS_PHYS;
    cpu3_dmb();
    return st;
#endif
}

int s5_cpu3_read_entry_dram(const char *name, uint16_t expected_type,
                            uint32_t *out_phys, uint32_t *out_size,
                            uint32_t *out_crc, void **out_alloc) {
    if (out_phys)  *out_phys  = 0u;
    if (out_size)  *out_size  = 0u;
    if (out_crc)   *out_crc   = 0u;
    if (out_alloc) *out_alloc = 0;
    if (!name || !name[0] || !out_phys || !out_size || !out_crc || !out_alloc)
        return S5_CPU3_ERR_NOT_FOUND;

    S5BundleHeader hdr;
    S5BundleEntry  entries[S5_BUNDLE_MAX_ENTRIES];
    uint32_t fd = 0u;
    int is_mem = 0;

    int rc = cpu3_open_and_read_dir(&hdr, entries, &fd, &is_mem);
    if (rc != S5_CPU3_OK)
        return rc;

    int match_idx = -1;
    for (uint32_t i = 0u; i < (uint32_t)hdr.entry_count; ++i) {
        if (expected_type != 0u && entries[i].type != expected_type)
            continue;
        if (cpu3_name_eq(entries[i].name, name)) {
            match_idx = (int)i;
            break;
        }
    }
    if (match_idx < 0) {
        if (!is_mem) s5_file_stream_close(fd);
        return S5_CPU3_ERR_NOT_FOUND;
    }

    uint32_t data_off  = entries[match_idx].data_off;
    uint32_t data_size = entries[match_idx].data_size;
    uint32_t data_crc  = entries[match_idx].crc32;

    /* 64 B alignment hits s5_file_stream_read()'s direct-DMA fast path and avoids
     * sharing a Cortex-A7 64 B cache line with adjacent heap metadata. */
    void *buf = s5_heap_alloc_for_owner(data_size, 64u, -1);
    if (!buf) {
        if (!is_mem) s5_file_stream_close(fd);
        return S5_CPU3_ERR_IO_OOM;
    }

    int read_ok = 0;
#ifdef S5_HOST_TEST
    if (is_mem) {
        uint8_t *dst = (uint8_t *)buf;
        const uint8_t *src = s_host_bundle + data_off;
        for (uint32_t i = 0u; i < data_size; ++i) dst[i] = src[i];
        read_ok = 1;
    }
#endif
    if (!is_mem) {
        uint32_t abs_off = s_cpu3.bundle_off + data_off;
        if (abs_off >= s_cpu3.bundle_off && abs_off <= 0x7FFFFFFFu &&
            s5_file_stream_seek(fd, (int32_t)abs_off, S5_SEEK_SET) == S5_OK) {
            if (s5_file_stream_read(fd, buf, data_size) == data_size)
                read_ok = 1;
        }
        /* Always close SD file immediately before CRC check or returning */
        s5_file_stream_close(fd);
    }

    if (!read_ok) {
        s5_heap_free(buf);
        return S5_CPU3_ERR_IO_OOM;
    }

    if (s5_crc32_fast((const uint8_t *)buf, data_size) != data_crc) {
        s5_heap_free(buf);
        return S5_CPU3_ERR_BAD_BUNDLE;
    }

    uint32_t phys = 0u;
#ifdef S5_HOST_TEST
    if (s_host_mock_phys != 0u) {
        phys = s_host_mock_phys;
        if (!s5_c3_phys_range_allowed(phys, data_size)) {
            s5_heap_free(buf);
            return S5_CPU3_ERR_BAD_PHYS;
        }
    } else {
        phys = (uint32_t)(uintptr_t)buf;
    }
    cpu3_dmb();
#else
    uint32_t raw_va = (uint32_t)(uintptr_t)buf;
    if (raw_va < 0x40000000u) {
        if (raw_va + data_size < raw_va || raw_va + data_size > 0x40000000u) {
            s5_heap_free(buf);
            return S5_CPU3_ERR_BAD_PHYS;
        }
        phys = raw_va | 0x80000000u;
    } else if (raw_va >= 0x80000000u) {
        phys = raw_va;
    } else {
        /* Reject 0x40000000..0x7FFFFFFF (Device MMIO / SRAM) BEFORE any D-cache op */
        s5_heap_free(buf);
        return S5_CPU3_ERR_BAD_PHYS;
    }
    if (!s5_c3_phys_range_allowed(phys, data_size)) {
        s5_heap_free(buf);
        return S5_CPU3_ERR_BAD_PHYS;
    }
    if (raw_va < 0x40000000u)
        s5_dcache_clean(raw_va, data_size);
    cpu3_dmb();
#endif

    *out_phys  = phys;
    *out_size  = data_size;
    *out_crc   = data_crc;
    *out_alloc = buf;
    return S5_CPU3_OK;
}

static void cpu3_release_stage2_buf_locked(void) {
    void *buf = __sync_lock_test_and_set(&s_cpu3.stage2_buf, (void *)0);
    s_cpu3.launch_in_flight = 0u;
    if (buf)
        s5_heap_free(buf);
}

void s5_cpu3_mark_healthy(void) {
    s5_mutex_lock(&s_cpu3_lock);
    s_cpu3.consecutive_fail   = 0u;
    s_cpu3.healthy_acked      = 1u;
    s_cpu3.launched_once      = 0u;
    s_cpu3.launch_in_flight   = 0u;
    s_cpu3.autostart_launched = 0u;
    s5_mutex_unlock(&s_cpu3_lock);
}

void s5_cpu3_cancel_launch(void) {
    s5_mutex_lock(&s_cpu3_lock);
    if (s_cpu3.launched_once && !s_cpu3.healthy_acked && s5_cpu3_get_status() >= 0)
        s_cpu3.launched_once = 0u;
    s5_mutex_unlock(&s_cpu3_lock);
}

void s5_cpu3_release_stage2_buf(void) {
    s5_mutex_lock(&s_cpu3_lock);
    cpu3_release_stage2_buf_locked();
    s5_mutex_unlock(&s_cpu3_lock);
}

int s5_cpu3_has_stage2_buf(void) {
    return (s_cpu3.stage2_buf != 0) ? 1 : 0;
}

void s5_cpu3_note_status(int32_t st) {
    if (st == S5_C3_ST_RUNNING || st < 0) {
        s5_mutex_lock(&s_cpu3_lock);
        s_cpu3.launch_in_flight = 0u;
        s5_mutex_unlock(&s_cpu3_lock);
    }
}

int s5_cpu3_is_launch_in_flight(void) {
    s5_mutex_lock(&s_cpu3_lock);
    int in_flight = 0;
    if (s_cpu3.launch_in_flight && s_cpu3.stage2_buf != 0) {
        int32_t st = s5_cpu3_get_status();
        if (st == S5_C3_ST_RUNNING || st < 0) {
            s_cpu3.launch_in_flight = 0u;
        } else if (st == S5_C3_ST_IDLE &&
                   (uint32_t)(s5_sys_tick_ms() - s_cpu3.launch_tick_ms) < 2500u) {
            in_flight = 1;
        }
    }
    s5_mutex_unlock(&s_cpu3_lock);
    return in_flight;
}

void s5_cpu3_clear_marker(void) {
#ifdef S5_HOST_TEST
    if (s_host_state2) {
        s_host_state2[1] = 0u;
        s_host_state2[0] = (uint32_t)S5_C3_ST_IDLE;
    }
#else
    *(volatile uint32_t *)(uintptr_t)S5_C3_MARKER_PHYS = 0u;
    cpu3_dmb();
    *(volatile int32_t *)(uintptr_t)S5_C3_STATUS_PHYS  = S5_C3_ST_IDLE;
    cpu3_dmb();
#endif
}

int s5_cpu3_was_autostart_launched(void) {
    return (s_cpu3.autostart_launched != 0u) ? 1 : 0;
}

static void cpu3_set_status_raw(int32_t st) {
#ifdef S5_HOST_TEST
    if (s_host_state2)
        s_host_state2[0] = (uint32_t)st;
#else
    *(volatile int32_t *)(uintptr_t)S5_C3_STATUS_PHYS = st;
    cpu3_dmb();
#endif
}

static int cpu3_launch_stage2_locked(const char *name, int is_autostart) {
    /* Retire autostart immediately so cpu3_autostart_tick() can never race a manual launch */
    s_cpu3.autostart_done = 1u;
    if (s_cpu3.autostart_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s5_sched_del_timer(s_cpu3.autostart_timer);
        s_cpu3.autostart_timer = S5_SCHED_INVALID_HANDLE;
    }

    int32_t st = s5_cpu3_get_status();
    if (st == S5_C3_ST_RUNNING) {
        if (s_cpu3.active_name[0] != '\0' && !cpu3_name_eq(s_cpu3.active_name, name))
            return S5_CPU3_ERR_BREAKER;
        s_cpu3.consecutive_fail   = 0u;
        s_cpu3.healthy_acked      = 1u;
        s_cpu3.launched_once      = 0u;
        s_cpu3.launch_in_flight   = 0u;
        s_cpu3.autostart_launched = is_autostart ? 1u : 0u;
        cpu3_release_stage2_buf_locked();
        return S5_CPU3_OK;
    }

    /* Protect stage2_buf while CPU3 s5ldr is still reading it via /dev/mem */
    if (s_cpu3.launch_in_flight && s_cpu3.stage2_buf != 0) {
        uint32_t now_ms = s5_sys_tick_ms();
        int same_name = (s_cpu3.active_name[0] == '\0' || cpu3_name_eq(s_cpu3.active_name, name));
        if (st == S5_C3_ST_IDLE && (uint32_t)(now_ms - s_cpu3.launch_tick_ms) < 2500u) {
            if (!same_name)
                return S5_CPU3_ERR_BREAKER;
            s_cpu3.autostart_launched = is_autostart ? 1u : 0u;
            return S5_CPU3_OK;
        }
        s_cpu3.launch_in_flight = 0u;
    }

    if (s_cpu3.launched_once) {
        if (st < 0 || !s_cpu3.healthy_acked) {
            if (s_cpu3.consecutive_fail < 255u)
                s_cpu3.consecutive_fail++;
        } else if (st == S5_C3_ST_IDLE) {
            s_cpu3.consecutive_fail = 0u;
        }
        s_cpu3.launched_once = 0u;
    }

    if (s_cpu3.consecutive_fail >= S5_CPU3_MAX_CONSEC_FAIL) {
        S5_LOG("[cpu3] launch refused: circuit breaker tripped\n");
        return S5_CPU3_ERR_BREAKER;
    }

    cpu3_release_stage2_buf_locked();

    uint32_t phys = 0u, size = 0u, crc = 0u;
    void *buf = 0;
    int rc = s5_cpu3_read_entry_dram(name, S5_BD_TYPE_C3_STAGE2, &phys, &size, &crc, &buf);
    if (rc != S5_CPU3_OK) {
        S5_LOG("[cpu3] bundle read/verify failed\n");
        return rc;
    }

    s_cpu3.stage2_buf = buf;

    S5Cpu3BootMsg msg;
    msg.magic     = S5_C3_MAGIC;
    msg.phys_addr = phys;
    msg.size      = size;
    msg.crc32     = crc;

    /* Clear stale negative crash status BEFORE ringing /dev/icc2 doorbell so
     * s5_net_poll() / s5_cpu3 cannot misread a prior failure code while s5ldr
     * is staging the fresh ELF. Restore prev_st if icc_write fails! */
    int32_t prev_st = st;
    if (prev_st < 0)
        cpu3_set_status_raw(S5_C3_ST_IDLE);

    int32_t wrc = s5_fw_icc_write(S5_C3_ICC_CH, &msg, (uint32_t)sizeof(msg), 100);
    if (wrc < 0) {
        if (prev_st < 0)
            cpu3_set_status_raw(prev_st);
        cpu3_release_stage2_buf_locked();
        S5_LOG("[cpu3] icc2 doorbell write failed\n");
        return S5_CPU3_ERR_IO_OOM;
    }

    uint32_t k = 0u;
    for (; k < 15u && name[k] != '\0'; ++k) s_cpu3.active_name[k] = name[k];
    s_cpu3.active_name[k]     = '\0';
    s_cpu3.autostart_launched = is_autostart ? 1u : 0u;
    s_cpu3.healthy_acked      = 0u;
    s_cpu3.launched_once      = 1u;
    s_cpu3.launch_in_flight   = 1u;
    s_cpu3.launch_tick_ms     = s5_sys_tick_ms();
    S5_LOG("[cpu3] stage2 doorbell sent\n");
    return S5_CPU3_OK;
}

int s5_cpu3_launch_stage2(const char *name) {
    if (!name || !name[0])
        return S5_CPU3_ERR_NOT_FOUND;

    if (!s5_cpu3_is_loader_present())
        return S5_CPU3_ERR_NO_LOADER;

    s5_mutex_lock(&s_cpu3_lock);
    int rc = cpu3_launch_stage2_locked(name, 0);
    s5_mutex_unlock(&s_cpu3_lock);
    return rc;
}

static void cpu3_autostart_tick(void *ctx, uint32_t now_ms) {
    (void)ctx;
    (void)now_ms;
    s5_mutex_lock(&s_cpu3_lock);
    if (!s_cpu3.initialized || s_cpu3.autostart_done || !s_cpu3.autostart_found ||
        s_cpu3.launch_in_flight || s5_cpu3_get_status() == S5_C3_ST_RUNNING) {
        if (s_cpu3.autostart_timer != S5_SCHED_INVALID_HANDLE) {
            (void)s5_sched_del_timer(s_cpu3.autostart_timer);
            s_cpu3.autostart_timer = S5_SCHED_INVALID_HANDLE;
        }
        s_cpu3.autostart_done = 1u;
        s5_mutex_unlock(&s_cpu3_lock);
        return;
    }

    if (s5_cpu3_is_loader_present()) {
        (void)cpu3_launch_stage2_locked(s_cpu3.autostart_name, 1);
        s5_mutex_unlock(&s_cpu3_lock);
        return;
    }

    if (++s_cpu3.autostart_polls >= S5_CPU3_AUTOSTART_MAX_POLLS) {
        if (s_cpu3.autostart_timer != S5_SCHED_INVALID_HANDLE) {
            (void)s5_sched_del_timer(s_cpu3.autostart_timer);
            s_cpu3.autostart_timer = S5_SCHED_INVALID_HANDLE;
        }
        s_cpu3.autostart_done = 1u;
    }
    s5_mutex_unlock(&s_cpu3_lock);
}

static int cpu3_find_autostart_entry(char out_name[16]) {
    S5BundleHeader hdr;
    S5BundleEntry  entries[S5_BUNDLE_MAX_ENTRIES];
    int is_mem = 0;
    if (cpu3_open_and_read_dir(&hdr, entries, 0, &is_mem) != S5_CPU3_OK)
        return 0;

    for (uint32_t i = 0u; i < (uint32_t)hdr.entry_count; ++i) {
        if (entries[i].type == S5_BD_TYPE_C3_STAGE2 &&
            (entries[i].flags & S5_BD_FLAG_AUTOSTART) != 0u) {
            for (uint32_t k = 0u; k < 16u; ++k) out_name[k] = entries[i].name[k];
            out_name[15] = '\0';
            return 1;
        }
    }
    return 0;
}

static void cpu3_autostart_probe_job(void *ctx) {
    (void)ctx;
    s5_mutex_lock(&s_cpu3_lock);
    int skip = (!s_cpu3.initialized || s_cpu3.autostart_done ||
                s_cpu3.launch_in_flight || s5_cpu3_get_status() == S5_C3_ST_RUNNING) ? 1 : 0;
    if (skip)
        s_cpu3.autostart_done = 1u;
    s5_mutex_unlock(&s_cpu3_lock);
    if (skip)
        return;

    /* Perform blocking SD bundle directory read outside s_cpu3_lock */
    char found_name[16];
    int found = cpu3_find_autostart_entry(found_name);

    s5_mutex_lock(&s_cpu3_lock);
    if (!found || !s_cpu3.initialized || s_cpu3.autostart_done ||
        s_cpu3.launch_in_flight || s5_cpu3_get_status() == S5_C3_ST_RUNNING) {
        s_cpu3.autostart_done = 1u;
        s5_mutex_unlock(&s_cpu3_lock);
        return;
    }

    for (uint32_t k = 0u; k < 16u; ++k) s_cpu3.autostart_name[k] = found_name[k];
    s_cpu3.autostart_name[15] = '\0';
    s_cpu3.autostart_found = 1u;
    if (s5_cpu3_is_loader_present()) {
        (void)cpu3_launch_stage2_locked(s_cpu3.autostart_name, 1);
        s5_mutex_unlock(&s_cpu3_lock);
        return;
    }

    s_cpu3.autostart_polls = 0u;
    s_cpu3.autostart_timer = s5_sched_add_timer(S5_CPU3_AUTOSTART_POLL_MS, cpu3_autostart_tick, 0);
    if (s_cpu3.autostart_timer == S5_SCHED_INVALID_HANDLE)
        s_cpu3.autostart_done = 1u;
    s5_mutex_unlock(&s_cpu3_lock);
}

void s5_cpu3_init(volatile S5BootstrapEnv *env) {
    uint8_t *p = (uint8_t *)&s_cpu3;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(s_cpu3); ++i) p[i] = 0u;
    s_cpu3.autostart_timer = S5_SCHED_INVALID_HANDLE;
    s5_mutex_init(&s_cpu3_lock);

    if (!env || env->magic != S5_DK_ENV_MAGIC || env->mod_size == 0u)
        return;

    uint32_t raw_off = (uint32_t)sizeof(S5DevKitHeader) + env->mod_size;
    if (raw_off < env->mod_size)
        return;
    uint32_t aligned_off = (raw_off + 3u) & ~3u;
    if (aligned_off < raw_off || aligned_off > 0x7FFFFFFFu)
        return;

    s_cpu3.drive_idx   = (env->drive_idx == 1u) ? 1u : 0u;
    s_cpu3.bundle_off  = aligned_off;
    s_cpu3.initialized = 1u;

    /* Deferred lazy probe so boot latency stays +0 ms and no timer runs unless AUTOSTART exists */
    (void)s5_sched_post_deferred(0u, S5_SCHED_PRIO_LOW, cpu3_autostart_probe_job, 0);
}

void s5_cpu3_shutdown(void) {
    s5_mutex_lock(&s_cpu3_lock);
    if (s_cpu3.autostart_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s5_sched_del_timer(s_cpu3.autostart_timer);
        s_cpu3.autostart_timer = S5_SCHED_INVALID_HANDLE;
    }
    cpu3_release_stage2_buf_locked();
    s_cpu3.initialized        = 0u;
    s_cpu3.autostart_done     = 1u;
    s_cpu3.autostart_found    = 0u;
    s_cpu3.autostart_launched = 0u;
    s_cpu3.launch_in_flight   = 0u;
    s5_mutex_unlock(&s_cpu3_lock);
}

void s5_cpu3_shutdown_poweroff(void) {
    /* Strictly pure-RAM teardown for dram_sleep: ZERO heap/sched locks or SD I/O.
     * Clear retained-DRAM C3LD marker + status so next warm power-on does not see stale state. */
    s5_cpu3_clear_marker();
    s_cpu3.stage2_buf         = 0;
    s_cpu3.autostart_timer    = S5_SCHED_INVALID_HANDLE;
    s_cpu3.initialized        = 0u;
    s_cpu3.autostart_done     = 1u;
    s_cpu3.autostart_found    = 0u;
    s_cpu3.autostart_launched = 0u;
    s_cpu3.launch_in_flight   = 0u;
}
