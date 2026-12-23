/* Luminol iOS High-Speed BUDP Gallery Plugin: galios.s5p (strict FAT32 8.3)
 *
 * Ultra-fast wireless photo browsing, EXIF+GPS inspection, streaming preview,
 * and lossless full-resolution JPG/RAW download for Luminol-iOS:
 *   - Control Plane  : Framed LE binary protocol ("LGL1") on TCP :5588
 *   - LAN Discovery  : Broadcast/unicast probe ("LGLD") on UDP :5589
 *   - Data Plane     : S5NetSvc v3 Reliable Bulk-UDP (BUDP, ~8.5 MiB/s lossless)
 *                      with 2 x 512 KiB double-buffered DRAM slabs + deferred SD
 *                      pre-read + automatic TCP fallback if BUDP is absent.
 *   - Fast Previews  :
 *       1) On-camera DRAM LRU Thumbnail Cache (96 x 24 KiB) + Batch BUDP burst
 *          (up to 24 EXIF thumbnails in ONE single BUDP transfer!)
 *       2) On-camera DRAM LRU EXIF+GPS Cache (256 entries) parsing exposure
 *          parameters, lens model, and exact WGS-84 coordinates in < 5 ms
 *       3) 128 KiB fast first chunk (~18 ms time-to-first-scanline) followed by
 *          512 KiB pipelined chunks for incremental streaming preview
 *       4) RW2 embedded JpgFromRaw (tag 0x002E) preview extraction (~1 MiB vs 40 MiB RAW)
 *   - Strict Zero-Overhead when OFF (default OFF): 0 net refcount, 0 heap, 0 timers.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"
#include "galios_inc/s5_gal_proto.h"
#include "galios_inc/s5_gal_exif.h"
#include "galios_inc/s5_gal_store.h"

/* Freestanding struct-copy helpers (zero external libc dependencies) */
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = (uint8_t)c;
    return dst;
}

#define FOURCC_GALIOS            0x494C4147u /* "GALI" */
#define VA_FW_PHYS_KEY_GATE      0x066BFD22u
#define VA_FW_ECO_TIMER_RESET    0x06844DD4u
#define VA_FW_ECO_5MIN_RESET     0x066BE4AEu

#define GAL_RX_BUF_CAP           2048u
#define GAL_TCP_TX_CAP           8192u
#define GAL_TCP_FALLBACK_SLICE   2048u
#define GAL_SD_PREREAD_SLICE     (128u * 1024u)
#define GAL_TIMER_MS             500u
#define GAL_KEEP_AWAKE_MS        20000u

/* ============================================================================
 * Bilingual Translation Table (Prefix: "gal.", mandatory EN + ZH)
 * ============================================================================ */
static const S5TrEntry k_gal_tr[] = {
    TRANSLATION("gal.dlg.no_net.m",   S5_LANG_EN, "CPU3 s5netd not found.\nFlash S5___V29_DEVKIT_NET.bin\nto enable Wi-Fi & BUDP."),
    TRANSLATION("gal.dlg.no_net.m",   S5_LANG_ZH, "未检测到 CPU3 网络桥接 (s5netd)\n请刷入 S5___V29_DEVKIT_NET.bin\n以启用 Wi-Fi 与 BUDP 高速相册。"),
    TRANSLATION("gal.dlg.no_net.t",   S5_LANG_EN, "NET Base FW Required"),
    TRANSLATION("gal.dlg.no_net.t",   S5_LANG_ZH, "需要 NET 底座固件"),
    TRANSLATION("gal.dlg.ok",         S5_LANG_EN, "OK"),
    TRANSLATION("gal.dlg.ok",         S5_LANG_ZH, "知道了"),
    TRANSLATION("gal.item.addr",      S5_LANG_EN, "Server Addr"),
    TRANSLATION("gal.item.addr",      S5_LANG_ZH, "服务地址"),
    TRANSLATION("gal.item.ap",        S5_LANG_EN, "Standalone 5G AP"),
    TRANSLATION("gal.item.ap",        S5_LANG_ZH, "独立 5G 热点"),
    TRANSLATION("gal.item.client",    S5_LANG_EN, "iOS Client"),
    TRANSLATION("gal.item.client",    S5_LANG_ZH, "客户端状态"),
    TRANSLATION("gal.item.en",        S5_LANG_EN, "Gallery Server"),
    TRANSLATION("gal.item.en",        S5_LANG_ZH, "相册服务"),
    TRANSLATION("gal.item.perf",      S5_LANG_EN, "Auto High-Speed"),
    TRANSLATION("gal.item.perf",      S5_LANG_ZH, "自动高速 Wi-Fi"),
    TRANSLATION("gal.item.rescan",    S5_LANG_EN, "Rescan SD Cards"),
    TRANSLATION("gal.item.rescan",    S5_LANG_ZH, "重新扫描 SD 卡"),
    TRANSLATION("gal.item.stats",     S5_LANG_EN, "BUDP & Cache"),
    TRANSLATION("gal.item.stats",     S5_LANG_ZH, "传输与缓存"),
    TRANSLATION("gal.st.conn_budp",   S5_LANG_EN, "Connected (BUDP)"),
    TRANSLATION("gal.st.conn_budp",   S5_LANG_ZH, "已连接 (BUDP)"),
    TRANSLATION("gal.st.conn_tcp",    S5_LANG_EN, "Connected (TCP)"),
    TRANSLATION("gal.st.conn_tcp",    S5_LANG_ZH, "已连接 (TCP)"),
    TRANSLATION("gal.st.idle",        S5_LANG_EN, "Waiting for iOS"),
    TRANSLATION("gal.st.idle",        S5_LANG_ZH, "等待 iOS 连接"),
    TRANSLATION("gal.st.off",         S5_LANG_EN, "OFF (0 overhead)"),
    TRANSLATION("gal.st.off",         S5_LANG_ZH, "已关闭 (零开销)"),
    TRANSLATION("gal.st.starting",    S5_LANG_EN, "Starting..."),
    TRANSLATION("gal.st.starting",    S5_LANG_ZH, "正在启动..."),
    TRANSLATION("gal.st.wait_wifi",   S5_LANG_EN, "Waiting for Wi-Fi..."),
    TRANSLATION("gal.st.wait_wifi",   S5_LANG_ZH, "等待 Wi-Fi 就绪..."),
    TRANSLATION("gal.tab",            S5_LANG_EN, "iOS Gallery"),
    TRANSLATION("gal.tab",            S5_LANG_ZH, "iOS 相册"),
    TRANSLATION("gal.toast.no_net",   S5_LANG_EN, "NET base FW required"),
    TRANSLATION("gal.toast.no_net",   S5_LANG_ZH, "需要刷入 NET 底座固件"),
    TRANSLATION("gal.toast.off",      S5_LANG_EN, "iOS Gallery OFF"),
    TRANSLATION("gal.toast.off",      S5_LANG_ZH, "iOS 相册服务已关闭"),
    TRANSLATION("gal.toast.on",       S5_LANG_EN, "iOS Gallery ON (:5588)"),
    TRANSLATION("gal.toast.on",       S5_LANG_ZH, "iOS 相册服务已开启 (:5588)"),
    TRANSLATION("gal.toast.rescan",   S5_LANG_EN, "SD catalog rescanned"),
    TRANSLATION("gal.toast.rescan",   S5_LANG_ZH, "SD 卡相册索引已刷新"),
};

/* ============================================================================
 * Server & Streaming State (Compact static .bss; all large slabs in s5_heap)
 * ============================================================================ */

#define GAL_STREAM_IDLE         0u
#define GAL_STREAM_THUMB_READY  1u /* tx_buf[0] holds packed thumb batch, waiting STREAM_GO */
#define GAL_STREAM_ASSET_WAIT   2u /* chunk 0 pre-read in tx_buf[0], waiting STREAM_GO */
#define GAL_STREAM_ASSET_RUN    3u /* active double-buffered BUDP or TCP asset stream */

typedef struct {
    uint8_t  mode;             /* GAL_STREAM_* */
    uint8_t  xport;            /* GAL_XPORT_TCP or GAL_XPORT_BUDP */
    uint8_t  tx_slot;          /* Current transmitting slab (0 or 1) */
    uint8_t  tx_busy;          /* 1 = CPU3 BUDP TX currently in flight */
    uint8_t  cancel_pending;   /* 1 = client sent CMD_CANCEL while TX in flight */
    uint8_t  preread_active;   /* 1 = deferred job is reading next chunk */
    uint8_t  preread_slot;     /* Explicit slot (0/1) owned by deferred preread job */
    uint8_t  waiting_preread;  /* 1 = TX finished before preread completed */
    uint8_t  file_eof;
    uint8_t  pad0;
    uint16_t req_id;

    uint32_t fd;
    uint8_t  fd_open;
    uint8_t  pad1[3];
    uint32_t total_size;
    uint32_t file_rem;         /* Bytes remaining to read from fd */
    uint32_t first_chunk_sz;
    uint32_t next_chunk_sz;
    uint32_t base_xfer_id;
    uint32_t total_chunks;
    uint32_t cur_chunk;

    /* 2 x 512 KiB 64B-aligned DRAM slabs in s5_heap */
    uint8_t *tx_buf[2];
    uint32_t filled[2];        /* Ready bytes in tx_buf[i] */
    uint32_t xfer_id[2];       /* Assigned BUDP xfer_id for tx_buf[i] */
    uint32_t target_len[2];    /* Target byte length for slot currently being pre-read */
    uint32_t tcp_sent_off;     /* Progress offset when in GAL_XPORT_TCP fallback */
} GalStream;

