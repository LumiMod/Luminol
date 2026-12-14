/* DFD field-data logger: dfdlog.s5p (strict FAT32 8.3)
 *
 * Records the camera's own DFD depth map plus the lens telemetry that explains
 * it, straight to the SD card, so calibration data can be collected outdoors
 * without a PC tether.
 *
 * What is written
 * ---------------
 *   A:\DFD\Dnnnn.BIN    fixed 384-byte records, little-endian
 *                       (B: instead when the camera booted from slot 2):
 *
 *     0   u32   magic "DFDR" (0x52444644)
 *     4   u16   record version (1)
 *     6   u16   record bytes (384)
 *     8   u32   sequence number
 *    12   u32   camera tick (ms)
 *    16   u32   focus distance (mm, 0x08B46B54)
 *    20   i16   aperture, APEX Q8 (0x08B44746; Av = 2*log2(N))
 *    22   u16   focal length, 0.1 mm (0x08B46BD4)
 *    24   u8    live-view display mode (0x08AA0CA7)
 *    25   u8    video-mode flag (0x0B397588 bit 2)
 *    26   u8    movie recording flag (0x0B3939D8)
 *    27   u8    annotation distance, 10 cm units (0 = none)
 *    28   u16   scene id (menu)
 *    30   u16   valid DFD cells (0..345)
 *    32   u8[345] 23x15 depth codes, 0x1F = no output
 *   377   u32   IEEE CRC32 over bytes 0..376
 *   381   u8[3] padding
 *
 * Why a plugin rather than PTP reads
 * ----------------------------------
 *   The WPD path needs a cable and a PC in the room. This logger runs on the
 *   camera, samples at a fixed interval and appends to the SD card, so the
 *   operator can walk around outside and annotate distances from the menu.
 *
 * Safety model
 * ------------
 *   1. Display/data only: no firmware hooks, no encoder, no EEPROM/NAND.
 *   2. SD writes happen only from the scheduler's low-priority deferred job or
 *      from an explicit user action - never from the render path.
 *   3. On POWER_OFF nothing is flushed or closed (the core documents
 *      S5_DEINIT_POWER_OFF as "no SD I/O"); at most the last few records of a
 *      session are lost.
 *   4. Recording does not start by itself: the toggle is not persisted.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_DFDL                 0x4C444644u /* "DFDL" */
#define DFDL_REC_MAGIC              0x52444644u /* "DFDR" */
#define DFDL_REC_VERSION            1u
#define DFDL_REC_BYTES              384u
#define DFDL_CRC_OFF                377u
#define DFDL_MAP_OFF                32u

#define VA_LV_MODE_U8               0x08AA0CA7u
#define VA_OSD_STATE_BASE           0x0B392E90u
#define VA_OSD_SCREEN_ID            0x0B392E98u
#define VA_VIDEO_MODE_U8            0x0B397588u
#define VA_MOVIE_REC_U8             0x0B3939D8u

#define VA_DFD_MAP_BASE             0x08B317F8u
#define DFDL_MAP_W                  23
#define DFDL_MAP_H                  15
#define DFDL_MAP_STRIDE             48u
#define DFDL_MAP_CELL_OFF           1u

#define VA_LENS_FOCUS_DIST          0x08B46B54u
#define VA_LENS_APEX                0x08B44746u
#define VA_LENS_FOCAL_01MM          0x08B46BD4u

#define DFDL_BUF_RECS               16u   /* 16 x 384 B = 6 KiB RAM staging */
#define DFDL_FLUSH_MIN              8u    /* write once this many are queued (~3 KiB) */
/* Never drain the whole ring in one s5_sched callback: the tick budget is a
 * hard 4 ms and the budget check can only run after the callback returns. Four
 * records (1.5 KiB, four s5_fs->write calls) stay well inside it; the timer
 * posts a job every sample, so the remainder drains within a few beats. */
#define DFDL_FLUSH_MAX_PER_JOB      4u
#define DFDL_ERR_STREAK_MAX         3u    /* stop after this many failed writes */

static const S5SysSvc   *s_sys   = 0;
static const S5UiSvc    *s_ui    = 0;
static const S5FsSvc    *s_fs    = 0;
static const S5SchedSvc *s_sched = 0;
static const S5KvSvc    *s_kv    = 0;
static S5KvHandle        s_kv_h  = S5_KV_INVALID_HANDLE;

