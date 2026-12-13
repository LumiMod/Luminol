/* Gyroflow Sidecar Logger Plugin: gyroflow.s5p (strict FAT32 8.3, Native ABI v3)
 *
 * Port of S5 Unlocker GYROFLOW.S5P (API v1.1) onto Luminol ABI v3.
 * Unlocker drained the 500 Hz IMU via host get_imu_sample() and buffered the
 * .gcsv in DRAM via its sidecar writer. Luminol has neither service, so this
 * port reads the firmware IMU ring directly (addresses recovered from the
 * S5UCORE.BIN host implementation, MC801 V2.90):
 *
 *   - Ring base pointer at [0x08A9DBF4]; head counter at base+0x1800;
 *     64 entries x 96 B. Entry fields (raw s32): +0x00 gx_raw, +0x04 gy_raw,
 *     +0x08 gz_raw, +0x24 ax_raw, +0x28 ay_raw, +0x2C az_raw.
 *   - ENU conversion identical to S5UCORE 0x07EE8118:
 *       gyro_out = ssat16(raw >> 15) with axis map (x=-r2, y=-r0, z=+r1)
 *       accel_out = ssat16(raw)      with axis map (x=-r0x28, y=+r0x24, z=+r0x2C)
 *   - Timestamp = sample_index * 2000 us (500.0 Hz), rebased at rec start.
 *
 * Recording is detected via the OSD movie-rec flag (0x0B3939D8, same global
 * cinhud uses) polled by a 20 ms sched timer. Samples are formatted into a
 * heap ring buffer and flushed to A:\GYRO\GYRO####.GCSV (strict 8.3) via the
 * FS stream API on rec stop (and opportunistically when the ring fills).
 * The clip filename is not available without a host clip-info service, so
 * files are sequential; rename to match your clip stem for Gyroflow.
 *
 * Calibrated FW 2.9 scales (unchanged from Unlocker):
 *   tscale = 0.000001        (microseconds; 500.0 Hz = 2,000 us/sample)
 *   gscale = 0.000571909489  (rad/s per LSB)
 *   ascale = 0.000061035156  (g per LSB; 1 / 16384)
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_GYRO                 0x4F525947u /* "GYRO" */

/* Verified MC801 V2.90 IMU ring + recording globals (from S5UCORE.BIN) */
#define VA_IMU_RING_PTR             0x08A9DBF4u /* u32: IMU ring base pointer */
#define VA_OSD_MOVIE_REC            0x0B3939D8u /* u8: 1 = actively recording movie */
#define IMU_HEAD_OFF                0x1800u     /* u32: producer sample counter */
#define IMU_ENTRY_BYTES             96u
#define IMU_RING_MASK               63u         /* 64 entries */
#define IMU_GX_OFF                  0x00u
#define IMU_GY_OFF                  0x04u
#define IMU_GZ_OFF                  0x08u
#define IMU_AX_OFF                  0x24u
#define IMU_AY_OFF                  0x28u
#define IMU_AZ_OFF                  0x2Cu

#define GYRO_RING_BYTES             (256u * 1024u) /* heap text ring (drained on stop) */
#define GYRO_FLUSH_BYTES            (32u * 1024u)  /* opportunistic mid-rec flush */
#define GYRO_TIMER_MS               20u            /* 50 Hz poll (10 samples/tick) */
#define GYRO_MAX_DRAIN_PER_TICK     64u

static const S5SysSvc   *s_sys   = 0;
static const S5UiSvc    *s_ui    = 0;
static const S5SchedSvc *s_sched = 0;
static const S5FsSvc    *s_fs    = 0;
static const S5HeapSvc  *s_heap  = 0;
static const S5KvSvc    *s_kvsvc = 0;
static S5KvHandle        s_kv    = S5_KV_INVALID_HANDLE;
static S5SchedHandle     s_timer = S5_SCHED_INVALID_HANDLE;