typedef struct {
    int32_t  listener_id;
    int32_t  conn_id;
    int32_t  disc_udp_id;
    int32_t  budp_id;
    uint16_t budp_port;
    uint16_t client_budp_port;
    uint32_t peer_ip_be;
    uint16_t peer_tcp_port;
    uint8_t  budp_opened;
    uint8_t  client_hello;
    uint8_t  client_use_budp;
    uint8_t  net_ref_held;
    uint8_t  perf_boosted;
    uint8_t  ap_started;

    uint32_t next_xfer_id;
    uint32_t last_activity_ms;
    uint32_t tx_total_kb;
    uint32_t last_speed_kbps;

    /* TCP RX reassembly & TX ring buffer */
    uint8_t  rx_buf[GAL_RX_BUF_CAP];
    uint32_t rx_len;
    uint8_t  tcp_tx[GAL_TCP_TX_CAP];
    uint32_t tcp_tx_len;
    uint32_t tcp_tx_off;

    /* Pending async batch-thumb job state */
    uint8_t  batch_active;
    uint8_t  batch_count;
    uint8_t  batch_idx;
    uint8_t  batch_packed;
    uint16_t batch_req_id;
    uint16_t pad_b;
    uint32_t batch_off;
    uint32_t batch_ids[GAL_THUMB_BATCH_MAX];

    GalStream strm;
} GalServer;

static S5CoreApi        s_api_store;
static const S5CoreApi *s_api        = 0;
static S5KvHandle       s_kv         = S5_KV_INVALID_HANDLE;
static S5SchedHandle    s_timer      = S5_SCHED_INVALID_HANDLE;
static int32_t          s_enable     = 0; /* Default OFF -> zero overhead */
static int32_t          s_auto_perf  = 1; /* Auto High-Speed Wi-Fi while connected */
static int32_t          s_ap_en      = 0; /* Optional standalone 5 GHz AP */
static uint8_t          s_running    = 0u;
static uint8_t          s_tearing_down = 0u;

static GalStore         s_store;
static GalServer        s_srv;

/* ============================================================================
 * Small Formatting & Hardware Keep-Awake Helpers
 * ============================================================================ */

static uint32_t gal_now_ms(void) {
    return (s_api && s_api->tick_ms) ? s_api->tick_ms() : 0u;
}

static uint32_t gal_append_str(char *dst, uint32_t pos, uint32_t cap, const char *s) {
    if (!dst || !s || cap == 0u) return pos;
    while (*s && pos + 1u < cap) dst[pos++] = *s++;
    dst[pos] = '\0';
    return pos;
}

static uint32_t gal_append_u32(char *dst, uint32_t pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u && n < 10u) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    }
    while (n > 0u && pos + 1u < cap) dst[pos++] = tmp[--n];
    if (cap > 0u) dst[pos] = '\0';
    return pos;
}

static uint32_t gal_append_ipv4(char *dst, uint32_t pos, uint32_t cap, uint32_t ip_be) {
    uint8_t b0 = (uint8_t)(ip_be & 0xFFu);
    uint8_t b1 = (uint8_t)((ip_be >> 8) & 0xFFu);
    uint8_t b2 = (uint8_t)((ip_be >> 16) & 0xFFu);
    uint8_t b3 = (uint8_t)((ip_be >> 24) & 0xFFu);
    pos = gal_append_u32(dst, pos, cap, b0);
    pos = gal_append_str(dst, pos, cap, ".");
    pos = gal_append_u32(dst, pos, cap, b1);
    pos = gal_append_str(dst, pos, cap, ".");
    pos = gal_append_u32(dst, pos, cap, b2);
    pos = gal_append_str(dst, pos, cap, ".");
    pos = gal_append_u32(dst, pos, cap, b3);
    return pos;
}

static void gal_keep_awake_tick(void) {
#ifndef S5_HOST_TEST
    if (s_srv.conn_id < 0) return;
    uint32_t now = gal_now_ms();
    if (now - s_srv.last_activity_ms > GAL_KEEP_AWAKE_MS) return;
    typedef int (*phys_gate_fn)(void);
    typedef void (*eco_rst_fn)(void);
    phys_gate_fn gate = (phys_gate_fn)(uintptr_t)(VA_FW_PHYS_KEY_GATE | 1u);
    if (gate() != 0) return;
    ((eco_rst_fn)(uintptr_t)(VA_FW_ECO_TIMER_RESET | 1u))();
    ((eco_rst_fn)(uintptr_t)(VA_FW_ECO_5MIN_RESET | 1u))();
#endif
}

/* ============================================================================
 * TCP Control Frame Buffered TX
 * ============================================================================ */

static void gal_tcp_flush(void) {
    if (!s_api || !s_api->net_tcp_send || s_srv.conn_id < 0) return;
    while (s_srv.tcp_tx_off < s_srv.tcp_tx_len) {
        uint32_t rem = s_srv.tcp_tx_len - s_srv.tcp_tx_off;
        if (rem > 2048u) rem = 2048u;
        int rc = s_api->net_tcp_send(s_srv.conn_id, s_srv.tcp_tx + s_srv.tcp_tx_off, rem);
        if (rc > 0) {
            uint32_t adv = (uint32_t)rc;
            if (adv > rem) adv = rem;
            s_srv.tcp_tx_off += adv;
        } else {
            break;
        }
    }
    if (s_srv.tcp_tx_off >= s_srv.tcp_tx_len) {
        s_srv.tcp_tx_off = 0u;
        s_srv.tcp_tx_len = 0u;
    } else if (s_srv.tcp_tx_off > 0u) {
        uint32_t rem = s_srv.tcp_tx_len - s_srv.tcp_tx_off;
        for (uint32_t i = 0u; i < rem; ++i) s_srv.tcp_tx[i] = s_srv.tcp_tx[s_srv.tcp_tx_off + i];
        s_srv.tcp_tx_off = 0u;
        s_srv.tcp_tx_len = rem;
    }
}

static int gal_tcp_queue_frame(uint8_t type, uint8_t flags, uint16_t req_id,
                               const void *payload, uint32_t plen) {
    if (s_srv.conn_id < 0) return -1;
    gal_tcp_flush();
    uint32_t need = GAL_FRAME_HDR_SZ + plen;
    if (need > GAL_TCP_TX_CAP - s_srv.tcp_tx_len) return -2;
    gal_encode_hdr(s_srv.tcp_tx + s_srv.tcp_tx_len, type, flags, req_id, plen);
    if (plen > 0u && payload) {
        const uint8_t *src = (const uint8_t *)payload;
        uint8_t *dst = s_srv.tcp_tx + s_srv.tcp_tx_len + GAL_FRAME_HDR_SZ;
        for (uint32_t i = 0u; i < plen; ++i) dst[i] = src[i];
    }
    s_srv.tcp_tx_len += need;
    gal_tcp_flush();
    return 0;
}

static void gal_send_err(uint16_t req_id, uint8_t status) {
    uint8_t p[4] = { status, 0u, 0u, 0u };
    (void)gal_tcp_queue_frame(GAL_RSP_ERR, 0u, req_id, p, sizeof(p));
}

/* ============================================================================
 * Wi-Fi High-Speed Performance Mode & Optional Standalone AP Helpers
 * ============================================================================ */

static void gal_apply_perf(int enable_fast) {
    if (!s_api || !s_api->net_wifi_ctrl || !s_api->net_is_enabled || !s_api->net_is_enabled())
        return;
    if (enable_fast && !s_srv.perf_boosted) {
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode  = S5_NET_WIFI_MODE_PERF;
        req.flags = S5_NET_WIFI_F_HIGH_SPEED;
        if (s_api->net_wifi_ctrl(&req) == S5_NET_OK)
            s_srv.perf_boosted = 1u;
    } else if (!enable_fast && s_srv.perf_boosted) {
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode  = S5_NET_WIFI_MODE_PERF;
        req.flags = 0u;
        (void)s_api->net_wifi_ctrl(&req);
        s_srv.perf_boosted = 0u;
    }
}

static void gal_apply_ap(int enable_ap) {
    if (!s_api || !s_api->net_wifi_ctrl || !s_api->net_is_enabled || !s_api->net_is_enabled())
        return;
    if (enable_ap && !s_srv.ap_started) {
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode    = S5_NET_WIFI_MODE_AP;
        req.channel = 36u; /* 5 GHz non-DFS VHT80 */
        req.flags   = 0u;  /* Auto WPA3-SAE / WPA2 */
        req.ipv4_be = 0u;  /* Default 192.168.54.1 */
        const char *ssid = "Luminol-S5-Gal";
        const char *psk  = "12345678";
        for (uint32_t i = 0u; ssid[i] && i < 31u; ++i) req.ssid[i] = ssid[i];
        for (uint32_t i = 0u; psk[i] && i < 63u; ++i)  req.psk[i]  = psk[i];
        if (s_api->net_wifi_ctrl(&req) == S5_NET_OK)
            s_srv.ap_started = 1u;
    } else if (!enable_ap && s_srv.ap_started) {
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode = S5_NET_WIFI_MODE_STOP;
        (void)s_api->net_wifi_ctrl(&req);
        s_srv.ap_started = 0u;
    }
}

/* ============================================================================
 * Double-Buffered BUDP + TCP-Fallback Streaming Engine
 * ============================================================================ */

static void gal_stream_close_fd(GalStream *st) {
    if (st->fd_open && s_api && s_api->file_close) {
        s_api->file_close(st->fd);
    }
    st->fd = 0u;
    st->fd_open = 0u;
}