static S5UiHandle   s_hud      = S5_UI_INVALID_HANDLE;
static S5SchedHandle s_timer   = S5_SCHED_INVALID_HANDLE;

static int32_t  s_recording  = 0;
static int32_t  s_interval_i = 1;    /* 0=100 1=200 2=500 3=1000 ms */
static int32_t  s_label_cm    = 0;    /* annotation distance in cm (0 = none) */
static int32_t  s_scene      = 0;

static uint32_t s_fd        = 0u;
static uint8_t  s_fd_open   = 0u;
static uint32_t s_session   = 0u;
static volatile uint32_t s_seq;
static volatile uint32_t s_dropped;
static volatile uint32_t s_skipped;
static volatile uint32_t s_written;
static volatile uint32_t s_err;
static uint32_t          s_err_streak; /* consecutive failed record writes */
static volatile uint32_t s_head;
static volatile uint32_t s_tail;
static volatile uint32_t s_count;
static volatile uint8_t s_deinited = 0u; /* read by sched/UI, set by unload */

static uint8_t s_buf[DFDL_BUF_RECS][DFDL_REC_BYTES];

static void dfdl_stop(int flush_now);

static const uint32_t DFDL_INTERVALS[4] = { 100u, 200u, 500u, 1000u };

static uint8_t dfdl_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static uint16_t dfdl_rd16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static uint32_t dfdl_rd32(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

static void dfdl_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void dfdl_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t dfdl_crc32(const uint8_t *d, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= d[i];
        for (uint32_t k = 0u; k < 8u; ++k)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    return c ^ 0xFFFFFFFFu;
}

/* "D0001" from a session number, no libc. */
static void dfdl_session_tag(uint32_t n, char *dst) {
    if (n < 1u) n = 1u;
    if (n > 9999u) n = 9999u;
    dst[0] = 'D';
    dst[1] = (char)('0' + (n / 1000u) % 10u);
    dst[2] = (char)('0' + (n / 100u) % 10u);
    dst[3] = (char)('0' + (n / 10u) % 10u);
    dst[4] = (char)('0' + n % 10u);
    dst[5] = '\0';
}

static void dfdl_append(char *buf, uint32_t cap, uint32_t *pos, const char *s) {
    while (*s && *pos + 1u < cap) buf[(*pos)++] = *s++;
    buf[*pos] = '\0';
}

static void dfdl_append_u32(char *buf, uint32_t cap, uint32_t *pos, uint32_t v) {
    char tmp[11];
    uint32_t n = 0u;
    if (v == 0u) { dfdl_append(buf, cap, pos, "0"); return; }
    while (v && n < sizeof(tmp)) { tmp[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n && *pos + 1u < cap) buf[(*pos)++] = tmp[--n];
    buf[*pos] = '\0';
}

static void dfdl_map_sync(void) {
    if (s_sys && s_sys->dcache_clean_inv)
        s_sys->dcache_clean_inv(VA_DFD_MAP_BASE,
                                (uint32_t)DFDL_MAP_H * 2u * DFDL_MAP_STRIDE);
}

static void dfdl_lens_sync(void) {
    if (s_sys && s_sys->dcache_clean_inv) {
        s_sys->dcache_clean_inv(VA_LENS_FOCUS_DIST, 4u);
        s_sys->dcache_clean_inv(VA_LENS_APEX, 2u);
        s_sys->dcache_clean_inv(VA_LENS_FOCAL_01MM, 2u);
    }
}

/* Live view in the clean state (no stock menu / dialog / blackout / Luminol
 * panel). Samples outside it would only duplicate stale depth data. */
static int dfdl_live_view_ok(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open()) return 0;
    if (dfdl_rd8(VA_LV_MODE_U8) == 2u) return 0;
    if (s5_mmio_rd16(VA_OSD_SCREEN_ID) != 0x1001u) return 0;
    if (dfdl_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        dfdl_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        dfdl_rd8(VA_OSD_STATE_BASE + 2u) != 0u) return 0;
    if (s5_mmio_rd16(VA_OSD_STATE_BASE + 4u) != 0u) return 0;
    if (dfdl_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        dfdl_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u) return 0;
    return 1;
}

static void dfdl_fill_record(uint8_t *p) {
    for (uint32_t i = 0u; i < DFDL_REC_BYTES; ++i) p[i] = 0u;

    dfdl_map_sync();
    dfdl_lens_sync();

    uint32_t valid = 0u;
    uint8_t *m = p + DFDL_MAP_OFF;
    for (int32_t r = 0; r < DFDL_MAP_H; ++r) {
        for (int32_t c = 0; c < DFDL_MAP_W; ++c) {
            uint8_t v = dfdl_rd8(VA_DFD_MAP_BASE +
                                 (uint32_t)(r * 2) * DFDL_MAP_STRIDE +
                                 DFDL_MAP_CELL_OFF + (uint32_t)c * 2u);
            m[(uint32_t)r * DFDL_MAP_W + (uint32_t)c] = v;
            if (v != 0x1Fu && v <= 0x1Eu) ++valid;
        }
    }

    uint32_t tick = (s_sys && s_sys->tick_ms) ? s_sys->tick_ms() : 0u;

    dfdl_put32(p + 0u,  DFDL_REC_MAGIC);
    dfdl_put16(p + 4u,  DFDL_REC_VERSION);
    dfdl_put16(p + 6u,  (uint16_t)DFDL_REC_BYTES);
    dfdl_put32(p + 8u,  s_seq);
    dfdl_put32(p + 12u, tick);
    dfdl_put32(p + 16u, dfdl_rd32(VA_LENS_FOCUS_DIST));
    dfdl_put16(p + 20u, dfdl_rd16(VA_LENS_APEX));
    dfdl_put16(p + 22u, dfdl_rd16(VA_LENS_FOCAL_01MM));
    p[24] = dfdl_rd8(VA_LV_MODE_U8);
    p[25] = (uint8_t)(dfdl_rd8(VA_VIDEO_MODE_U8) & 0x04u);
    p[26] = dfdl_rd8(VA_MOVIE_REC_U8);
    p[27] = (uint8_t)(s_label_cm < 0 ? 0 :
                      (s_label_cm > 2000 ? 200 :
                       ((s_label_cm + 5) / 10)));   /* cm -> 10 cm units */
    dfdl_put16(p + 28u, (uint16_t)(s_scene < 0 ? 0 : (s_scene > 999 ? 999 : s_scene)));
    dfdl_put16(p + 30u, (uint16_t)valid);
    dfdl_put32(p + DFDL_CRC_OFF, dfdl_crc32(p, DFDL_CRC_OFF));
    ++s_seq;
}

static void dfdl_flush(uint32_t max_recs) {
    if (!s_fd_open || !s_fs || !s_fs->write) return;

    uint32_t done = 0u;
    while (s_count > 0u && done < max_recs) {
        uint32_t idx = s_tail;
        int rc = s_fs->write(s_fd, s_buf[idx], DFDL_REC_BYTES);
        if (rc != 0) {
            ++s_err;
            if (s_err_streak < 0xFFFFFFFFu) ++s_err_streak;
            break;
        }
        s_err_streak = 0u;
        s_tail = (idx + 1u) % DFDL_BUF_RECS;
        --s_count;
        ++s_written;
        ++done;
    }
}

static void dfdl_flush_job(void *ctx) {
    (void)ctx;
    if (s_deinited) return;
    if (s_count >= DFDL_FLUSH_MIN)
        dfdl_flush(DFDL_FLUSH_MAX_PER_JOB);

    /* A removed / full card would otherwise retry forever and keep the ring
     * full, dropping every new sample behind a frozen "错 N" counter. Stop
     * cleanly instead; the records already on the card stay valid. */
    if (s_err_streak >= DFDL_ERR_STREAK_MAX && s_recording) {
        dfdl_stop(0);
        if (s_ui && s_ui->toast)
            s_ui->toast("SD 写入失败，采集已停止", 2400u);
    }
}

static void dfdl_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    if (s_deinited || !s_recording) return;

    if (!dfdl_live_view_ok()) { ++s_skipped; return; }

    if (s_count >= DFDL_BUF_RECS) {
        ++s_dropped;
    } else {
        uint32_t idx = s_head;
        dfdl_fill_record(s_buf[idx]);
        s_head = (idx + 1u) % DFDL_BUF_RECS;
        ++s_count;
    }

    /* Post even when the ring is full: an earlier post may have failed or the
     * write may need retrying, and without a job the ring would stay stuck. */
    if (s_count >= DFDL_FLUSH_MIN && s_sched && s_sched->post_deferred)
        (void)s_sched->post_deferred(0u, S5_SCHED_PRIO_LOW, dfdl_flush_job, 0);
}