static int32_t   s_enabled    = 1;
static int32_t   s_orient_idx = 0; /* 0=XYZ 1=XZY 2=YXZ 3=YZX 4=ZXY 5=ZYX */
static uint8_t   s_deinited   = 0u;
static uint8_t   s_rec_was_on = 0u;
static uint8_t   s_has_t0     = 0u;
static uint32_t  s_t0_us      = 0u;
static uint32_t  s_next_idx   = 0u; /* next ring index to drain */
static uint32_t  s_samples    = 0u; /* total samples written this clip */
static uint32_t  s_clips      = 0u; /* completed clips this boot */
static uint32_t  s_file_seq   = 0u; /* next GYRO#### number */
static uint32_t  s_fd         = 0u;
static uint8_t   s_fd_open    = 0u;
static char     *s_ring       = 0;  /* heap text buffer */
static uint32_t  s_ring_len   = 0u; /* bytes buffered, not yet flushed */

static const char *const GYRO_ORIENT[6] = {
    "XYZ", "XZY", "YXZ", "YZX", "ZXY", "ZYX"
};

static inline uint8_t gy_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline int32_t gy_rd32s(uint32_t va) {
    return (int32_t)(*(const volatile uint32_t *)(uintptr_t)va);
}

static inline int16_t gy_ssat16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* ENU conversion identical to S5UCORE 0x07EE8118. */
static void gy_convert(const volatile uint8_t *e, int16_t gyro[3], int16_t accel[3]) {
    int32_t r0 = gy_rd32s((uint32_t)(uintptr_t)(e + IMU_GX_OFF));
    int32_t r1 = gy_rd32s((uint32_t)(uintptr_t)(e + IMU_GY_OFF));
    int32_t r2 = gy_rd32s((uint32_t)(uintptr_t)(e + IMU_GZ_OFF));
    int32_t a0 = gy_rd32s((uint32_t)(uintptr_t)(e + IMU_AX_OFF));
    int32_t a1 = gy_rd32s((uint32_t)(uintptr_t)(e + IMU_AY_OFF));
    int32_t a2 = gy_rd32s((uint32_t)(uintptr_t)(e + IMU_AZ_OFF));
    gyro[0]  = gy_ssat16((-r2) >> 15);
    gyro[1]  = gy_ssat16((-r0) >> 15);
    gyro[2]  = gy_ssat16((r1) >> 15);
    accel[0] = gy_ssat16(-a1);
    accel[1] = gy_ssat16(a0);
    accel[2] = gy_ssat16(a2);
}

static void gy_append_header(char *buf, uint32_t *pos, uint32_t cap) {
    int32_t oi = s_orient_idx;
    if (oi < 0 || oi >= 6) oi = 0;
    s5_str_append(buf, pos, cap, "GYROFLOW IMU LOG\n");
    s5_str_append(buf, pos, cap, "version,1.3\n");
    s5_str_append(buf, pos, cap, "id,Panasonic_DC-S5\n");
    s5_str_append(buf, pos, cap, "orientation,");
    s5_str_append(buf, pos, cap, GYRO_ORIENT[oi]);
    s5_str_append(buf, pos, cap, "\n");
    s5_str_append(buf, pos, cap, "note,Luminol_Gyroflow\n");
    s5_str_append(buf, pos, cap, "tscale,0.000001\n");
    s5_str_append(buf, pos, cap, "gscale,0.000571909489\n");
    s5_str_append(buf, pos, cap, "ascale,0.000061035156\n");
    s5_str_append(buf, pos, cap, "t,gx,gy,gz,ax,ay,az\n");
}

static int gy_open_file(void) {
    char path[24];
    uint32_t pos = 0u;
    s5_str_append(path, &pos, sizeof(path), "A:\\GYRO\\GYRO");
    uint32_t n = s_file_seq;
    char digs[4];
    digs[0] = (char)('0' + (n / 1000u) % 10u);
    digs[1] = (char)('0' + (n / 100u) % 10u);
    digs[2] = (char)('0' + (n / 10u) % 10u);
    digs[3] = (char)('0' + n % 10u);
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (pos < sizeof(path) - 1u) path[pos++] = digs[i];
    }
    s5_str_append(path, &pos, sizeof(path), ".GCSV");
    if (pos >= sizeof(path)) path[sizeof(path) - 1u] = '\0';
    else path[pos] = '\0';

    s_fd = 0u;
    if (s_fs->open(path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &s_fd) != 0)
        return -1;
    s_fd_open = 1u;
    s_file_seq++;
    if (s_file_seq > 9999u) s_file_seq = 0u;
    return 0;
}

static void gy_flush_ring(void) {
    if (!s_fd_open || !s_ring || s_ring_len == 0u) return;
    (void)s_fs->write(s_fd, s_ring, s_ring_len);
    s_ring_len = 0u;
}