static void gal_stream_reset(int force_clear_busy) {
    GalStream *st = &s_srv.strm;
    gal_stream_close_fd(st);
    st->mode            = GAL_STREAM_IDLE;
    st->cancel_pending  = 0u;
    st->preread_active  = 0u;
    st->waiting_preread = 0u;
    st->file_eof        = 0u;
    st->filled[0]       = 0u;
    st->filled[1]       = 0u;
    st->target_len[0]   = 0u;
    st->target_len[1]   = 0u;
    st->tcp_sent_off    = 0u;
    if (force_clear_busy) st->tx_busy = 0u;
    s_srv.batch_active  = 0u;
}

static uint32_t gal_next_xfer_id(void) {
    s_srv.next_xfer_id++;
    if (s_srv.next_xfer_id == 0u) s_srv.next_xfer_id = 1u;
    return s_srv.next_xfer_id;
}

static void gal_stream_kick_preread(void);
static void gal_stream_submit_current(void);

/* Deferred sliced SD reader (<= 128 KiB per tick) so CPU0 UI stays buttery smooth */
static void gal_preread_job(void *ctx) {
    (void)ctx;
    GalStream *st = &s_srv.strm;
    if (!s_running || s_tearing_down || st->cancel_pending || !st->preread_active || !st->fd_open) {
        st->preread_active = 0u;
        return;
    }
    uint8_t slot = st->preread_slot;
    if (!st->tx_buf[slot] || st->filled[slot] >= st->target_len[slot] || st->file_rem == 0u) {
        st->preread_active = 0u;
        if (st->waiting_preread && !st->tx_busy) {
            st->waiting_preread = 0u;
            gal_stream_submit_current();
        }
        return;
    }

    uint32_t want = st->target_len[slot] - st->filled[slot];
    if (want > GAL_SD_PREREAD_SLICE) want = GAL_SD_PREREAD_SLICE;
    if (want > st->file_rem) want = st->file_rem;

    uint32_t nr = (s_api && s_api->file_read)
                ? s_api->file_read(st->fd, st->tx_buf[slot] + st->filled[slot], want)
                : 0u;
    if (nr > 0u) {
        st->filled[slot] += nr;
        st->file_rem     -= nr;
    }
    if (nr == 0u || st->file_rem == 0u) {
        st->file_eof = 1u;
        gal_stream_close_fd(st);
    }

    if (st->filled[slot] < st->target_len[slot] && !st->file_eof && s_api && s_api->sched_post_deferred) {
        if (s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_preread_job, 0) == 0)
            return;
    }

    st->preread_active = 0u;
    if (st->waiting_preread && !st->tx_busy) {
        st->waiting_preread = 0u;
        gal_stream_submit_current();
    }
}

static void gal_stream_kick_preread(void) {
    GalStream *st = &s_srv.strm;
    if (st->preread_active || st->file_eof || !st->fd_open || st->file_rem == 0u) return;
    if (st->cur_chunk + 1u >= st->total_chunks) return;
    uint8_t nxt = st->tx_slot ^ 1u;
    if (!st->tx_buf[nxt] || st->filled[nxt] > 0u) return;

    uint32_t csz = (st->file_rem < st->next_chunk_sz) ? st->file_rem : st->next_chunk_sz;
    st->preread_slot    = nxt;
    st->target_len[nxt] = csz;
    st->xfer_id[nxt]    = st->base_xfer_id + st->cur_chunk + 1u;
    st->preread_active  = 1u;
    if (s_api && s_api->sched_post_deferred &&
        s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_preread_job, 0) == 0) {
        return;
    }
    /* Synchronous fallback if deferred queue is full */
    while (st->preread_active) gal_preread_job(0);
}

static void gal_stream_pump_tcp(void) {
    GalStream *st = &s_srv.strm;
    if (st->mode != GAL_STREAM_ASSET_RUN || st->xport != GAL_XPORT_TCP) return;
    if (s_srv.conn_id < 0 || st->cancel_pending) {
        gal_stream_reset(1);
        return;
    }

    uint8_t cur = st->tx_slot;
    uint32_t len = st->filled[cur];
    if (len == 0u) return;

    for (uint32_t iter = 0u; iter < 4u && st->tcp_sent_off < len; ++iter) {
        gal_tcp_flush();
        uint32_t free_sp = GAL_TCP_TX_CAP - s_srv.tcp_tx_len;
        if (free_sp < GAL_FRAME_HDR_SZ + 8u + 512u) break;
        uint32_t slice = len - st->tcp_sent_off;
        if (slice > GAL_TCP_FALLBACK_SLICE) slice = GAL_TCP_FALLBACK_SLICE;
        if (slice > free_sp - GAL_FRAME_HDR_SZ - 8u) slice = free_sp - GAL_FRAME_HDR_SZ - 8u;

        /* Frame payload: [u32 xfer_id][u32 offset_in_chunk][bytes...] */
        uint8_t *dst = s_srv.tcp_tx + s_srv.tcp_tx_len;
        gal_encode_hdr(dst, GAL_EVT_TCP_CHUNK, 0u, st->req_id, 8u + slice);
        gal_wr_u32le(dst + GAL_FRAME_HDR_SZ + 0u, st->xfer_id[cur]);
        gal_wr_u32le(dst + GAL_FRAME_HDR_SZ + 4u, st->tcp_sent_off);
        const uint8_t *src = st->tx_buf[cur] + st->tcp_sent_off;
        for (uint32_t i = 0u; i < slice; ++i) dst[GAL_FRAME_HDR_SZ + 8u + i] = src[i];
        s_srv.tcp_tx_len += GAL_FRAME_HDR_SZ + 8u + slice;
        st->tcp_sent_off += slice;
        gal_tcp_flush();
    }

    if (st->tcp_sent_off >= len) {
        s_srv.tx_total_kb += (len + 512u) >> 10;
        st->filled[cur]   = 0u;
        st->tcp_sent_off  = 0u;
        st->cur_chunk++;
        if (st->cur_chunk >= st->total_chunks) {
            uint8_t done[8];
            gal_wr_u32le(done + 0u, st->base_xfer_id);
            gal_wr_u32le(done + 4u, GAL_ST_OK);
            (void)gal_tcp_queue_frame(GAL_EVT_CHUNK_DONE, 0u, st->req_id, done, sizeof(done));
            gal_stream_reset(1);
            return;
        }
        st->tx_slot ^= 1u;
        if (st->filled[st->tx_slot] == 0u && !st->preread_active && st->fd_open) {
            /* Read next chunk into tx_slot synchronously if preread wasn't scheduled */
            uint32_t csz = (st->file_rem < st->next_chunk_sz) ? st->file_rem : st->next_chunk_sz;
            uint32_t nr = s_api->file_read(st->fd, st->tx_buf[st->tx_slot], csz);
            st->filled[st->tx_slot]  = nr;
            st->xfer_id[st->tx_slot] = st->base_xfer_id + st->cur_chunk;
            st->file_rem -= nr;
            if (nr == 0u || st->file_rem == 0u) {
                st->file_eof = 1u;
                gal_stream_close_fd(st);
            }
        }
        if (st->filled[st->tx_slot] > 0u) gal_stream_kick_preread();
    }
}

static void gal_stream_submit_current(void) {
    GalStream *st = &s_srv.strm;
    if (st->mode != GAL_STREAM_ASSET_RUN || st->tx_busy) return;
    if (st->cancel_pending) {
        gal_stream_reset(1);
        return;
    }

    uint8_t cur = st->tx_slot;
    if (st->preread_active && st->preread_slot == cur) {
        st->waiting_preread = 1u;
        return;
    }
    if (st->filled[cur] == 0u) {
        if (st->preread_active) {
            st->waiting_preread = 1u;
            return;
        }
        gal_stream_reset(1);
        return;
    }

    if (st->xport == GAL_XPORT_TCP) {
        gal_stream_kick_preread();
        gal_stream_pump_tcp();
        return;
    }

    if (!s_api || !s_api->net_budp_send_phys || s_srv.budp_id < 0 || !s_srv.budp_opened ||
        s_srv.client_budp_port == 0u || !st->tx_buf[cur]) {
        gal_send_err(st->req_id, GAL_ST_ERR_IO);
        gal_stream_reset(1);
        return;
    }

    S5NetBudpXfer x;
    memset(&x, 0, sizeof(x));
    x.phys_addr    = (uint32_t)(uintptr_t)st->tx_buf[cur];
    x.len          = st->filled[cur];
    x.peer_ipv4_be = s_srv.peer_ip_be;
    x.peer_port    = s_srv.client_budp_port;
    x.token        = st->xfer_id[cur];
    x.timeout_ms   = 8000u;

    int rc = s_api->net_budp_send_phys(s_srv.budp_id, &x);
    if (rc == S5_NET_OK) {
        st->tx_busy = 1u;
        s_srv.last_activity_ms = gal_now_ms();
        /* Zero-bubble pipeline: while CPU3 sends tx_buf[cur], CPU0 pre-reads tx_buf[cur^1]! */
        gal_stream_kick_preread();
    } else {
        gal_send_err(st->req_id, GAL_ST_ERR_BUSY);
        gal_stream_reset(1);
    }
}