static int dfdl_arm_timer(void) {
    if (!s_sched || !s_sched->add_timer) return -1;
    if (s_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s_sched->del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }
    uint32_t iv = DFDL_INTERVALS[(s_interval_i < 0) ? 0 :
                                 (s_interval_i > 3 ? 3 : s_interval_i)];
    s_timer = s_sched->add_timer(iv, dfdl_timer_cb, 0);
    return (s_timer == S5_SCHED_INVALID_HANDLE) ? -1 : 0;
}

static void dfdl_disarm_timer(void) {
    if (s_sched && s_sched->del_timer && s_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s_sched->del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }
}

static void dfdl_close_file(void) {
    if (s_fd_open && s_fs && s_fs->close) {
        s_fs->close(s_fd);
        s_fd_open = 0u;
    }
}

static int dfdl_open_session(void) {
    if (!s_fs || !s_fs->open) return -1;

    uint32_t base = s_session;
    if (s_kv && s_kv_h != S5_KV_INVALID_HANDLE && s_kv->get_u32)
        (void)s_kv->get_u32(s_kv_h, "sess", &base);

    char path[24];
    char tag[8];
    /* A: first, then B:. The Stage-1 loader and the Core plugin loader both
     * fall back to B:\MODS, so a camera booted from slot 2 must log to B: as
     * well; writing unconditionally to A: would fail on that card. One open
     * attempt per drive: an open error means the slot is absent, protected or
     * full, and trying 60 more names there cannot help. */
    for (uint32_t drive = 0u; drive < 2u; ++drive) {
        uint32_t sess = base;
        for (uint32_t tries = 0u; tries < 60u; ++tries) {
            sess = (sess >= 9999u) ? 1u : (sess + 1u);
            dfdl_session_tag(sess, tag);
            path[0] = (char)('A' + (char)drive);
            path[1] = ':'; path[2] = '\\';
            path[3] = 'D'; path[4] = 'F'; path[5] = 'D'; path[6] = '\\';
            for (uint32_t i = 0u; i < 5u; ++i) path[7u + i] = tag[i]; /* "D0001" */
            path[12] = '.'; path[13] = 'B'; path[14] = 'I'; path[15] = 'N';
            path[16] = '\0';

            /* R1: validate the dynamically built 8.3 path before touching SD.
             * The builder is fixed, so a rejection is a code fault, not a
             * user-recoverable condition. */
            if (s_fs->validate_83 && s_fs->validate_83(path) != 0)
                return -1;

            if (s_fs->file_exists && s_fs->file_exists(path)) continue;

            uint32_t fd = 0u;
            int rc = s_fs->open(path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &fd);
            if (rc == 0) {
                s_fd = fd;
                s_fd_open = 1u;
                s_session = sess;
                if (s_kv && s_kv_h != S5_KV_INVALID_HANDLE && s_kv->set_u32)
                    (void)s_kv->set_u32(s_kv_h, "sess", sess);
                return 0;
            }
            break;
        }
    }
    return -1;
}