static void gy_close_file(void) {
    if (!s_fd_open) return;
    gy_flush_ring();
    s_fs->close(s_fd);
    s_fd_open = 0u;
    s_fd = 0u;
}

static void gy_on_rec_start(void) {
    if (!s_enabled || !s_fs || !s_ring) return;
    gy_close_file();
    s_ring_len = 0u;
    s_samples  = 0u;
    s_has_t0   = 0u;
    s_t0_us    = 0u;
    uint32_t base = *(const volatile uint32_t *)(uintptr_t)VA_IMU_RING_PTR;
    if (base == 0u) return;
    s_next_idx = *(const volatile uint32_t *)(uintptr_t)(base + IMU_HEAD_OFF);
    if (gy_open_file() != 0) return;
    uint32_t pos = 0u;
    gy_append_header(s_ring, &pos, GYRO_RING_BYTES);
    s_ring_len = pos;
}

static void gy_on_rec_stop(void) {
    gy_close_file();
    s_clips++;
    s_ring_len = 0u;
    s_has_t0   = 0u;
}

static void gy_drain(void) {
    if (!s_fd_open || !s_ring) return;
    uint32_t base = *(const volatile uint32_t *)(uintptr_t)VA_IMU_RING_PTR;
    if (base == 0u) return;
    uint32_t head = *(const volatile uint32_t *)(uintptr_t)(base + IMU_HEAD_OFF);
    uint32_t avail = head - s_next_idx;
    if (avail > GYRO_MAX_DRAIN_PER_TICK) {
        /* Fell behind (menu open / long tick): skip stale samples, keep newest. */
        s_next_idx = head - GYRO_MAX_DRAIN_PER_TICK;
        avail = GYRO_MAX_DRAIN_PER_TICK;
    }
    for (uint32_t i = 0u; i < avail; ++i) {
        uint32_t idx = s_next_idx & IMU_RING_MASK;
        const volatile uint8_t *e =
            (const volatile uint8_t *)(uintptr_t)(base + idx * IMU_ENTRY_BYTES);
        int16_t gyro[3];
        int16_t accel[3];
        gy_convert(e, gyro, accel);
        uint32_t ts_us = s_next_idx * 2000u;
        if (!s_has_t0) {
            s_t0_us  = ts_us;
            s_has_t0 = 1u;
        }
        uint32_t dt_us = ts_us - s_t0_us;
        if (s_ring_len + 64u > GYRO_RING_BYTES) {
            gy_flush_ring();
            if (s_ring_len + 64u > GYRO_RING_BYTES) break; /* write failed; drop rest */
        }
        uint32_t pos = s_ring_len;
        s5_str_append_u32(s_ring, &pos, GYRO_RING_BYTES, dt_us);
        for (uint32_t a = 0u; a < 3u; ++a) {
            s5_str_append_ch(s_ring, &pos, GYRO_RING_BYTES, ',');
            s5_str_append_i32(s_ring, &pos, GYRO_RING_BYTES, (int32_t)gyro[a]);
        }
        for (uint32_t a = 0u; a < 3u; ++a) {
            s5_str_append_ch(s_ring, &pos, GYRO_RING_BYTES, ',');
            s5_str_append_i32(s_ring, &pos, GYRO_RING_BYTES, (int32_t)accel[a]);
        }
        s5_str_append_ch(s_ring, &pos, GYRO_RING_BYTES, '\n');
        s_ring_len = pos;
        s_samples++;
        s_next_idx++;
    }
    if (s_ring_len >= GYRO_FLUSH_BYTES)
        gy_flush_ring();
}

static void gy_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    (void)now_ms;
    if (s_deinited) return;
    uint8_t is_rec = (gy_rd8(VA_OSD_MOVIE_REC) == 1u) ? 1u : 0u;
    if (is_rec) {
        if (!s_rec_was_on) {
            s_rec_was_on = 1u;
            gy_on_rec_start();
        }
        gy_drain();
    } else if (s_rec_was_on) {
        s_rec_was_on = 0u;
        gy_on_rec_stop();
    }
}

static int32_t gy_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void gy_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    s_enabled = v ? 1 : 0;
    if (!s_enabled && s_rec_was_on) {
        s_rec_was_on = 0u;
        gy_on_rec_stop();
    }
}