static void on_budp_ev(void *ctx, int32_t bid, uint32_t ev, const S5NetBudpDone *done) {
    (void)ctx;
    if (bid != s_srv.budp_id) return;
    if (ev == S5_NET_EV_BUDP_OPENED) {
        s_srv.budp_opened = 1u;
        s_srv.budp_port   = (s_api && s_api->net_budp_get_port) ? s_api->net_budp_get_port(bid) : 0u;
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) s_api->ui_invalidate();
        return;
    }
    if (ev == S5_NET_EV_BUDP_CLOSED) {
        s_srv.budp_opened = 0u;
        s_srv.budp_port   = 0u;
        s_srv.budp_id     = -1;
        gal_stream_reset(1);
        return;
    }
    if (ev == S5_NET_EV_BUDP_TX_DONE && done) {
        GalStream *st = &s_srv.strm;
        st->tx_busy = 0u;
        s_srv.last_activity_ms = gal_now_ms();

        if (st->cancel_pending) {
            gal_stream_reset(1);
            return;
        }
        if (done->bytes_or_err < 0) {
            uint8_t errp[8];
            gal_wr_u32le(errp + 0u, done->token);
            gal_wr_u32le(errp + 4u, GAL_ST_ERR_IO);
            (void)gal_tcp_queue_frame(GAL_EVT_CHUNK_DONE, 0u, st->req_id, errp, sizeof(errp));
            gal_stream_reset(1);
            return;
        }

        uint32_t sent_b = (uint32_t)done->bytes_or_err;
        s_srv.tx_total_kb += (sent_b + 512u) >> 10;
        if (done->elapsed_ms > 0u) {
            /* KB/s = bytes / ms */
            s_srv.last_speed_kbps = sent_b / done->elapsed_ms;
        }

        st->filled[st->tx_slot] = 0u;
        st->cur_chunk++;
        if (st->cur_chunk >= st->total_chunks) {
            gal_stream_reset(1);
            return;
        }
        st->tx_slot ^= 1u;
        if (st->preread_active && st->preread_slot == st->tx_slot) {
            st->waiting_preread = 1u;
        } else if (st->filled[st->tx_slot] > 0u) {
            gal_stream_submit_current();
        } else {
            gal_stream_reset(1);
        }
    }
}

/* ============================================================================
 * Batch Thumbnail Builder (Deferred so SD bursts never stall UI/RTOS)
 * ============================================================================ */

static void gal_batch_thumb_job(void *ctx) {
    (void)ctx;
    if (!s_running || s_tearing_down || !s_srv.batch_active || s_srv.conn_id < 0) {
        s_srv.batch_active = 0u;
        return;
    }
    GalStream *st = &s_srv.strm;
    uint8_t *slab = st->tx_buf[0];
    if (!slab) {
        s_srv.batch_active = 0u;
        gal_send_err(s_srv.batch_req_id, GAL_ST_ERR_OOM);
        return;
    }

    uint32_t cold_reads = 0u;
    while (s_srv.batch_idx < s_srv.batch_count) {
        uint32_t oid = s_srv.batch_ids[s_srv.batch_idx];
        uint32_t rem = GAL_STREAM_CHUNK_SZ - s_srv.batch_off;
        if (rem < 8u + 1024u) break; /* Slab full for this single BUDP burst */

        /* Check DRAM cache first (0 ms); only count cold SD reads toward per-tick yield budget */
        uint32_t tlen = gal_store_cache_get_thumb(&s_store, oid, slab + s_srv.batch_off + 8u, rem - 8u);
        if (tlen == 0u) {
            tlen = gal_store_probe_and_thumb(&s_store, oid, 0, slab + s_srv.batch_off + 8u, rem - 8u);
            cold_reads++;
        }
        gal_wr_u32le(slab + s_srv.batch_off + 0u, oid);
        gal_wr_u32le(slab + s_srv.batch_off + 4u, tlen);
        s_srv.batch_off += 8u + tlen;
        s_srv.batch_packed++;
        s_srv.batch_idx++;

        if (cold_reads >= 4u && s_srv.batch_idx < s_srv.batch_count &&
            s_api && s_api->sched_post_deferred) {
            if (s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_batch_thumb_job, 0) == 0)
                return;
        }
    }

    s_srv.batch_active = 0u;
    uint8_t use_budp = (s_srv.client_use_budp && s_srv.budp_opened && s_srv.client_budp_port != 0u)
                     ? GAL_XPORT_BUDP : GAL_XPORT_TCP;
    uint32_t xid = gal_next_xfer_id();

    st->mode           = GAL_STREAM_THUMB_READY;
    st->xport          = use_budp;
    st->req_id         = s_srv.batch_req_id;
    st->tx_slot        = 0u;
    st->total_size     = s_srv.batch_off;
    st->first_chunk_sz = s_srv.batch_off;
    st->next_chunk_sz  = s_srv.batch_off;
    st->base_xfer_id   = xid;
    st->total_chunks   = 1u;
    st->cur_chunk      = 0u;
    st->filled[0]      = s_srv.batch_off;
    st->xfer_id[0]     = xid;
    st->tcp_sent_off   = 0u;

    /* RSP_THUMB_BATCH: [u8 status][u8 xport][u16 packed_count][u32 total_bytes][u32 xfer_id] = 12 B */
    uint8_t rsp[12];
    rsp[0] = GAL_ST_OK;
    rsp[1] = use_budp;
    gal_wr_u16le(rsp + 2u, s_srv.batch_packed);
    gal_wr_u32le(rsp + 4u, s_srv.batch_off);
    gal_wr_u32le(rsp + 8u, xid);
    (void)gal_tcp_queue_frame(GAL_RSP_THUMB_BATCH, 0u, s_srv.batch_req_id, rsp, sizeof(rsp));
}

/* ============================================================================
 * TCP Control Command Dispatcher
 * ============================================================================ */

static void gal_handle_hello(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request: [u16 proto_ver][u16 client_budp_port][u32 client_flags] (8 B) */
    uint16_t cli_port  = (plen >= 4u) ? gal_rd_u16le(p + 2u) : 0u;
    uint32_t cli_flags = (plen >= 8u) ? gal_rd_u32le(p + 4u) : 0u;

    s_srv.client_hello     = 1u;
    s_srv.client_budp_port = cli_port;
    s_srv.client_use_budp  = ((cli_flags & GAL_CLI_F_USE_BUDP) && cli_port != 0u && s_srv.budp_opened) ? 1u : 0u;

    if (s_auto_perf || (cli_flags & GAL_CLI_F_REQ_HIGH_SPEED))
        gal_apply_perf(1);

    /* Ensure both SD slots have been scanned at least once (fast cached if already done) */
    gal_store_scan_slot(&s_store, 0u, 0);
    gal_store_scan_slot(&s_store, 1u, 0);

    uint32_t caps = GAL_CAP_RW2_PREVIEW | GAL_CAP_EXIF_GPS;
    if (s_srv.budp_opened)                caps |= GAL_CAP_BUDP;
    if (s_srv.perf_boosted)               caps |= GAL_CAP_HIGH_SPEED;
    if (s_store.slots[0].item_count > 0u) caps |= GAL_CAP_SD1;
    if (s_store.slots[1].item_count > 0u) caps |= GAL_CAP_SD2;

    /* RSP_HELLO (48 B):
     *   +0  u16 proto_ver
     *   +2  u16 cam_budp_port
     *   +4  u32 caps
     *   +8  u32 max_chunk_sz
     *   +12 u32 sd1_count
     *   +16 u32 sd2_count
     *   +20 char model[28] */
    uint8_t rsp[48];
    for (uint32_t i = 0u; i < sizeof(rsp); ++i) rsp[i] = 0u;
    gal_wr_u16le(rsp + 0u,  GAL_PROTO_VERSION);
    gal_wr_u16le(rsp + 2u,  s_srv.budp_opened ? s_srv.budp_port : 0u);
    gal_wr_u32le(rsp + 4u,  caps);
    gal_wr_u32le(rsp + 8u,  GAL_STREAM_CHUNK_SZ);
    gal_wr_u32le(rsp + 12u, s_store.slots[0].item_count);
    gal_wr_u32le(rsp + 16u, s_store.slots[1].item_count);
    const char *m = "LUMIX DC-S5";
    for (uint32_t i = 0u; m[i] && i < 27u; ++i) rsp[20u + i] = (uint8_t)m[i];

    (void)gal_tcp_queue_frame(GAL_RSP_HELLO, 0u, req_id, rsp, sizeof(rsp));
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) s_api->ui_invalidate();
}

static void gal_handle_list(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (8 B): [u8 slot][u8 force_rescan][u16 limit][u32 start_idx] */
    if (plen < 8u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    uint8_t  slot  = p[0];
    uint8_t  force = p[1];
    uint16_t limit = gal_rd_u16le(p + 2u);
    uint32_t start = gal_rd_u32le(p + 4u);

    if (slot == GAL_SLOT_SD1 || slot == GAL_SLOT_ALL) gal_store_scan_slot(&s_store, 0u, force ? 1 : 0);
    if (slot == GAL_SLOT_SD2 || slot == GAL_SLOT_ALL) gal_store_scan_slot(&s_store, 1u, force ? 1 : 0);

    uint32_t n0 = (slot == GAL_SLOT_SD1 || slot == GAL_SLOT_ALL) ? s_store.slots[0].item_count : 0u;
    uint32_t n1 = (slot == GAL_SLOT_SD2 || slot == GAL_SLOT_ALL) ? s_store.slots[1].item_count : 0u;
    uint32_t total = n0 + n1;

    /* Fit cleanly in TCP TX buffer (leave room for 12B frame hdr + 12B list hdr) */
    uint32_t max_entries = (GAL_TCP_TX_CAP - 128u) / GAL_LIST_ENTRY_WIRE_SZ;
    if (max_entries > 120u) max_entries = 120u;
    if (limit == 0u || limit > max_entries) limit = (uint16_t)max_entries;

    uint32_t count = 0u;
    if (start < total) {
        count = total - start;
        if (count > limit) count = limit;
    }

    gal_tcp_flush();
    uint32_t payload_len = 12u + count * GAL_LIST_ENTRY_WIRE_SZ;
    if (GAL_FRAME_HDR_SZ + payload_len > GAL_TCP_TX_CAP - s_srv.tcp_tx_len) {
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
        return;
    }

    uint8_t *dst = s_srv.tcp_tx + s_srv.tcp_tx_len;
    gal_encode_hdr(dst, GAL_RSP_LIST, 0u, req_id, payload_len);
    uint8_t *body = dst + GAL_FRAME_HDR_SZ;
    gal_wr_u32le(body + 0u, total);
    gal_wr_u32le(body + 4u, start);
    gal_wr_u32le(body + 8u, count);

    uint32_t pos = 12u;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t idx = start + i;
        const GalItem *it = 0;
        if (slot == GAL_SLOT_SD1) {
            if (s_store.slots[0].items && idx < n0) it = &s_store.slots[0].items[idx];
        } else if (slot == GAL_SLOT_SD2) {
            if (s_store.slots[1].items && idx < n1) it = &s_store.slots[1].items[idx];
        } else {
            if (idx < n0 && s_store.slots[0].items)
                it = &s_store.slots[0].items[idx];
            else if (idx >= n0 && (idx - n0) < n1 && s_store.slots[1].items)
                it = &s_store.slots[1].items[idx - n0];
        }
        if (!it) break;
        gal_store_encode_item(&s_store, body + pos, it);
        pos += GAL_LIST_ENTRY_WIRE_SZ;
    }
    s_srv.tcp_tx_len += GAL_FRAME_HDR_SZ + payload_len;
    gal_tcp_flush();
}