static void dfdl_start(void) {
    if (s_recording) return;
    if (!s_sys || !s_fs) return;

    s_seq = 0u; s_dropped = 0u; s_skipped = 0u; s_written = 0u; s_err = 0u;
    s_err_streak = 0u;
    s_head = 0u; s_tail = 0u; s_count = 0u;

    if (dfdl_open_session() != 0) {
        ++s_err;
        if (s_ui && s_ui->toast) s_ui->toast("采集启动失败：SD 写入不可用", 2200u);
        return;
    }
    s_recording = 1;
    if (dfdl_arm_timer() != 0) {
        /* All scheduler timer slots are owned by other plugins: do not claim
         * to record when no sample can ever be taken. */
        dfdl_stop(0);
        if (s_ui && s_ui->toast) s_ui->toast("采集启动失败：定时器不可用", 2400u);
        return;
    }
    if (s_ui && s_ui->toast) s_ui->toast("DFD 采集已开始", 1500u);
}

static void dfdl_stop(int flush_now) {
    uint8_t was = (uint8_t)s_recording;
    s_recording = 0;
    dfdl_disarm_timer();
    if (flush_now) dfdl_flush(DFDL_BUF_RECS);
    dfdl_close_file();
    /* On deinit the UI is already quiesced/shut down; do not touch UI state
     * from the teardown path. */
    if (was && !s_deinited && s_ui && s_ui->toast)
        s_ui->toast("DFD 采集已停止", 1500u);
}