static void gy_set_orient(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 5) v = 5;
    s_orient_idx = v;
}

static void gy_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    if (!s_enabled) {
        s5_str_append(buf, &pos, cap, "Paused");
        return;
    }
    if (s_rec_was_on) {
        s5_str_append(buf, &pos, cap, "REC ");
        s5_str_append_u32(buf, &pos, cap, s_samples);
        s5_str_append(buf, &pos, cap, " samples");
    } else {
        s5_str_append(buf, &pos, cap, "Standby (");
        s5_str_append_u32(buf, &pos, cap, s_clips);
        s5_str_append(buf, &pos, cap, " clips)");
    }
}

static void gy_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinited = 1u;
    s5_dmb_sy();
    if (s_sched && s_sched->del_timer && s_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s_sched->del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }
    /* Flush + close on hot-unload only; on power-off the FS is already gone. */
    if (reason == S5_DEINIT_UNLOAD) {
        gy_close_file();
    } else {
        s_fd_open = 0u;
        s_fd = 0u;
    }
    if (s_heap && s_heap->free && s_ring) {
        s_heap->free(s_ring);
        s_ring = 0;
    }
}

static int gy_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_fs    = (const S5FsSvc    *)ctx->query_service(S5_SVC_FS,    1u);
    s_heap  = (const S5HeapSvc  *)ctx->query_service(S5_SVC_HEAP,  1u);
    s_kvsvc = (const S5KvSvc    *)ctx->query_service(S5_SVC_KV,    1u);
    if (!s_sys || !s_ui || !s_sched || !s_fs || !s_heap)
        return -1;

    s_enabled    = 1;
    s_orient_idx = 0;
    s_deinited   = 0u;
    s_rec_was_on = 0u;
    s_has_t0     = 0u;
    s_t0_us      = 0u;
    s_next_idx   = 0u;
    s_samples    = 0u;
    s_clips      = 0u;
    s_file_seq   = 0u;
    s_fd         = 0u;
    s_fd_open    = 0u;
    s_ring       = 0;
    s_ring_len   = 0u;
    s_timer      = S5_SCHED_INVALID_HANDLE;

    s_kv = S5_KV_INVALID_HANDLE;
    if (s_kvsvc && s_kvsvc->open_self && s_kvsvc->get_i32) {
        s_kv = s_kvsvc->open_self();
        if (s_kv != S5_KV_INVALID_HANDLE) {
            int32_t v = 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.1", &v) == S5_KV_OK)
                s_enabled = v ? 1 : 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.2", &v) == S5_KV_OK && v >= 0 && v <= 5)
                s_orient_idx = v;
        }
    }

    s_ring = (char *)s_heap->alloc(GYRO_RING_BYTES, 64u);
    if (!s_ring)
        return -2;

    s_timer = s_sched->add_timer(GYRO_TIMER_MS, gy_timer_cb, 0);
    if (s_timer == S5_SCHED_INVALID_HANDLE) {
        gy_on_deinit(ctx, S5_DEINIT_UNLOAD);
        return -3;
    }

    S5UiHandle l1 = s_ui->add_l1_tab("Gyroflow", FOURCC_GYRO);
    if (l1 < 0) {
        gy_on_deinit(ctx, S5_DEINIT_UNLOAD);
        return -10;
    }

    static const S5UiItemSpec items[3] = {
        {
            .plugin_fourcc = FOURCC_GYRO, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Gyroflow Logging", .ctx = &s_enabled,
            .get_val = gy_get_i32, .set_val = gy_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_GYRO, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Orientation",
            .enum_labels = GYRO_ORIENT, .enum_count = 6u,
            .ctx = &s_orient_idx, .get_val = gy_get_i32, .set_val = gy_set_orient,
        },
        {
            .plugin_fourcc = FOURCC_GYRO, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "Status", .format_val = gy_fmt_status,
        },
    };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            gy_on_deinit(ctx, S5_DEINIT_UNLOAD);
            return -11;
        }
    }

    s_sys->trace_push('G');
    s_sys->log_str("[gyroflow] IMU sidecar logger ready\n");
    return 0;
}

static const S5PluginDesc g_gy_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "gyroflow",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = gy_on_register,
    .on_config_ready = 0,
    .on_deinit       = gy_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry"), used))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_gy_desc;
}