static void gal_handle_thumb_batch(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request: [u16 count][u16 reserved][u32 obj_id[0..count-1]] */
    if (plen < 4u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    if (s_srv.strm.mode != GAL_STREAM_IDLE || s_srv.strm.tx_busy || s_srv.batch_active) {
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
        return;
    }
    uint16_t cnt = gal_rd_u16le(p);
    if (cnt == 0u || plen < 4u + (uint32_t)cnt * 4u) {
        gal_send_err(req_id, GAL_ST_ERR_INVAL);
        return;
    }
    if (cnt > GAL_THUMB_BATCH_MAX) cnt = GAL_THUMB_BATCH_MAX;

    s_srv.batch_active = 1u;
    s_srv.batch_count  = (uint8_t)cnt;
    s_srv.batch_idx    = 0u;
    s_srv.batch_packed = 0u;
    s_srv.batch_req_id = req_id;
    s_srv.batch_off    = 0u;
    for (uint32_t i = 0u; i < cnt; ++i)
        s_srv.batch_ids[i] = gal_rd_u32le(p + 4u + i * 4u);

    gal_batch_thumb_job(0);
}

static void gal_handle_meta(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (4 B): [u32 obj_id] */
    if (plen < 4u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    uint32_t oid = gal_rd_u32le(p);
    S5GalExifInfo info;
    if (gal_store_probe_and_thumb(&s_store, oid, &info, 0, 0u) == 0u) {
        gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND);
        return;
    }
    uint8_t wire[GAL_EXIF_WIRE_SZ];
    gal_encode_exif(wire, &info);
    (void)gal_tcp_queue_frame(GAL_RSP_META, 0u, req_id, wire, sizeof(wire));
}

static void gal_handle_get_asset(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (8 B): [u32 obj_id][u8 asset_kind][u8 flags][u16 reserved] */
    if (plen < 8u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    if (s_srv.strm.mode != GAL_STREAM_IDLE || s_srv.strm.tx_busy || s_srv.batch_active) {
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
        return;
    }
    uint32_t oid  = gal_rd_u32le(p);
    uint8_t  kind = p[4];
    GalItem *it = gal_store_find(&s_store, oid);
    if (!it) { gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND); return; }

    GalStream *st = &s_srv.strm;
    if (!st->tx_buf[0]) { gal_send_err(req_id, GAL_ST_ERR_OOM); return; }

    uint8_t use_budp = (s_srv.client_use_budp && s_srv.budp_opened && s_srv.client_budp_port != 0u)
                     ? GAL_XPORT_BUDP : GAL_XPORT_TCP;

    /* Asset kind 0: single EXIF thumbnail (straight from RAM LRU cache if warm!) */
    if (kind == GAL_ASSET_THUMB) {
        uint32_t tlen = gal_store_cache_get_thumb(&s_store, oid, st->tx_buf[0], GAL_STREAM_CHUNK_SZ);
        if (tlen == 0u)
            tlen = gal_store_probe_and_thumb(&s_store, oid, 0, st->tx_buf[0], GAL_STREAM_CHUNK_SZ);
        if (tlen == 0u) { gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND); return; }

        uint32_t xid = gal_next_xfer_id();
        st->mode           = GAL_STREAM_ASSET_WAIT;
        st->xport          = use_budp;
        st->req_id         = req_id;
        st->tx_slot        = 0u;
        st->total_size     = tlen;
        st->file_rem       = 0u;
        st->file_eof       = 1u;
        st->first_chunk_sz = tlen;
        st->next_chunk_sz  = tlen;
        st->base_xfer_id   = xid;
        st->total_chunks   = 1u;
        st->cur_chunk      = 0u;
        st->filled[0]      = tlen;
        st->xfer_id[0]     = xid;
        st->tcp_sent_off   = 0u;

        uint8_t rsp[28];
        rsp[0] = GAL_ST_OK; rsp[1] = use_budp; rsp[2] = kind; rsp[3] = 0u;
        gal_wr_u32le(rsp + 4u,  tlen);
        gal_wr_u32le(rsp + 8u,  tlen);
        gal_wr_u32le(rsp + 12u, tlen);
        gal_wr_u32le(rsp + 16u, xid);
        gal_wr_u32le(rsp + 20u, 1u);
        gal_wr_u32le(rsp + 24u, oid);
        (void)gal_tcp_queue_frame(GAL_RSP_ASSET_META, 0u, req_id, rsp, sizeof(rsp));
        return;
    }

    int want_raw = 0;
    uint32_t start_off = 0u;
    uint32_t total_sz  = 0u;
    int is_vid = (it->media_type == GAL_MEDIA_MP4 || it->media_type == GAL_MEDIA_MOV);

    if (kind == GAL_ASSET_FULL_RAW) {
        if (!it->has_raw && !is_vid) { gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND); return; }
        want_raw = is_vid ? 0 : 1;
        total_sz = is_vid ? it->jpg_size : it->raw_size;
    } else if (kind == GAL_ASSET_FULL_JPG) {
        if (it->has_jpg) {
            want_raw = 0;
            total_sz = it->jpg_size;
        } else if (it->has_raw) {
            /* Fall back to RW2 embedded JpgFromRaw if no standalone JPG exists */
            S5GalExifInfo info;
            if (gal_store_probe_and_thumb(&s_store, oid, &info, 0, 0u) &&
                (info.flags & GAL_EXIF_F_HAS_PREVIEW) && info.preview_len >= 1024u) {
                want_raw  = 1;
                start_off = info.preview_off;
                total_sz  = info.preview_len;
            } else {
                gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND);
                return;
            }
        } else {
            gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND);
            return;
        }
    } else {
        /* GAL_ASSET_PREVIEW:
         *   - For RAW-only .RW2: stream embedded JpgFromRaw (~1 MiB) instead of 40 MiB RAW!
         *   - For JPG / RAW+JPG: stream the .JPG with 128 KiB fast first chunk!
         *   - For Video: return thumbnail as preview! */
        if (is_vid) {
            uint8_t p2[8];
            gal_wr_u32le(p2, oid); p2[4] = GAL_ASSET_THUMB; p2[5] = p2[6] = p2[7] = 0u;
            gal_handle_get_asset(req_id, p2, sizeof(p2));
            return;
        }
        if (it->has_jpg) {
            want_raw = 0;
            total_sz = it->jpg_size;
        } else if (it->has_raw) {
            S5GalExifInfo info;
            if (gal_store_probe_and_thumb(&s_store, oid, &info, 0, 0u) &&
                (info.flags & GAL_EXIF_F_HAS_PREVIEW) && info.preview_len >= 1024u) {
                want_raw  = 1;
                start_off = info.preview_off;
                total_sz  = info.preview_len;
            } else {
                uint8_t p2[8];
                gal_wr_u32le(p2, oid); p2[4] = GAL_ASSET_THUMB; p2[5] = p2[6] = p2[7] = 0u;
                gal_handle_get_asset(req_id, p2, sizeof(p2));
                return;
            }
        } else {
            gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND);
            return;
        }
    }

    if (total_sz == 0u) { gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND); return; }

    char path[56];
    gal_store_build_path(&s_store, path, it, want_raw);
    uint32_t fd = 0u;
    if (!s_api || !s_api->file_open || s_api->file_open(path, S5_FOPEN_READ, &fd) != 0) {
        gal_send_err(req_id, GAL_ST_ERR_IO);
        return;
    }
    if (start_off > 0u) {
        if (!s_api->file_seek || start_off > 0x7FFFFFFFu ||
            s_api->file_seek(fd, (int32_t)start_off, S5_SEEK_SET) != 0) {
            s_api->file_close(fd);
            gal_send_err(req_id, GAL_ST_ERR_IO);
            return;
        }
    }

    /* Fast first chunk (128 KiB) for streaming previews -> first scanlines appear in ~18 ms! */
    uint32_t first_sz = (kind == GAL_ASSET_PREVIEW && total_sz > GAL_FIRST_PREVIEW_CHUNK)
                      ? GAL_FIRST_PREVIEW_CHUNK
                      : ((total_sz < GAL_STREAM_CHUNK_SZ) ? total_sz : GAL_STREAM_CHUNK_SZ);
    uint32_t next_sz  = GAL_STREAM_CHUNK_SZ;
    uint32_t rem_after_first = total_sz - first_sz;
    uint32_t total_chunks = 1u + ((rem_after_first + next_sz - 1u) / next_sz);

    /* Pre-read chunk 0 right into tx_buf[0] before sending RSP_ASSET_META so GO fires in 0 ms! */
    uint32_t nr = s_api->file_read(fd, st->tx_buf[0], first_sz);
    if (nr == 0u) {
        s_api->file_close(fd);
        gal_send_err(req_id, GAL_ST_ERR_IO);
        return;
    }
    if (nr < first_sz) {
        /* File shorter than catalog size: clamp cleanly */
        total_sz     = nr;
        first_sz     = nr;
        total_chunks = 1u;
    }

    uint32_t base_xid = gal_next_xfer_id();
    /* Guard against 32-bit wrap across 0 so every chunk xfer_id is strictly non-zero */
    if (base_xid > 0xFFFFFFFFu - total_chunks) base_xid = 1u;
    s_srv.next_xfer_id = base_xid + total_chunks;
    if (s_srv.next_xfer_id == 0u) s_srv.next_xfer_id = 1u;

    st->mode            = GAL_STREAM_ASSET_WAIT;
    st->xport           = use_budp;
    st->req_id          = req_id;
    st->tx_slot         = 0u;
    st->fd              = fd;
    st->fd_open         = 1u;
    st->total_size      = total_sz;
    st->file_rem        = total_sz - nr;
    st->file_eof        = (st->file_rem == 0u) ? 1u : 0u;
    st->first_chunk_sz  = first_sz;
    st->next_chunk_sz   = next_sz;
    st->base_xfer_id    = base_xid;
    st->total_chunks    = total_chunks;
    st->cur_chunk       = 0u;
    st->filled[0]       = nr;
    st->filled[1]       = 0u;
    st->xfer_id[0]      = base_xid;
    st->tcp_sent_off    = 0u;
    if (st->file_eof) gal_stream_close_fd(st);

    /* RSP_ASSET_META (28 B):
     *   +0  u8  status
     *   +1  u8  xport (0=TCP, 1=BUDP)
     *   +2  u8  asset_kind
     *   +3  u8  reserved
     *   +4  u32 total_size
     *   +8  u32 first_chunk_sz
     *   +12 u32 next_chunk_sz
     *   +16 u32 base_xfer_id
     *   +20 u32 total_chunks
     *   +24 u32 obj_id */
    uint8_t rsp[28];
    rsp[0] = GAL_ST_OK; rsp[1] = use_budp; rsp[2] = kind; rsp[3] = 0u;
    gal_wr_u32le(rsp + 4u,  total_sz);
    gal_wr_u32le(rsp + 8u,  first_sz);
    gal_wr_u32le(rsp + 12u, next_sz);
    gal_wr_u32le(rsp + 16u, base_xid);
    gal_wr_u32le(rsp + 20u, total_chunks);
    gal_wr_u32le(rsp + 24u, oid);
    (void)gal_tcp_queue_frame(GAL_RSP_ASSET_META, 0u, req_id, rsp, sizeof(rsp));

    /* Start pre-reading chunk 1 while iOS arms its BUDP receiver! */
    gal_stream_kick_preread();
}