/* ---------------- menu items ---------------- */

static int32_t dfdl_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void dfdl_set_recording(void *ctx, int32_t v) {
    (void)ctx;
    if (v) dfdl_start();
    else   dfdl_stop(1);
}

static void dfdl_set_interval(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v > 3) v = 3;
    *(int32_t *)ctx = v;
    if (s_recording && dfdl_arm_timer() != 0) {
        dfdl_stop(1);
        if (s_ui && s_ui->toast) s_ui->toast("采样定时器不可用，采集已停止", 2400u);
    }
}

static void dfdl_set_label(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v > 2000) v = 2000;
    v = (v / 10) * 10;
    *(int32_t *)ctx = v;
}

static void dfdl_set_scene(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v > 999) v = 999;
    *(int32_t *)ctx = v;
}

static void dfdl_action_flush(void *ctx) {
    (void)ctx;
    dfdl_flush(DFDL_BUF_RECS);
    if (s_ui && s_ui->toast) s_ui->toast("缓冲区已写入", 1200u);
}

static void dfdl_status_text(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!buf || cap < 8u) return;
    uint32_t p = 0u;
    buf[0] = '\0';
    if (!s_recording && s_written == 0u && s_seq == 0u) {
        dfdl_append(buf, cap, &p, "未开始");
        return;
    }
    dfdl_append(buf, cap, &p, "帧 ");
    dfdl_append_u32(buf, cap, &p, s_written + s_count);
    dfdl_append(buf, cap, &p, " 丢 ");
    dfdl_append_u32(buf, cap, &p, s_dropped);
    dfdl_append(buf, cap, &p, " 跳 ");
    dfdl_append_u32(buf, cap, &p, s_skipped);
    if (s_err) {
        dfdl_append(buf, cap, &p, " 错 ");
        dfdl_append_u32(buf, cap, &p, s_err);
    }
    if (s_fd_open) {
        char tag[8];
        dfdl_session_tag(s_session, tag);
        dfdl_append(buf, cap, &p, " ");
        dfdl_append(buf, cap, &p, tag);
    }
}

static void dfdl_fmt_warning(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    dfdl_append(buf, cap, &p, "调试工具，普通用户请勿开启");
}

static const char *const DFDL_INTERVAL_LABELS[4] = {
    "100 ms", "200 ms", "500 ms", "1000 ms",
};

/* ---------------- HUD ---------------- */

static void dfdl_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinited || !s_recording || !s_ui || !s_ui->gfx_fill_rrect) return;
    if (vp_w < 200 || vp_h < 160) return;
    if (!dfdl_live_view_ok()) return;
    s_ui->gfx_fill_rrect(vp_w - 24, 12, 12, 12, 3, 0xE0303000u | 210u);
}

/* ---------------- lifecycle ---------------- */