static void gal_handle_stream_go(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (4 B): [u32 expected_base_xfer_id] */
    (void)req_id;
    GalStream *st = &s_srv.strm;
    if (st->mode != GAL_STREAM_THUMB_READY && st->mode != GAL_STREAM_ASSET_WAIT) return;
    if (plen >= 4u) {
        uint32_t xid = gal_rd_u32le(p);
        if (xid != 0u && xid != st->base_xfer_id) return;
    }
    st->mode = GAL_STREAM_ASSET_RUN;
    gal_stream_submit_current();
}

static void gal_handle_cancel(uint16_t req_id) {
    (void)req_id;
    GalStream *st = &s_srv.strm;
    s_srv.batch_active = 0u;
    if (st->tx_busy) {
        /* CPU3 BUDP TX is in flight; close fd and await TX_DONE (iOS sends instant cancel-SACK) */
        st->cancel_pending = 1u;
        st->preread_active = 0u;
        gal_stream_close_fd(st);
    } else {
        gal_stream_reset(0);
    }
}

static void gal_handle_set_perf(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    uint8_t en = (plen >= 1u) ? p[0] : 1u;
    gal_apply_perf(en ? 1 : 0);
    uint8_t rsp[4] = { GAL_ST_OK, s_srv.perf_boosted, 0u, 0u };
    (void)gal_tcp_queue_frame(GAL_RSP_PERF, 0u, req_id, rsp, sizeof(rsp));
}

static void gal_dispatch_frame(uint8_t type, uint8_t flags, uint16_t req_id,
                               const uint8_t *payload, uint32_t plen) {
    (void)flags;
    s_srv.last_activity_ms = gal_now_ms();
    switch (type) {
        case GAL_CMD_HELLO:       gal_handle_hello(req_id, payload, plen);       break;
        case GAL_CMD_LIST:        gal_handle_list(req_id, payload, plen);        break;
        case GAL_CMD_THUMB_BATCH: gal_handle_thumb_batch(req_id, payload, plen); break;
        case GAL_CMD_META:        gal_handle_meta(req_id, payload, plen);        break;
        case GAL_CMD_GET_ASSET:   gal_handle_get_asset(req_id, payload, plen);   break;
        case GAL_CMD_STREAM_GO:   gal_handle_stream_go(req_id, payload, plen);   break;
        case GAL_CMD_CANCEL:      gal_handle_cancel(req_id);                     break;
        case GAL_CMD_SET_PERF:    gal_handle_set_perf(req_id, payload, plen);    break;
        case GAL_CMD_PING:
            (void)gal_tcp_queue_frame(GAL_RSP_PONG, 0u, req_id, payload, (plen <= 8u) ? plen : 8u);
            break;
        default:
            gal_send_err(req_id, GAL_ST_ERR_UNSUP);
            break;
    }
}

/* ============================================================================
 * TCP & UDP Discovery Network Callbacks
 * ============================================================================ */

static void gal_drop_client(int close_socket) {
    if (close_socket && s_srv.conn_id >= 0 && s_api && s_api->net_tcp_close)
        (void)s_api->net_tcp_close(s_srv.conn_id);
    s_srv.conn_id          = -1;
    s_srv.peer_ip_be       = 0u;
    s_srv.peer_tcp_port    = 0u;
    s_srv.client_hello     = 0u;
    s_srv.client_budp_port = 0u;
    s_srv.client_use_budp  = 0u;
    s_srv.rx_len           = 0u;
    s_srv.tcp_tx_len       = 0u;
    s_srv.tcp_tx_off       = 0u;
    gal_handle_cancel(0u);
    gal_apply_perf(0);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) s_api->ui_invalidate();
}

static void on_tcp_accept(void *ctx, int32_t lid, int32_t cid,
                          uint32_t peer_ip_be, uint16_t peer_port) {
    (void)ctx;
    if (lid != s_srv.listener_id) return;
    /* Single active gallery client: replace stale client cleanly */
    if (s_srv.conn_id >= 0 && s_srv.conn_id != cid)
        gal_drop_client(1);
    s_srv.conn_id          = cid;
    s_srv.peer_ip_be       = peer_ip_be;
    s_srv.peer_tcp_port    = peer_port;
    s_srv.client_hello     = 0u;
    s_srv.client_budp_port = 0u;
    s_srv.client_use_budp  = 0u;
    s_srv.rx_len           = 0u;
    s_srv.tcp_tx_len       = 0u;
    s_srv.tcp_tx_off       = 0u;
    s_srv.last_activity_ms = gal_now_ms();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) s_api->ui_invalidate();
}

static void on_tcp_ev(void *ctx, int32_t cid, uint32_t ev,
                      const uint8_t *data, uint32_t len) {
    (void)ctx;
    if (cid != s_srv.conn_id) return;
    if (ev == S5_NET_EV_CLOSED) {
        gal_drop_client(0);
        return;
    }
    if (ev == S5_NET_EV_TICK) {
        gal_tcp_flush();
        gal_stream_pump_tcp();
        return;
    }
    if (ev == S5_NET_EV_DATA && data && len > 0u) {
        uint32_t off = 0u;
        while (off < len && s_srv.conn_id == cid) {
            uint32_t room = GAL_RX_BUF_CAP - s_srv.rx_len;
            if (room == 0u) { gal_drop_client(1); return; }
            uint32_t take = len - off;
            if (take > room) take = room;
            for (uint32_t i = 0u; i < take; ++i)
                s_srv.rx_buf[s_srv.rx_len + i] = data[off + i];
            s_srv.rx_len += take;
            off += take;

            while (s_srv.rx_len >= GAL_FRAME_HDR_SZ && s_srv.conn_id == cid) {
                uint8_t ftype = 0u, fflags = 0u;
                uint16_t req_id = 0u;
                uint32_t plen = 0u;
                if (!gal_decode_hdr(s_srv.rx_buf, &ftype, &fflags, &req_id, &plen) ||
                    plen > GAL_RX_BUF_CAP - GAL_FRAME_HDR_SZ) {
                    gal_drop_client(1);
                    return;
                }
                if (s_srv.rx_len < GAL_FRAME_HDR_SZ + plen) break;

                /* Copy small frame payload? Dispatch directly before shifting rx_buf */
                uint32_t total_f = GAL_FRAME_HDR_SZ + plen;
                gal_dispatch_frame(ftype, fflags, req_id, s_srv.rx_buf + GAL_FRAME_HDR_SZ, plen);
                if (s_srv.conn_id != cid) return;

                uint32_t rem = s_srv.rx_len - total_f;
                for (uint32_t i = 0u; i < rem; ++i) s_srv.rx_buf[i] = s_srv.rx_buf[total_f + i];
                s_srv.rx_len = rem;
            }
        }
    }
}

static void gal_build_disc_beacon(uint8_t rsp[GAL_DISC_RSP_SZ]) {
    for (uint32_t i = 0u; i < GAL_DISC_RSP_SZ; ++i) rsp[i] = 0u;
    gal_wr_u32le(rsp + 0u, GAL_DISC_MAGIC);
    gal_wr_u16le(rsp + 4u, GAL_PROTO_VERSION);
    gal_wr_u16le(rsp + 6u, GAL_TCP_PORT_DEFAULT);
    gal_wr_u16le(rsp + 8u, s_srv.budp_opened ? s_srv.budp_port : 0u);
    uint16_t df = 0u;
    if (s_srv.budp_opened)  df |= 1u;
    if (s_srv.perf_boosted) df |= 2u;
    gal_wr_u16le(rsp + 10u, df);
    gal_wr_u32le(rsp + 12u, s_store.slots[0].item_count);
    gal_wr_u32le(rsp + 16u, s_store.slots[1].item_count);
    const char *nm = "LUMIX DC-S5";
    for (uint32_t i = 0u; nm[i] && i < 27u; ++i) rsp[20u + i] = (uint8_t)nm[i];
}

static void on_disc_udp_ev(void *ctx, int32_t uid, uint32_t ev,
                           uint32_t peer_ip_be, uint16_t peer_port,
                           const uint8_t *data, uint32_t len) {
    (void)ctx;
    if (uid != s_srv.disc_udp_id || ev != S5_NET_EV_UDP_RECV || !data || len < 4u) return;
    if (gal_rd_u32le(data) != GAL_DISC_MAGIC) return;

    /* Ignore our own broadcast beacons echoed back */
    if (len >= GAL_DISC_RSP_SZ) return;

    uint8_t rsp[GAL_DISC_RSP_SZ];
    gal_build_disc_beacon(rsp);

    if (s_api && s_api->net_udp_sendto)
        (void)s_api->net_udp_sendto(uid, peer_ip_be, peer_port, rsp, sizeof(rsp));
}

/* ============================================================================
 * Service Start / Stop Lifecycle (Lazy Resources, 0 Overhead When OFF)
 * ============================================================================ */

static uint32_t s_beacon_ticks = 0u;

static void gal_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    (void)now_ms;
    if (!s_running || s_tearing_down || !s_api) return;
    gal_keep_awake_tick();

    S5NetStatus ns;
    memset(&ns, 0, sizeof(ns));
    int has_ns = (s_api->net_get_status && s_api->net_get_status(&ns) == 0) ? 1 : 0;

    /* Lazy-open listeners once CPU3 s5netd is ready */
    if (has_ns && ns.linux_ready &&
        (s_srv.listener_id < 0 || s_srv.disc_udp_id < 0 ||
         (s_api->net_budp_open && s_srv.budp_id < 0))) {
        if (s_srv.listener_id < 0 && s_api->net_tcp_listen)
            s_srv.listener_id = s_api->net_tcp_listen(GAL_TCP_PORT_DEFAULT, on_tcp_accept, on_tcp_ev, 0);
        if (s_srv.disc_udp_id < 0 && s_api->net_udp_open)
            s_srv.disc_udp_id = s_api->net_udp_open(
                GAL_UDP_DISC_PORT,
                S5_NET_UDP_FLAG_REUSEADDR | S5_NET_UDP_FLAG_BROADCAST,
                on_disc_udp_ev, 0);
        if (s_srv.budp_id < 0 && s_api->net_budp_open)
            s_srv.budp_id = s_api->net_budp_open(
                0u,
                S5_NET_BUDP_F_AC_VI | S5_NET_BUDP_F_REUSEADDR,
                on_budp_ev, 0);
        if (s_ap_en && !s_srv.ap_started)
            gal_apply_ap(1);
        if (s_api->ui_is_open && s_api->ui_is_open()) s_api->ui_invalidate();
    }

    /* While idle with Wi-Fi up, emit a 48B LGLD beacon every 2s so iOS auto-discovers immediately */
    if (has_ns && ns.linux_ready && ns.wifi_up && ns.ipv4_be != 0u &&
        s_srv.conn_id < 0 && s_srv.disc_udp_id >= 0 && s_api->net_udp_sendto) {
        s_beacon_ticks++;
        if ((s_beacon_ticks & 3u) == 1u) {
            uint8_t bcn[GAL_DISC_RSP_SZ];
            gal_build_disc_beacon(bcn);
            uint32_t sub_bcast = (ns.ipv4_be & 0x00FFFFFFu) | 0xFF000000u;
            (void)s_api->net_udp_sendto(s_srv.disc_udp_id, sub_bcast, GAL_UDP_DISC_PORT, bcn, sizeof(bcn));
            (void)s_api->net_udp_sendto(s_srv.disc_udp_id, 0xFFFFFFFFu, GAL_UDP_DISC_PORT, bcn, sizeof(bcn));
        }
    }
}

static int gal_start_service(int from_ui) {
    if (s_running) return 0;
    if (!s_api || !s_api->net_set_enabled) return -1;

    int nrc = s_api->net_set_enabled(1);
    if (nrc == S5_NET_ERR_NO_DAEMON) {
        if (from_ui && s_api->ui_show_dialog) {
            S5UiDialogSpec dlg;
            memset(&dlg, 0, sizeof(dlg));
            dlg.title    = "gal.dlg.no_net.t";
            dlg.message  = "gal.dlg.no_net.m";
            dlg.btn_left = "gal.dlg.ok";
            s_api->ui_show_dialog(&dlg);
        } else if (from_ui && s_api->ui_toast) {
            s_api->ui_toast("gal.toast.no_net", 2000u);
        }
        return -1;
    }
    if (nrc != S5_NET_OK) return -1;
    s_srv.net_ref_held = 1u;

    /* Lazily allocate 2 x 512 KiB BUDP TX double-buffers & DRAM LRU caches */
    if (s_api->heap_alloc) {
        if (!s_srv.strm.tx_buf[0])
            s_srv.strm.tx_buf[0] = (uint8_t *)s_api->heap_alloc(GAL_STREAM_CHUNK_SZ, 64u);
        if (!s_srv.strm.tx_buf[1])
            s_srv.strm.tx_buf[1] = (uint8_t *)s_api->heap_alloc(GAL_STREAM_CHUNK_SZ, 64u);
    }
    gal_store_caches_alloc(&s_store);

    s_running = 1u;
    if (s_api->sched_add_timer && s_timer == S5_SCHED_INVALID_HANDLE)
        s_timer = s_api->sched_add_timer(GAL_TIMER_MS, gal_timer_cb, 0);

    gal_timer_cb(0, gal_now_ms());
    S5_API_LOG(s_api, "galios: started (:5588 TCP / :5589 UDP / BUDP)");
    return 0;
}

static void gal_stop_service(int is_power_off) {
    s_running = 0u;
    s_srv.batch_active = 0u;

    if (s_timer != S5_SCHED_INVALID_HANDLE && s_api && s_api->sched_del_timer) {
        s_api->sched_del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }

    gal_stream_reset(1);

    if (!is_power_off && s_api) {
        if (s_srv.conn_id >= 0 && s_api->net_tcp_close)
            (void)s_api->net_tcp_close(s_srv.conn_id);
        if (s_srv.listener_id >= 0 && s_api->net_tcp_unlisten)
            (void)s_api->net_tcp_unlisten(s_srv.listener_id);
        if (s_srv.disc_udp_id >= 0 && s_api->net_udp_close)
            (void)s_api->net_udp_close(s_srv.disc_udp_id);
        if (s_srv.budp_id >= 0 && s_api->net_budp_close)
            (void)s_api->net_budp_close(s_srv.budp_id);
        gal_apply_perf(0);
        gal_apply_ap(0);
        if (s_srv.net_ref_held && s_api->net_set_enabled)
            (void)s_api->net_set_enabled(0);
    }

    s_srv.conn_id          = -1;
    s_srv.listener_id      = -1;
    s_srv.disc_udp_id      = -1;
    s_srv.budp_id          = -1;
    s_srv.budp_opened      = 0u;
    s_srv.budp_port        = 0u;
    s_srv.client_hello     = 0u;
    s_srv.client_budp_port = 0u;
    s_srv.client_use_budp  = 0u;
    s_srv.net_ref_held     = 0u;
    s_srv.perf_boosted     = 0u;
    s_srv.ap_started       = 0u;
    s_srv.rx_len           = 0u;
    s_srv.tcp_tx_len       = 0u;
    s_srv.tcp_tx_off       = 0u;

    if (!is_power_off && s_api && s_api->heap_free) {
        if (s_srv.strm.tx_buf[0]) { s_api->heap_free(s_srv.strm.tx_buf[0]); s_srv.strm.tx_buf[0] = 0; }
        if (s_srv.strm.tx_buf[1]) { s_api->heap_free(s_srv.strm.tx_buf[1]); s_srv.strm.tx_buf[1] = 0; }
    } else {
        s_srv.strm.tx_buf[0] = 0;
        s_srv.strm.tx_buf[1] = 0;
    }
    gal_store_free_ex(&s_store, is_power_off ? 0 : 1);
}

static void gal_deferred_autostart(void *ctx) {
    (void)ctx;
    if (s_tearing_down || !s_enable || s_running) return;
    (void)gal_start_service(0);
}