static int dfdl_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_fs    = (const S5FsSvc    *)ctx->query_service(S5_SVC_FS,    1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_kv    = (const S5KvSvc    *)ctx->query_service(S5_SVC_KV,    1u);
    if (!s_sys || !s_ui || !s_ui->register_hud || !s_ui->add_l1_tab ||
        !s_ui->register_item || !s_fs || !s_sched)
        return -1;

    if (s_kv && s_kv->open_self) s_kv_h = s_kv->open_self();

    s_recording  = 0;
    s_interval_i = 1;
    s_label_cm    = 0;
    s_scene      = 0;
    s_deinited   = 0u;
    s_fd_open    = 0u;
    s_timer      = S5_SCHED_INVALID_HANDLE;
    s_hud        = S5_UI_INVALID_HANDLE;

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_DFDL,
        .name          = "DFD Logger REC Dot",
        .refresh_ms    = 500u,
        .ctx           = 0,
        .on_render     = dfdl_hud_render,
        .on_key        = 0,
    };
    s_hud = s_ui->register_hud(&hud_spec);
    if (s_hud >= 0 && s_ui->set_hud_visible)
        (void)s_ui->set_hud_visible(s_hud, 1);

    S5UiHandle l1 = s_ui->add_l1_tab("DFD采集(调试)", FOURCC_DFDL);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[7] = {
        {
            .plugin_fourcc = FOURCC_DFDL, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "开始采集",
            .ctx = &s_recording, .get_val = dfdl_get_i32, .set_val = dfdl_set_recording,
        },
        {
            .plugin_fourcc = FOURCC_DFDL, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "采样间隔",
            .enum_labels = DFDL_INTERVAL_LABELS, .enum_count = 4u,
            .ctx = &s_interval_i, .get_val = dfdl_get_i32, .set_val = dfdl_set_interval,
        },
        {
            .plugin_fourcc = FOURCC_DFDL, .item_id = 3u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "标注距离",
            .int_min = 0, .int_max = 2000, .int_step = 10, .int_fast_step = 100,
            .int_unit = "cm",
            .ctx = &s_label_cm, .get_val = dfdl_get_i32, .set_val = dfdl_set_label,
        },
        {
            .plugin_fourcc = FOURCC_DFDL, .item_id = 4u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "场景编号",
            .int_min = 0, .int_max = 999, .int_step = 1, .int_fast_step = 10,
            .ctx = &s_scene, .get_val = dfdl_get_i32, .set_val = dfdl_set_scene,
        },
        {
            .plugin_fourcc = FOURCC_DFDL, .item_id = 5u, .kind = S5_UI_ACTION,
            .flags = S5_UI_FLAG_NONE,
            .label = "立即写入",
            .ctx = 0, .on_action = dfdl_action_flush,
        },
        {
            .plugin_fourcc = FOURCC_DFDL, .item_id = 6u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
            .label = "采集状态",
            .ctx = 0, .format_val = dfdl_status_text,
        },
        {
            .plugin_fourcc = FOURCC_DFDL, .item_id = 7u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_NONE,
            .label = "使用警告",
            .ctx = 0, .format_val = dfdl_fmt_warning,
        },
    };
    for (uint32_t i = 0u; i < 7u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) return -11;
    }

    if (s_sys->log_str)
        s_sys->log_str("[dfdlog] DFD field logger ready (A:/B: DFD\\Dnnnn.BIN)\n");
    return 0;
}

static void dfdl_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinited = 1u;
    s5_dmb_sy(); /* publish the stop flag before touching timer/file state */
    /* Do not call set_hud_visible() here. Both Core paths have already removed
     * this plugin's HUD: hot-unload runs s5_ui_rollback_owner() before
     * on_deinit(), and core_shutdown()/power-off run s5_ui_shutdown() first.
     * set_hud_visible() would call ui_commit_now() -> s5_fw_commit_ui() after
     * the renderer is closed. */
    s_hud = S5_UI_INVALID_HANDLE;

    if (reason == S5_DEINIT_UNLOAD) {
        dfdl_stop(1);
    } else {
        /* POWER_OFF: no SD I/O by contract (see file header). The open fd is
         * simply abandoned with the unmounted FS; at most the last buffered
         * records are lost.
         *
         * Core has already run s5_sched_shutdown_poweroff() before invoking
         * plugin deinit, so never call s5_sched_del_timer() here: it takes the
         * unbounded s_sched_lock and can deadlock the power-off path. Clear the
         * local handle only. */
        s_recording = 0;
        s_timer = S5_SCHED_INVALID_HANDLE;
    }
}

static const S5PluginDesc g_dfdl_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "dfdlog",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = dfdl_on_register,
    .on_config_ready = 0,
    .on_deinit       = dfdl_on_deinit,
};

const S5PluginDesc *s5_plugin_entry(void)
    __attribute__((section(".text.s5_plugin_entry")));
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_dfdl_desc;
}