/* ============================================================================
 * Luminol Camera UI Callbacks
 * ============================================================================ */

static int32_t ui_get_en(void *ctx)   { (void)ctx; return s_enable; }
static int32_t ui_get_perf(void *ctx) { (void)ctx; return s_auto_perf; }
static int32_t ui_get_ap(void *ctx)   { (void)ctx; return s_ap_en; }

static void ui_set_en(void *ctx, int32_t v) {
    (void)ctx;
    int32_t nv = v ? 1 : 0;
    if (nv == s_enable) return;
    if (nv) {
        if (gal_start_service(1) == 0) {
            s_enable = 1;
            if (s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) s_api->kv_set_i32(s_kv, "en", 1);
            if (s_api->ui_toast) s_api->ui_toast("gal.toast.on", 1500u);
        }
    } else {
        s_enable = 0;
        gal_stop_service(0);
        if (s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) s_api->kv_set_i32(s_kv, "en", 0);
        if (s_api->ui_toast) s_api->ui_toast("gal.toast.off", 1500u);
    }
    if (s_api && s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
}

static void ui_set_perf(void *ctx, int32_t v) {
    (void)ctx;
    s_auto_perf = v ? 1 : 0;
    if (s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) s_api->kv_set_i32(s_kv, "perf", s_auto_perf);
    if (s_running && s_srv.conn_id >= 0) gal_apply_perf(s_auto_perf);
    if (s_api && s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
}

static void ui_set_ap(void *ctx, int32_t v) {
    (void)ctx;
    s_ap_en = v ? 1 : 0;
    if (s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) s_api->kv_set_i32(s_kv, "ap", s_ap_en);
    if (s_running) gal_apply_ap(s_ap_en);
    if (s_api && s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
}

static void ui_fmt_addr(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!s_running) {
        (void)gal_append_str(buf, 0u, cap, S5_API_TR(s_api, "gal.st.off"));
        return;
    }
    S5NetStatus ns;
    memset(&ns, 0, sizeof(ns));
    if (!s_api || !s_api->net_get_status || s_api->net_get_status(&ns) != 0 || !ns.linux_ready) {
        (void)gal_append_str(buf, 0u, cap, S5_API_TR(s_api, "gal.st.starting"));
        return;
    }
    if (!ns.wifi_up || ns.ipv4_be == 0u) {
        (void)gal_append_str(buf, 0u, cap, S5_API_TR(s_api, "gal.st.wait_wifi"));
        return;
    }
    uint32_t pos = 0u;
    pos = gal_append_ipv4(buf, pos, cap, ns.ipv4_be);
    pos = gal_append_str(buf, pos, cap, ":");
    (void)gal_append_u32(buf, pos, cap, GAL_TCP_PORT_DEFAULT);
}

static void ui_fmt_client(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!s_running) {
        (void)gal_append_str(buf, 0u, cap, "-");
        return;
    }
    if (s_srv.conn_id < 0) {
        (void)gal_append_str(buf, 0u, cap, S5_API_TR(s_api, "gal.st.idle"));
        return;
    }
    const char *lbl = s_srv.client_use_budp
                    ? S5_API_TR(s_api, "gal.st.conn_budp")
                    : S5_API_TR(s_api, "gal.st.conn_tcp");
    (void)gal_append_str(buf, 0u, cap, lbl);
}

static void ui_fmt_stats(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!s_running) {
        (void)gal_append_str(buf, 0u, cap, "-");
        return;
    }
    uint32_t pos = 0u;
    uint32_t mb10 = (s_srv.last_speed_kbps * 10u) / 1024u;
    pos = gal_append_u32(buf, pos, cap, mb10 / 10u);
    pos = gal_append_str(buf, pos, cap, ".");
    pos = gal_append_u32(buf, pos, cap, mb10 % 10u);
    pos = gal_append_str(buf, pos, cap, "MB/s ");
    pos = gal_append_u32(buf, pos, cap, s_store.slots[0].item_count + s_store.slots[1].item_count);
    pos = gal_append_str(buf, pos, cap, "p H:");
    (void)gal_append_u32(buf, pos, cap, s_store.thumb_hits);
}

static void gal_deferred_rescan(void *ctx) {
    (void)ctx;
    if (!s_running || s_tearing_down) return;
    gal_store_scan_slot(&s_store, 0u, 1);
    gal_store_scan_slot(&s_store, 1u, 1);
    if (s_api && s_api->ui_toast) s_api->ui_toast("gal.toast.rescan", 1500u);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
        s_api->ui_invalidate();
}

static void ui_act_rescan(void *ctx) {
    (void)ctx;
    if (!s_running || s_tearing_down) return;
    if (s_api && s_api->sched_post_deferred &&
        s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, gal_deferred_rescan, 0) == 0) {
        return;
    }
    gal_deferred_rescan(0);
}

/* ============================================================================
 * S5P3 3-Stage Fast-Boot Plugin Lifecycle
 * ============================================================================ */

static int gal_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0) return -1;
    s_api = &s_api_store;
    s_tearing_down = 0u;
    s_running      = 0u;

    memset(&s_store, 0, sizeof(s_store));
    memset(&s_srv, 0, sizeof(s_srv));
    s_store.api       = s_api;
    s_srv.listener_id = -1;
    s_srv.conn_id     = -1;
    s_srv.disc_udp_id = -1;
    s_srv.budp_id     = -1;

    S5_API_REG_TR(s_api, k_gal_tr);

    if (s_api->kv_open_self)
        s_kv = s_api->kv_open_self();

    if (s_api->ui_add_l1_tab && s_api->ui_register_item) {
        S5UiHandle page = s_api->ui_add_l1_tab("gal.tab", FOURCC_GALIOS);
        if (page != S5_UI_INVALID_HANDLE) {
            S5UiItemSpec it;

            memset(&it, 0, sizeof(it));
            it.plugin_fourcc = FOURCC_GALIOS;
            it.item_id       = 1u;
            it.kind          = S5_UI_TOGGLE;
            it.label         = "gal.item.en";
            it.get_val       = ui_get_en;
            it.set_val       = ui_set_en;
            (void)s_api->ui_register_item(page, &it);

            memset(&it, 0, sizeof(it));
            it.plugin_fourcc = FOURCC_GALIOS;
            it.item_id       = 2u;
            it.kind          = S5_UI_TOGGLE;
            it.label         = "gal.item.perf";
            it.get_val       = ui_get_perf;
            it.set_val       = ui_set_perf;
            (void)s_api->ui_register_item(page, &it);

            memset(&it, 0, sizeof(it));
            it.plugin_fourcc = FOURCC_GALIOS;
            it.item_id       = 3u;
            it.kind          = S5_UI_TOGGLE;
            it.label         = "gal.item.ap";
            it.get_val       = ui_get_ap;
            it.set_val       = ui_set_ap;
            (void)s_api->ui_register_item(page, &it);

            memset(&it, 0, sizeof(it));
            it.plugin_fourcc = FOURCC_GALIOS;
            it.item_id       = 4u;
            it.kind          = S5_UI_INFO;
            it.flags         = S5_UI_FLAG_LIVE;
            it.refresh_ms    = 1000u;
            it.label         = "gal.item.addr";
            it.format_val    = ui_fmt_addr;
            (void)s_api->ui_register_item(page, &it);

            memset(&it, 0, sizeof(it));
            it.plugin_fourcc = FOURCC_GALIOS;
            it.item_id       = 5u;
            it.kind          = S5_UI_INFO;
            it.flags         = S5_UI_FLAG_LIVE;
            it.refresh_ms    = 1000u;
            it.label         = "gal.item.client";
            it.format_val    = ui_fmt_client;
            (void)s_api->ui_register_item(page, &it);

            memset(&it, 0, sizeof(it));
            it.plugin_fourcc = FOURCC_GALIOS;
            it.item_id       = 6u;
            it.kind          = S5_UI_INFO;
            it.flags         = S5_UI_FLAG_LIVE;
            it.refresh_ms    = 1000u;
            it.label         = "gal.item.stats";
            it.format_val    = ui_fmt_stats;
            (void)s_api->ui_register_item(page, &it);

            memset(&it, 0, sizeof(it));
            it.plugin_fourcc = FOURCC_GALIOS;
            it.item_id       = 7u;
            it.kind          = S5_UI_ACTION;
            it.label         = "gal.item.rescan";
            it.on_action     = ui_act_rescan;
            (void)s_api->ui_register_item(page, &it);
        }
    }
    return 0;
}

static void gal_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (!s_api) return;
    int32_t v = 0;
    if (s_kv != S5_KV_INVALID_HANDLE && s_api->kv_get_i32) {
        if (s_api->kv_get_i32(s_kv, "en", &v) == 0)   s_enable    = v ? 1 : 0;
        if (s_api->kv_get_i32(s_kv, "perf", &v) == 0) s_auto_perf = v ? 1 : 0;
        if (s_api->kv_get_i32(s_kv, "ap", &v) == 0)   s_ap_en     = v ? 1 : 0;
    }
    /* Strict fast-boot: defer network/heap startup to low-priority job */
    if (s_enable && s_api->sched_post_deferred)
        (void)s_api->sched_post_deferred(200u, S5_SCHED_PRIO_LOW, gal_deferred_autostart, 0);
}

static void gal_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_tearing_down = 1u;
    gal_stop_service(reason == S5_DEINIT_POWER_OFF ? 1 : 0);
}

static const S5PluginDesc s_galios_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "galios",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = gal_on_register,
    .on_config_ready = gal_on_config_ready,
    .on_deinit       = gal_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry"), used))
const S5PluginDesc *s5_plugin_entry(void) {
    return &s_galios_desc;
}
