/* Luminol iOS High-Speed BUDP Gallery Plugin: galios.s5p (strict FAT32 8.3)
 *
 * Ultra-fast wireless photo browsing, EXIF+GPS inspection, streaming preview,
 * and lossless full-resolution JPG/RAW download for Luminol-iOS:
 *   - Control Plane  : Framed LE binary protocol ("LGL1") on TCP :5588
 *   - LAN Discovery  : Broadcast/unicast probe ("LGLD") on UDP :5589
 *   - Data Plane     : S5NetSvc v3 Reliable Bulk-UDP (BUDP, ~8.5 MiB/s lossless)
 *                      with 2 x 512 KiB double-buffered DRAM slabs + deferred SD
 *                      pre-read (<= 64 KiB/tick).
 *   - Fast Previews  :
 *       1) On-camera DRAM LRU Thumbnail Cache (96 x 24 KiB) + Batch BUDP burst
 *          (up to 24 EXIF thumbnails in ONE single BUDP transfer, 1 cold read/tick)
 *       2) On-camera DRAM LRU EXIF+GPS Cache (256 entries) parsing exposure
 *          parameters, lens model, and exact WGS-84 coordinates in < 5 ms
 *       3) 128 KiB fast first chunk (~18 ms time-to-first-scanline) followed by
 *          512 KiB pipelined chunks for incremental streaming preview
 *       4) RW2 embedded JpgFromRaw (tag 0x002E) preview extraction (~1 MiB vs 40 MiB RAW)
 *   - Strict Zero-Overhead when OFF (default OFF): 0 net refcount, 0 heap, 0 timers.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "s5_ble_bus_abi.h"
#include "common/s5_common.h"
#include "common/s5_galios_svc.h"
#include "galios_inc/s5_gal_proto.h"
#include "galios_inc/s5_gal_exif.h"
#include "galios_inc/s5_gal_store.h"

#ifndef S5_HOST_TEST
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
#else
#include <string.h>
#endif

#define FOURCC_GALIOS            0x494C4147u /* "GALI" */

#define GAL_RX_BUF_CAP           2048u
#define GAL_TCP_TX_CAP           8192u
#define GAL_SD_PREREAD_SLICE     (64u * 1024u) /* <= 64 KiB/tick to respect s5_sched 4 ms budget */
#define GAL_TIMER_MS             500u
#define GAL_KEEP_AWAKE_MS        20000u
#define GAL_CLIENT_IDLE_TIMEOUT_MS 20000u /* Drop dead/ghost clients so beacons resume & reconnects succeed */
#define GAL_BUDP_DRAIN_MAX_MS    500u   /* Bounded drain wait before freeing DMA slabs */
#define GAL_SHOT_SETTLE_MS       900u   /* Debounce burst shots before notifying iOS */
#define GAL_PROBE_AFTER_SHOT_MS  1500u  /* Fast post-shot follow-up probes (catches late SD/RW2 flush) */
#define GAL_PROBE_INTERVAL_MS    2500u  /* Read-only idle DCIM probe (hot newest dir + full round-robin) */

/* ============================================================================
 * Bilingual Translation Table (Prefix: "gal.", sorted ascending, EN + ZH)
 * ============================================================================ */
static const S5TrEntry k_gal_tr[] = {
    TRANSLATION("gal.dlg.no_net.m",   S5_LANG_EN, "Wireless network support missing.\nPlease install the Network base FW\nto use Wireless Album."),
    TRANSLATION("gal.dlg.no_net.m",   S5_LANG_ZH, "当前底座未包含无线网络支持。\n请刷入网络版底座固件后再开启\n无线相册功能。"),
    TRANSLATION("gal.dlg.no_net.t",   S5_LANG_EN, "Network FW Needed"),
    TRANSLATION("gal.dlg.no_net.t",   S5_LANG_ZH, "需要网络版固件"),
    TRANSLATION("gal.dlg.ok",         S5_LANG_EN, "OK"),
    TRANSLATION("gal.dlg.ok",         S5_LANG_ZH, "知道了"),
    TRANSLATION("gal.item.addr",      S5_LANG_EN, "Camera Address"),
    TRANSLATION("gal.item.addr",      S5_LANG_ZH, "相机地址"),
    TRANSLATION("gal.item.ap",        S5_LANG_EN, "Camera Hotspot"),
    TRANSLATION("gal.item.ap",        S5_LANG_ZH, "相机直连热点"),
    TRANSLATION("gal.item.ap_info",   S5_LANG_EN, "Hotspot / Pass"),
    TRANSLATION("gal.item.ap_info",   S5_LANG_ZH, "热点名称 / 密码"),
    TRANSLATION("gal.item.ble",       S5_LANG_EN, "BLE Remote AP"),
    TRANSLATION("gal.item.ble",       S5_LANG_ZH, "蓝牙遥控开热点"),
    TRANSLATION("gal.item.client",    S5_LANG_EN, "Connection"),
    TRANSLATION("gal.item.client",    S5_LANG_ZH, "连接状态"),
    TRANSLATION("gal.item.en",        S5_LANG_EN, "Wireless Album"),
    TRANSLATION("gal.item.en",        S5_LANG_ZH, "无线相册开关"),
    TRANSLATION("gal.item.perf",      S5_LANG_EN, "High-Speed Mode"),
    TRANSLATION("gal.item.perf",      S5_LANG_ZH, "高速传输模式"),
    TRANSLATION("gal.item.rescan",    S5_LANG_EN, "Refresh Photos"),
    TRANSLATION("gal.item.rescan",    S5_LANG_ZH, "刷新照片列表"),
    TRANSLATION("gal.item.stats",     S5_LANG_EN, "Photos Indexed"),
    TRANSLATION("gal.item.stats",     S5_LANG_ZH, "已索引照片"),
    TRANSLATION("gal.st.conn_budp",   S5_LANG_EN, "Connected (Fast)"),
    TRANSLATION("gal.st.conn_budp",   S5_LANG_ZH, "已连接 (高速)"),
    TRANSLATION("gal.st.conn_tcp",    S5_LANG_EN, "Connected"),
    TRANSLATION("gal.st.conn_tcp",    S5_LANG_ZH, "已连接"),
    TRANSLATION("gal.st.idle",        S5_LANG_EN, "Waiting for phone"),
    TRANSLATION("gal.st.idle",        S5_LANG_ZH, "等待手机连接"),
    TRANSLATION("gal.st.off",         S5_LANG_EN, "OFF"),
    TRANSLATION("gal.st.off",         S5_LANG_ZH, "已关闭"),
    TRANSLATION("gal.st.starting",    S5_LANG_EN, "Starting..."),
    TRANSLATION("gal.st.starting",    S5_LANG_ZH, "正在启动..."),
    TRANSLATION("gal.st.wait_wifi",   S5_LANG_EN, "Waiting for Wi-Fi..."),
    TRANSLATION("gal.st.wait_wifi",   S5_LANG_ZH, "等待 Wi-Fi 就绪..."),
    TRANSLATION("gal.tab",            S5_LANG_EN, "Wireless Album"),
    TRANSLATION("gal.tab",            S5_LANG_ZH, "无线相册"),
    TRANSLATION("gal.toast.ble_busy", S5_LANG_EN, "BLE busy (exclusive mode)"),
    TRANSLATION("gal.toast.ble_busy", S5_LANG_ZH, "蓝牙已被其他插件独占"),
    TRANSLATION("gal.toast.ble_fail", S5_LANG_EN, "BLE Remote AP failed"),
    TRANSLATION("gal.toast.ble_fail", S5_LANG_ZH, "蓝牙遥控启动失败"),
    TRANSLATION("gal.toast.ble_no_n", S5_LANG_EN, "Network base FW needed"),
    TRANSLATION("gal.toast.ble_no_n", S5_LANG_ZH, "需要网络版底座固件"),
    TRANSLATION("gal.toast.ble_off",  S5_LANG_EN, "BLE Remote AP OFF"),
    TRANSLATION("gal.toast.ble_off",  S5_LANG_ZH, "蓝牙遥控热点已关闭"),
    TRANSLATION("gal.toast.ble_on",   S5_LANG_EN, "BLE Remote AP ON"),
    TRANSLATION("gal.toast.ble_on",   S5_LANG_ZH, "蓝牙遥控热点已开启"),
    TRANSLATION("gal.toast.no_net",   S5_LANG_EN, "Network base FW needed"),
    TRANSLATION("gal.toast.no_net",   S5_LANG_ZH, "需要网络版底座固件"),
    TRANSLATION("gal.toast.off",      S5_LANG_EN, "Wireless Album OFF"),
    TRANSLATION("gal.toast.off",      S5_LANG_ZH, "无线相册已关闭"),
    TRANSLATION("gal.toast.on",       S5_LANG_EN, "Wireless Album ON"),
    TRANSLATION("gal.toast.on",       S5_LANG_ZH, "无线相册已开启"),
    TRANSLATION("gal.toast.rescan",   S5_LANG_EN, "Photo list refreshed"),
    TRANSLATION("gal.toast.rescan",   S5_LANG_ZH, "照片列表已刷新"),
};

/* ============================================================================
 * Server & Streaming State (Compact static .bss; all large slabs in s5_heap)
 * ============================================================================ */

#define GAL_STREAM_IDLE         0u
#define GAL_STREAM_THUMB_READY  1u /* tx_buf[0] holds packed thumb batch, waiting STREAM_GO */
#define GAL_STREAM_CHUNK0_LOAD  2u /* deferred job loading chunk 0 before sending RSP_ASSET_META */
#define GAL_STREAM_ASSET_WAIT   3u /* chunk 0 pre-read in tx_buf[0], waiting STREAM_GO */
#define GAL_STREAM_ASSET_RUN    4u /* active double-buffered BUDP asset stream */

#define GAL_SCAN_WAIT_NONE      0u
#define GAL_SCAN_WAIT_HELLO     1u
#define GAL_SCAN_WAIT_LIST      2u
#define GAL_SCAN_WAIT_UI_RESCAN 3u

typedef struct {
    uint8_t  mode;             /* GAL_STREAM_* */
    uint8_t  asset_kind;       /* GAL_ASSET_* */
    uint8_t  tx_slot;          /* Current transmitting slab (0 or 1) */
    uint8_t  tx_busy;          /* 1 = CPU3 BUDP TX currently in flight */
    uint8_t  cancel_pending;   /* 1 = client sent CMD_CANCEL while TX in flight */
    uint8_t  preread_active;   /* 1 = deferred job is reading next chunk */
    uint8_t  preread_slot;     /* Explicit slot (0/1) owned by deferred preread job */
    uint8_t  waiting_preread;  /* 1 = TX finished before preread completed */
    uint8_t  done_pending;     /* 1 = EVT_CHUNK_DONE error notify queued retry on next TICK */
    uint8_t  done_status;      /* Status code for pending EVT_CHUNK_DONE */
    uint8_t  file_eof;
    uint8_t  fd_open;
    uint16_t req_id;

    uint32_t obj_id;
    uint32_t fd;
    uint32_t preread_gen;      /* Monotonic generation guarding stale deferred jobs */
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
} GalStream;

typedef struct {
    int32_t  listener_id;
    int32_t  conn_id;
    int32_t  disc_udp_id;
    int32_t  budp_id;
    int32_t  draining_budp_id;
    uint16_t budp_port;
    uint16_t client_budp_port;
    uint32_t peer_ip_be;
    uint8_t  budp_opened;
    uint8_t  client_hello;
    uint8_t  client_use_budp;
    uint8_t  net_ref_held;
    uint8_t  perf_boosted;
    uint8_t  ap_started;
    uint8_t  ap_channel;     /* Active AP channel (36=5G, 6=2.4G, 0=none) */
    uint8_t  ap_req_channel; /* Requested AP channel (defaults to 36u) */
    uint8_t  ap_req_hs;      /* Requested High-Speed flag for deferred AP start */
    uint8_t  ap_req_force;   /* 1 = explicit remote AP start may override active STA */
    uint8_t  listener_has_accepted; /* 1 once on_tcp_accept() fires for current listener_id */

    uint32_t next_xfer_id;
    uint32_t last_activity_ms;
    uint32_t ap_start_ms;
    uint32_t conn_ipv4_be;
    uint8_t  ap_seen_up;
    uint8_t  wifi_down_ticks;
    uint8_t  pad_conn[2];

    /* Per-camera generated Standalone AP credentials (never hardcoded "12345678") */
    char     ap_ssid[24];
    char     ap_psk[16];
    uint8_t  ap_creds_ready;
    uint8_t  pad_ap[3];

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
    uint32_t batch_gen;
    uint32_t batch_off;
    uint32_t batch_ids[GAL_THUMB_BATCH_MAX];

    /* Pending sliced async DCIM scan job state (respects s5_sched <= 4 ms budget) */
    uint8_t  scan_active;
    uint8_t  scan_slot_mask;   /* bit0=SD1, bit1=SD2 */
    uint8_t  scan_force;
    uint8_t  scan_wait_kind;   /* GAL_SCAN_WAIT_* */
    uint8_t  scan_list_slot;
    uint8_t  pad_s0;
    uint16_t scan_req_id;
    uint16_t scan_list_limit;
    uint16_t pad_s1;
    uint32_t scan_list_start;
    uint32_t scan_gen;
    uint8_t  ui_rescan_deferred;
    uint8_t  pad_s2[3];

    /* Pending deferred verified-delete job state (<= 4 ms s5_sched budget) */
    uint8_t  del_active;
    uint8_t  del_slot;
    uint8_t  del_mask;
    uint8_t  del_media_type;
    uint16_t del_req_id;
    uint16_t pad_d0;
    uint32_t del_gen;
    uint32_t del_obj_id;
    uint32_t del_jpg_size;
    uint32_t del_raw_size;
    char     del_dir[9];
    char     del_stem[17];

    /* Live-sync shutter observer & read-only single-dir idle probe state */
    uint32_t shot_seq;
    uint32_t last_shot_ms;
    uint32_t last_notified_shot_seq;
    uint32_t scan_start_shot_seq;
    uint32_t change_seq;
    uint32_t probe_last_ms;
    uint32_t probe_due_ms;
    uint32_t probe_gen;
    uint8_t  probe_active;
    uint8_t  probe_due_armed;
    uint8_t  probe_post_shot_left;
    uint8_t  probe_parity;    /* 0 = hot newest DCF dir, 1 = full round-robin across root/all dirs */
    uint8_t  probe_hot_slot;
    uint8_t  probe_slot_next;
    uint8_t  probe_dir_idx;
    uint8_t  probe_phase;     /* 0 = root, 1 = subdir[probe_dir_idx] */
    uint8_t  ap_down_ticks;
    uint8_t  standby_owned;
    uint8_t  pad_p0[2];
    uint8_t  meta_wire[GAL_EXIF_WIRE_SZ];
    S5GalExifInfo exif_scratch;

    GalStream strm;
} GalServer;

static S5CoreApi        s_api_store;
static const S5CoreApi *s_api          = 0;
static const S5SysSvc  *s_sys_pwr      = 0;
static int            (*s_ctx_unreg_svc)(uint32_t fourcc) = 0;
static S5KvHandle       s_kv         = S5_KV_INVALID_HANDLE;
static S5SchedHandle    s_timer      = S5_SCHED_INVALID_HANDLE;
static S5PhotoHandle    s_photo_h    = S5_PHOTO_INVALID_HANDLE;
static int32_t          s_enable     = 0; /* Persisted UI toggle (Default OFF -> zero overhead) */
static int32_t          s_auto_perf  = 1; /* Auto High-Speed Wi-Fi while connected */
static int32_t          s_ap_en      = 0; /* Session-only standalone AP (never persisted across boot) */
static const S5BleBusSvc *s_ble_bus  = 0;
static int32_t          s_ble_en     = 0;
static uint8_t          s_ble_ep_reg = 0u;
static uint8_t          s_ble_active = 0u;
static uint8_t          s_boot_ready = 0u;
static uint8_t          s_running    = 0u;
static uint8_t          s_tearing_down = 0u;

static GalStore         s_store;
static GalServer        s_srv;

static inline uint8_t gal_load_u8(const uint8_t *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void gal_store_u8(uint8_t *p, uint8_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

/* ============================================================================
 * Small Formatting, Per-Camera AP Creds & Hardware Keep-Awake Helpers
 * ============================================================================ */

static uint32_t gal_now_ms(void) {
    return (s_api && s_api->tick_ms) ? s_api->tick_ms() : 0u;
}

static int gal_is_busy(void) {
    return (s_srv.scan_active || s_srv.batch_active || s_srv.del_active ||
            s_srv.strm.mode != GAL_STREAM_IDLE || s_srv.strm.tx_busy) ? 1 : 0;
}

static void gal_ui_invalidate(void) {
    if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
        s_api->ui_invalidate();
}

static uint32_t gal_append_ipv4(char *dst, uint32_t pos, uint32_t cap, uint32_t ip_be) {
    uint8_t b0 = (uint8_t)(ip_be & 0xFFu);
    uint8_t b1 = (uint8_t)((ip_be >> 8) & 0xFFu);
    uint8_t b2 = (uint8_t)((ip_be >> 16) & 0xFFu);
    uint8_t b3 = (uint8_t)((ip_be >> 24) & 0xFFu);
    s5_str_append_u32(dst, &pos, cap, b0);
    s5_str_append(dst, &pos, cap, ".");
    s5_str_append_u32(dst, &pos, cap, b1);
    s5_str_append(dst, &pos, cap, ".");
    s5_str_append_u32(dst, &pos, cap, b2);
    s5_str_append(dst, &pos, cap, ".");
    s5_str_append_u32(dst, &pos, cap, b3);
    return pos;
}

static uint64_t gal_splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static volatile uint32_t s_ap_creds_lock = 0u;

/* Generate (and persist in KV) a unique per-camera SSID suffix + independent 10-char WPA2/3 PSK.
 * SSID and PSK are derived with separate domain-separated SHA-256 digests so observing the
 * plaintext SSID reveals 0 bits of the PSK. Task-context only (never call from EGL render!). */
static void gal_ensure_ap_creds(void) {
    if (__atomic_load_n(&s_srv.ap_creds_ready, __ATOMIC_ACQUIRE)) return;
    while (__atomic_exchange_n(&s_ap_creds_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        if (s_api && s_api->yield_ms) s_api->yield_ms(1u);
    }
    if (__atomic_load_n(&s_srv.ap_creds_ready, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s_ap_creds_lock, 0u, __ATOMIC_RELEASE);
        return;
    }
    uint8_t secret[32];
    uint32_t got_len = 0u;
    int have_secret = 0;
    if (s_kv != S5_KV_INVALID_HANDLE && s_api && s_api->kv_get_blob &&
        s_api->kv_get_blob(s_kv, "ap_sec", secret, (uint32_t)sizeof(secret), &got_len) == 0 &&
        got_len == (uint32_t)sizeof(secret)) {
        have_secret = 1;
    }
    if (!have_secret) {
        uint8_t mix[96];
        memset(mix, 0, sizeof(mix));
        uint32_t tick = gal_now_ms();
        uint32_t addr = (uint32_t)(uintptr_t)&s_srv;
        gal_wr_u32le(mix + 0u, tick);
        gal_wr_u32le(mix + 4u, addr);
        gal_wr_u32le(mix + 8u, 0xA51F7C3Du);
#ifndef S5_HOST_TEST
        const volatile uint8_t *shm = (const volatile uint8_t *)(uintptr_t)S5_NET_SHM_PHYS_ADDR;
        const volatile S5NetShmHdr *hdr = (const volatile S5NetShmHdr *)shm;
        if (hdr->magic == S5_NET_SHM_MAGIC) {
            for (uint32_t tries = 0u; tries < 3u; ++tries) {
                s5_dmb_sy();
                uint32_t s1 = hdr->entropy_seq;
                if (s1 == 0u) break;
                if ((s1 & 1u) != 0u) continue;
                s5_dmb_sy();
                for (uint32_t i = 0u; i < 32u; ++i) mix[16u + i] = hdr->entropy[i];
                s5_dmb_sy();
                if (hdr->entropy_seq == s1) break;
                memset(mix + 16u, 0, 32u);
            }
        }
        const volatile uint8_t *eep = (const volatile uint8_t *)(uintptr_t)0x062E0000u;
        for (uint32_t i = 0u; i < 32u; ++i) mix[48u + i] = eep[i];
#else
        for (uint32_t i = 0u; i < 32u; ++i) mix[16u + i] = (uint8_t)(0x5Au + i * 17u + tick);
#endif
        if (s_api && s_api->fw_sha256) {
            s_api->fw_sha256(mix, (uint32_t)sizeof(mix), secret);
        } else {
            uint64_t sm = ((uint64_t)tick << 32) ^ (uint64_t)addr ^ 0xA51F7C3D9E3779B9ULL;
            for (uint32_t i = 0u; i < 4u; ++i) {
                uint64_t r = gal_splitmix64(&sm);
                for (uint32_t b = 0u; b < 8u; ++b) secret[i * 8u + b] = (uint8_t)(r >> (b * 8u));
            }
        }
        if (s_kv != S5_KV_INVALID_HANDLE && s_api && s_api->kv_set_blob)
            (void)s_api->kv_set_blob(s_kv, "ap_sec", secret, (uint32_t)sizeof(secret));
    }

    static const char k_hex[17] = "0123456789ABCDEF";
    static const char k_psk[33] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    uint8_t ssid_in[44], psk_in[44], ssid_h[32], psk_h[32];
    static const uint8_t k_dom_s[12] = "GAL-SSID-V2";
    static const uint8_t k_dom_p[12] = "GAL-PSK--V2";
    memcpy(ssid_in, k_dom_s, 12u); memcpy(ssid_in + 12u, secret, 32u);
    memcpy(psk_in,  k_dom_p, 12u); memcpy(psk_in  + 12u, secret, 32u);
    if (s_api && s_api->fw_sha256) {
        s_api->fw_sha256(ssid_in, (uint32_t)sizeof(ssid_in), ssid_h);
        s_api->fw_sha256(psk_in,  (uint32_t)sizeof(psk_in),  psk_h);
    } else {
        uint64_t s1 = 0x1122334455667788ULL, s2 = 0x99AABBCCDDEEFF00ULL;
        for (uint32_t i = 0u; i < 32u; ++i) {
            s1 ^= (uint64_t)secret[i] << ((i & 7u) * 8u);
            s2 ^= (uint64_t)secret[31u - i] << ((i & 7u) * 8u);
        }
        for (uint32_t i = 0u; i < 4u; ++i) {
            uint64_t r1 = gal_splitmix64(&s1), r2 = gal_splitmix64(&s2);
            for (uint32_t b = 0u; b < 8u; ++b) {
                ssid_h[i * 8u + b] = (uint8_t)(r1 >> (b * 8u));
                psk_h[i * 8u + b]  = (uint8_t)(r2 >> (b * 8u));
            }
        }
    }

    uint32_t pos = 0u;
    s5_str_append(s_srv.ap_ssid, &pos, sizeof(s_srv.ap_ssid), "Luminol-S5-");
    for (uint32_t i = 0u; i < 4u && pos + 1u < sizeof(s_srv.ap_ssid); ++i)
        s_srv.ap_ssid[pos++] = k_hex[ssid_h[i] & 15u];
    s_srv.ap_ssid[pos] = '\0';

    for (uint32_t i = 0u; i < 10u; ++i)
        s_srv.ap_psk[i] = k_psk[psk_h[i] & 31u];
    s_srv.ap_psk[10] = '\0';
    __atomic_store_n(&s_srv.ap_creds_ready, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ap_creds_lock, 0u, __ATOMIC_RELEASE);
}

static void gal_keep_awake_tick(void) {
#ifndef S5_HOST_TEST
    if (s_srv.conn_id < 0) return;
    if (gal_now_ms() - s_srv.last_activity_ms > GAL_KEEP_AWAKE_MS) return;
    if (s_sys_pwr && s_sys_pwr->pwr_keep_awake)
        s_sys_pwr->pwr_keep_awake(1);
#endif
}

static int gal_has_standby_api(void) {
    return (s_sys_pwr && s_sys_pwr->pwr_sleep && s_sys_pwr->pwr_wake_standby && s_sys_pwr->pwr_get_state) ? 1 : 0;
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

static int gal_is_ap_iface(const S5NetStatus *ns) {
    if (!ns) return 0;
    if (ns->if_name[0] != '\0') {
        return (ns->if_name[0] == 'a' && ns->if_name[1] == 'p' &&
                ns->if_name[2] == '0' && ns->if_name[3] == '\0') ? 1 : 0;
    }
    return (ns->ipv4_be == 0x0136A8C0u) ? 1 : 0;
}

static int gal_apply_perf(int enable_fast) {
    if (!s_api || !s_api->net_wifi_ctrl || !s_api->net_is_enabled || !s_api->net_is_enabled())
        return -1;
    if (enable_fast && !s_srv.perf_boosted) {
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode  = S5_NET_WIFI_MODE_PERF;
        req.flags = S5_NET_WIFI_F_HIGH_SPEED;
        if (s_api->net_wifi_ctrl(&req) != S5_NET_OK) return -1;
        s_srv.perf_boosted = 1u;
    } else if (!enable_fast && s_srv.perf_boosted) {
        /* Only restore Stock if galios itself boosted Perf mode; if user disabled
         * Auto High-Speed or disconnected, release our boost cleanly. */
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode  = S5_NET_WIFI_MODE_PERF;
        req.flags = 0u;
        if (s_api->net_wifi_ctrl(&req) != S5_NET_OK) return -1;
        s_srv.perf_boosted = 0u;
    }
    return 0;
}

/* Returns: 0 = AP started/active/stopped, S5_NET_ERR_BUSY (-7) if stock Wi-Fi owns MT6630, or <0 on error.
 * Note: s5netd wifi_ctrl_start_ap() calls wifi_ctrl_teardown() itself and honors
 * S5_NET_WIFI_F_HIGH_SPEED directly in req.flags (no redundant MODE_STOP needed on band switch). */
static int gal_apply_ap_ch(int enable_ap, uint8_t channel, int high_speed) {
    if (!s_api || !s_api->net_wifi_ctrl || !s_api->net_is_enabled || !s_api->net_is_enabled())
        return -1;
    uint8_t want_ch = (channel == 6u) ? 6u : 36u;
    if (enable_ap) {
        if (s_srv.ap_started && s_srv.ap_channel == want_ch) {
            (void)gal_apply_perf(high_speed ? 1 : 0);
            return 0;
        }
        gal_ensure_ap_creds();
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode    = S5_NET_WIFI_MODE_AP;
        req.channel = want_ch; /* 36 = 5 GHz VHT80, 6 = 2.4 GHz */
        req.flags   = high_speed ? S5_NET_WIFI_F_HIGH_SPEED : 0u;
        req.ipv4_be = 0u;      /* Default 192.168.54.1 */
        for (uint32_t i = 0u; s_srv.ap_ssid[i] && i < 31u; ++i) req.ssid[i] = s_srv.ap_ssid[i];
        for (uint32_t i = 0u; s_srv.ap_psk[i]  && i < 63u; ++i) req.psk[i]  = s_srv.ap_psk[i];
        int wrc = s_api->net_wifi_ctrl(&req);
        if (wrc != S5_NET_OK) return wrc;
        s_srv.ap_started    = 1u;
        s_srv.ap_channel    = want_ch;
        s_srv.ap_start_ms   = gal_now_ms();
        s_srv.ap_seen_up    = 0u;
        s_srv.ap_down_ticks = 0u;
        s_srv.perf_boosted  = high_speed ? 1u : 0u;
        return 0;
    } else if (s_srv.ap_started) {
        S5NetWifiCtrlReq req;
        memset(&req, 0, sizeof(req));
        req.mode = S5_NET_WIFI_MODE_STOP;
        (void)s_api->net_wifi_ctrl(&req);
        s_srv.ap_started    = 0u;
        s_srv.ap_channel    = 0u;
        s_srv.ap_start_ms   = 0u;
        s_srv.ap_seen_up    = 0u;
        s_srv.ap_down_ticks = 0u;
        s_srv.perf_boosted  = 0u; /* wifi_ctrl_teardown() resets CPU3 perf + SDIO HS */
    }
    return 0;
}

/* ============================================================================
 * Double-Buffered BUDP Streaming Engine
 * ============================================================================ */

static void gal_stream_close_fd(GalStream *st) {
    if (st->fd_open && s_api && s_api->file_close)
        s_api->file_close(st->fd);
    st->fd = 0u;
    st->fd_open = 0u;
}

static void gal_stream_reset(int force_clear_busy) {
    GalStream *st = &s_srv.strm;
    gal_stream_close_fd(st);
    st->preread_gen++;
    s_srv.batch_gen++;
    st->mode            = GAL_STREAM_IDLE;
    st->cancel_pending  = 0u;
    st->preread_active  = 0u;
    st->waiting_preread = 0u;
    st->done_pending    = 0u;
    st->done_status     = GAL_ST_OK;
    st->file_eof        = 0u;
    st->filled[0]       = 0u;
    st->filled[1]       = 0u;
    st->target_len[0]   = 0u;
    st->target_len[1]   = 0u;
    if (force_clear_busy) st->tx_busy = 0u;
    s_srv.batch_active  = 0u;
}

static uint32_t gal_next_xfer_id(void) {
    s_srv.next_xfer_id++;
    if (s_srv.next_xfer_id == 0u) s_srv.next_xfer_id = 1u;
    return s_srv.next_xfer_id;
}

static int  gal_stream_kick_preread_slot(uint8_t target_slot, uint32_t chunk_idx, uint32_t csz);
static int  gal_stream_kick_preread(void);
static void gal_stream_submit_current(void);
static void gal_stream_finish_chunk0(void);

static void gal_stream_emit_chunk_done_or_retry(uint32_t xid, uint8_t status) {
    GalStream *st = &s_srv.strm;
    uint8_t done[8];
    gal_wr_u32le(done + 0u, xid);
    gal_wr_u32le(done + 4u, status);
    if (gal_tcp_queue_frame(GAL_EVT_CHUNK_DONE, 0u, st->req_id, done, sizeof(done)) == 0) {
        gal_stream_reset(0);
    } else {
        /* TCP TX buffer momentarily full: retry on next S5_NET_EV_TICK before resetting */
        st->done_pending = 1u;
        st->done_status  = status;
    }
}

/* Deferred sliced SD reader (<= 64 KiB per tick) so CPU0 UI stays buttery smooth */
static void gal_preread_job(void *ctx) {
    uint32_t gen = (uint32_t)(uintptr_t)ctx;
    GalStream *st = &s_srv.strm;
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) {
        st->preread_active = 0u;
        return;
    }
    if (gen != st->preread_gen || st->cancel_pending || !st->preread_active || !st->fd_open) {
        return;
    }

    uint8_t slot = st->preread_slot;
    if (!st->tx_buf[slot] || st->filled[slot] >= st->target_len[slot] || st->file_rem == 0u) {
        st->preread_active = 0u;
        if (st->mode == GAL_STREAM_CHUNK0_LOAD) {
            gal_stream_finish_chunk0();
        } else if (st->waiting_preread && !st->tx_busy) {
            st->waiting_preread = 0u;
            gal_stream_submit_current();
        }
        return;
    }

    uint32_t want = st->target_len[slot] - st->filled[slot];
    if (want > GAL_SD_PREREAD_SLICE) want = GAL_SD_PREREAD_SLICE;
    if (want > st->file_rem) want = st->file_rem;

    uint32_t nr = s_api->file_read(st->fd, st->tx_buf[slot] + st->filled[slot], want);
    if (nr > 0u) {
        st->filled[slot] += nr;
        st->file_rem     -= nr;
    }
    if (nr == 0u || st->file_rem == 0u) {
        if (nr == 0u && st->mode != GAL_STREAM_CHUNK0_LOAD &&
            st->filled[slot] < st->target_len[slot]) {
            /* Mid-chunk SD I/O error or unexpected EOF: never deliver silently truncated data! */
            st->filled[slot] = 0u;
        }
        st->file_eof = 1u;
        gal_stream_close_fd(st);
    }

    if (st->filled[slot] < st->target_len[slot] && !st->file_eof) {
        if (s_api->sched_post_deferred &&
            s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_preread_job,
                                       (void *)(uintptr_t)st->preread_gen) == 0) {
            return;
        }
        st->preread_active = 0u;
        if (st->mode == GAL_STREAM_CHUNK0_LOAD) {
            gal_send_err(st->req_id, GAL_ST_ERR_BUSY);
            gal_stream_reset(1);
        } else if (st->tx_busy) {
            /* CPU3 BUDP DMA is still reading tx_buf[cur]: never clear tx_busy early! */
            gal_stream_close_fd(st);
            st->cancel_pending = 1u;
            st->done_status    = GAL_ST_ERR_BUSY;
        } else {
            gal_stream_emit_chunk_done_or_retry(st->base_xfer_id, GAL_ST_ERR_BUSY);
        }
        return;
    }

    st->preread_active = 0u;
    if (st->mode == GAL_STREAM_CHUNK0_LOAD) {
        gal_stream_finish_chunk0();
    } else if (st->waiting_preread && !st->tx_busy) {
        st->waiting_preread = 0u;
        gal_stream_submit_current();
    }
}

static int gal_stream_kick_preread_slot(uint8_t target_slot, uint32_t chunk_idx, uint32_t csz) {
    GalStream *st = &s_srv.strm;
    if (st->preread_active || st->file_eof || !st->fd_open || st->file_rem == 0u) return 0;
    if (!st->tx_buf[target_slot] || st->filled[target_slot] > 0u) return 0;

    if (csz > st->file_rem) csz = st->file_rem;
    if (csz == 0u) return 0;

    st->preread_gen++;
    st->preread_slot            = target_slot;
    st->target_len[target_slot] = csz;
    st->xfer_id[target_slot]    = st->base_xfer_id + chunk_idx;
    st->preread_active          = 1u;
    if (s_api->sched_post_deferred &&
        s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_preread_job,
                                   (void *)(uintptr_t)st->preread_gen) == 0) {
        return 0;
    }
    st->preread_active = 0u;
    return -1;
}

static int gal_stream_kick_preread(void) {
    GalStream *st = &s_srv.strm;
    if (st->cur_chunk + 1u >= st->total_chunks) return 0;
    uint8_t nxt = st->tx_slot ^ 1u;
    uint32_t csz = (st->file_rem < st->next_chunk_sz) ? st->file_rem : st->next_chunk_sz;
    return gal_stream_kick_preread_slot(nxt, st->cur_chunk + 1u, csz);
}

static void gal_stream_finish_chunk0(void) {
    GalStream *st = &s_srv.strm;
    if (st->mode != GAL_STREAM_CHUNK0_LOAD) return;
    if (s_srv.conn_id < 0 || st->cancel_pending) {
        gal_stream_reset(1);
        return;
    }
    uint32_t nr = st->filled[0];
    if (nr == 0u) {
        gal_send_err(st->req_id, GAL_ST_ERR_IO);
        gal_stream_reset(1);
        return;
    }
    if (nr < st->first_chunk_sz) {
        /* File shorter than catalog size: clamp cleanly to single chunk */
        st->total_size     = nr;
        st->first_chunk_sz = nr;
        st->total_chunks   = 1u;
        st->file_rem       = 0u;
        st->file_eof       = 1u;
        gal_stream_close_fd(st);
    }

    st->mode = GAL_STREAM_ASSET_WAIT;
    uint8_t rsp[28];
    rsp[0] = GAL_ST_OK; rsp[1] = GAL_XPORT_BUDP; rsp[2] = st->asset_kind; rsp[3] = 0u;
    gal_wr_u32le(rsp + 4u,  st->total_size);
    gal_wr_u32le(rsp + 8u,  st->first_chunk_sz);
    gal_wr_u32le(rsp + 12u, st->next_chunk_sz);
    gal_wr_u32le(rsp + 16u, st->base_xfer_id);
    gal_wr_u32le(rsp + 20u, st->total_chunks);
    gal_wr_u32le(rsp + 24u, st->obj_id);
    if (gal_tcp_queue_frame(GAL_RSP_ASSET_META, 0u, st->req_id, rsp, sizeof(rsp)) != 0) {
        gal_stream_reset(1);
        return;
    }
    s_srv.last_activity_ms = gal_now_ms();

    /* Start pre-reading chunk 1 while iOS arms its BUDP receiver! */
    gal_stream_kick_preread();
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
        gal_stream_emit_chunk_done_or_retry(st->base_xfer_id, GAL_ST_ERR_IO);
        return;
    }

    if (!s_api->net_budp_send_phys || s_srv.budp_id < 0 || !s_srv.budp_opened ||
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
        (void)gal_stream_kick_preread();
    } else {
        gal_send_err(st->req_id, GAL_ST_ERR_BUSY);
        gal_stream_reset(1);
    }
}

static void on_budp_ev(void *ctx, int32_t bid, uint32_t ev, const S5NetBudpDone *done) {
    (void)ctx;
    if (bid == s_srv.draining_budp_id && bid >= 0) {
        if (ev == S5_NET_EV_BUDP_TX_DONE || ev == S5_NET_EV_BUDP_CLOSED) {
            s_srv.strm.tx_busy     = 0u;
            s_srv.draining_budp_id = -1;
            if (!gal_load_u8(&s_running) && s_api && s_api->heap_free) {
                if (s_srv.strm.tx_buf[0]) { s_api->heap_free(s_srv.strm.tx_buf[0]); s_srv.strm.tx_buf[0] = 0; }
                if (s_srv.strm.tx_buf[1]) { s_api->heap_free(s_srv.strm.tx_buf[1]); s_srv.strm.tx_buf[1] = 0; }
            }
        }
        return;
    }
    if (bid != s_srv.budp_id) return;
    if (ev == S5_NET_EV_BUDP_OPENED) {
        s_srv.budp_opened = 1u;
        s_srv.budp_port   = s_api->net_budp_get_port ? s_api->net_budp_get_port(bid) : 0u;
        gal_ui_invalidate();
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

        if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) {
            gal_stream_reset(1);
            return;
        }
        if (st->cancel_pending) {
            if (st->done_status != GAL_ST_OK)
                gal_stream_emit_chunk_done_or_retry(st->base_xfer_id, st->done_status);
            else
                gal_stream_reset(1);
            return;
        }
        if (done->bytes_or_err < 0) {
            gal_stream_emit_chunk_done_or_retry(done->token, GAL_ST_ERR_IO);
            return;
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
        } else if (!st->preread_active && !st->file_eof && st->fd_open && st->file_rem > 0u) {
            uint32_t csz = (st->file_rem < st->next_chunk_sz) ? st->file_rem : st->next_chunk_sz;
            if (gal_stream_kick_preread_slot(st->tx_slot, st->cur_chunk, csz) == 0)
                st->waiting_preread = 1u;
            else
                gal_stream_emit_chunk_done_or_retry(st->base_xfer_id, GAL_ST_ERR_IO);
        } else {
            gal_stream_emit_chunk_done_or_retry(st->base_xfer_id, GAL_ST_ERR_IO);
        }
    }
}

/* ============================================================================
 * Sliced Async DCIM Scanner (1 subdir per s5_sched tick, <= 4 ms budget)
 * ============================================================================ */

static void gal_emit_hello_rsp(uint16_t req_id);
static void gal_emit_list_rsp(uint16_t req_id, uint8_t slot, uint16_t limit, uint32_t start);

static void gal_finish_async_scan(void) {
    uint8_t  wait_kind = s_srv.scan_wait_kind;
    uint16_t req_id    = s_srv.scan_req_id;
    uint8_t  lslot     = s_srv.scan_list_slot;
    uint16_t llim      = s_srv.scan_list_limit;
    uint32_t lstart    = s_srv.scan_list_start;

    s_srv.scan_active    = 0u;
    s_srv.scan_wait_kind = GAL_SCAN_WAIT_NONE;
    s_srv.last_activity_ms = gal_now_ms();

    /* P1-5: Restore shot_seq snapshotted at scan START (never swallow shots fired mid-scan!) */
    s_srv.last_notified_shot_seq = s_srv.scan_start_shot_seq;

    if (wait_kind == GAL_SCAN_WAIT_HELLO) {
        if (s_srv.conn_id >= 0) gal_emit_hello_rsp(req_id);
    } else if (wait_kind == GAL_SCAN_WAIT_LIST) {
        if (s_srv.conn_id >= 0) gal_emit_list_rsp(req_id, lslot, llim, lstart);
    } else if (wait_kind == GAL_SCAN_WAIT_UI_RESCAN) {
        if (s_api && s_api->ui_toast) s_api->ui_toast("gal.toast.rescan", 1500u);
        if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
            s_api->ui_invalidate();
    }
}

static void gal_scan_job(void *ctx) {
    uint32_t gen = (uint32_t)(uintptr_t)ctx;
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) {
        s_srv.scan_active = 0u;
        return;
    }
    if (!s_srv.scan_active || gen != s_srv.scan_gen) return;

    /* Execute ONE sliced step: either one subdir of current slot, or begin next slot */
    if (s_store.scan_in_prog) {
        if (gal_store_scan_step(&s_store)) {
            if (s_api->sched_post_deferred &&
                s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, gal_scan_job,
                                           (void *)(uintptr_t)s_srv.scan_gen) == 0) {
                return;
            }
            s_store.scan_in_prog = 0u;
            s_srv.scan_active = 0u;
            if (s_srv.scan_wait_kind == GAL_SCAN_WAIT_HELLO || s_srv.scan_wait_kind == GAL_SCAN_WAIT_LIST)
                gal_send_err(s_srv.scan_req_id, GAL_ST_ERR_BUSY);
            s_srv.scan_wait_kind = GAL_SCAN_WAIT_NONE;
            return;
        }
    }

    while (s_srv.scan_slot_mask != 0u) {
        uint8_t slot = (s_srv.scan_slot_mask & 1u) ? 0u : 1u;
        s_srv.scan_slot_mask &= (uint8_t)~(1u << slot);
        if (gal_store_scan_begin(&s_store, slot, s_srv.scan_force ? 1 : 0)) {
            if (s_api->sched_post_deferred &&
                s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, gal_scan_job,
                                           (void *)(uintptr_t)s_srv.scan_gen) == 0) {
                return;
            }
            s_store.scan_in_prog = 0u;
            s_srv.scan_active = 0u;
            if (s_srv.scan_wait_kind == GAL_SCAN_WAIT_HELLO || s_srv.scan_wait_kind == GAL_SCAN_WAIT_LIST)
                gal_send_err(s_srv.scan_req_id, GAL_ST_ERR_BUSY);
            s_srv.scan_wait_kind = GAL_SCAN_WAIT_NONE;
            return;
        }
    }

    gal_finish_async_scan();
}

static int gal_start_async_scan(uint8_t slot_mask, int force, uint8_t wait_kind,
                                uint16_t req_id, uint8_t list_slot,
                                uint16_t list_limit, uint32_t list_start) {
    if (s_srv.scan_active) return -1;
    s_srv.scan_gen++;
    s_srv.scan_active         = 1u;
    s_srv.scan_slot_mask      = slot_mask;
    s_srv.scan_force          = force ? 1u : 0u;
    s_srv.scan_wait_kind      = wait_kind;
    s_srv.scan_req_id         = req_id;
    s_srv.scan_list_slot      = list_slot;
    s_srv.scan_list_limit     = list_limit;
    s_srv.scan_list_start     = list_start;
    s_srv.scan_start_shot_seq = __atomic_load_n(&s_srv.shot_seq, __ATOMIC_ACQUIRE);

    if (s_api->sched_post_deferred &&
        s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, gal_scan_job,
                                   (void *)(uintptr_t)s_srv.scan_gen) == 0) {
        return 0;
    }
    s_srv.scan_active    = 0u;
    s_srv.scan_wait_kind = GAL_SCAN_WAIT_NONE;
    return -1;
}

/* ============================================================================
 * Batch Thumbnail Builder (Deferred: 1 cold SD read/tick so UI never stalls)
 * ============================================================================ */

static void gal_batch_thumb_job(void *ctx) {
    uint32_t gen = (uint32_t)(uintptr_t)ctx;
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) {
        s_srv.batch_active = 0u;
        return;
    }
    if (!s_srv.batch_active || gen != s_srv.batch_gen || s_srv.conn_id < 0) {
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

        /* Check DRAM cache first (0 ms); yield after 1 cold SD read to stay <= 4 ms/tick */
        uint32_t tlen = gal_store_cache_get_thumb(&s_store, oid, slab + s_srv.batch_off + 8u, rem - 8u);
        if (tlen == 0u) {
            tlen = gal_store_probe_and_thumb_ex(&s_store, oid, 0, slab + s_srv.batch_off + 8u, rem - 8u, 0);
            cold_reads++;
        }
        gal_wr_u32le(slab + s_srv.batch_off + 0u, oid);
        gal_wr_u32le(slab + s_srv.batch_off + 4u, tlen);
        s_srv.batch_off += 8u + tlen;
        s_srv.batch_packed++;
        s_srv.batch_idx++;

        if (cold_reads >= 1u && s_srv.batch_idx < s_srv.batch_count) {
            if (s_api->sched_post_deferred &&
                s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_batch_thumb_job,
                                           (void *)(uintptr_t)s_srv.batch_gen) == 0) {
                return;
            }
            s_srv.batch_active = 0u;
            gal_send_err(s_srv.batch_req_id, GAL_ST_ERR_BUSY);
            return;
        }
    }

    s_srv.batch_active = 0u;
    if (!s_srv.client_use_budp || !s_srv.budp_opened || s_srv.client_budp_port == 0u) {
        gal_send_err(s_srv.batch_req_id, GAL_ST_ERR_UNSUP);
        return;
    }
    uint32_t xid = gal_next_xfer_id();

    st->mode           = GAL_STREAM_THUMB_READY;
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

    /* RSP_THUMB_BATCH: [u8 status][u8 xport][u16 packed_count][u32 total_bytes][u32 xfer_id] = 12 B */
    uint8_t rsp[12];
    rsp[0] = GAL_ST_OK;
    rsp[1] = GAL_XPORT_BUDP;
    gal_wr_u16le(rsp + 2u, s_srv.batch_packed);
    gal_wr_u32le(rsp + 4u, s_srv.batch_off);
    gal_wr_u32le(rsp + 8u, xid);
    if (gal_tcp_queue_frame(GAL_RSP_THUMB_BATCH, 0u, s_srv.batch_req_id, rsp, sizeof(rsp)) != 0) {
        gal_stream_reset(1);
    }
    s_srv.last_activity_ms = gal_now_ms();
}

/* ============================================================================
 * TCP Control Command Dispatcher
 * ============================================================================ */

/* Zero-overhead read-only shutter observer invoked at IFD0 Software (0x0131) write time.
 * Leaves out_note empty so camera EXIF stays 100% stock. */
static void gal_on_shot_exif(void *ctx, char *out_note, uint32_t cap) {
    (void)ctx;
    if (out_note && cap > 0u) out_note[0] = '\0';
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) return;
    __atomic_store_n(&s_srv.last_shot_ms, gal_now_ms(), __ATOMIC_RELEASE);
    (void)__atomic_add_fetch(&s_srv.shot_seq, 1u, __ATOMIC_RELEASE);
}

static uint8_t gal_pick_hot_slot(void) {
    int has0 = (s_store.slots[0].scanned && s_store.slots[0].dir_count > 0u) ? 1 : 0;
    int has1 = (s_store.slots[1].scanned && s_store.slots[1].dir_count > 0u) ? 1 : 0;
    if (has0 && has1) {
        uint8_t s = s_srv.probe_hot_slot & 1u;
        s_srv.probe_hot_slot = (uint8_t)(s ^ 1u);
        return s;
    }
    if (has1 && !has0) return 1u;
    return 0u;
}

static void gal_probe_job(void *ctx) {
    uint32_t gen = (uint32_t)(uintptr_t)ctx;
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) {
        s_srv.probe_active = 0u;
        return;
    }
    if (!s_srv.probe_active || gen != s_srv.probe_gen || s_srv.conn_id < 0) return;
    s_srv.probe_active = 0u;

    /* Never touch SD bus while any transfer, batch, scan, or delete is active */
    if (gal_is_busy()) {
        /* Preserve pending post-shot follow-up probes instead of dropping them when busy */
        if (s_srv.probe_post_shot_left > 0u) {
            s_srv.probe_due_ms    = gal_now_ms() + 500u;
            s_srv.probe_due_armed = 1u;
        }
        return;
    }

    /* Strictly ONE dir_list() call per deferred tick (keeps s5_sched <= 4 ms budget).
     * 1. Post-shot follow-ups target the newest DCF folder first (catches delayed JPG/RW2 flush
     *    on the very first tick instead of probing DCIM root!), then check DCIM root on the final
     *    step to catch folder rollover (e.g. 100_PANA -> 101_PANA).
     * 2. Idle probes alternate: even ticks probe the hot newest DCF folder directly (2.5-5 s
     *    latency even with 10+ folders or empty SD2), odd ticks advance full round-robin across
     *    root & all DCF subdirs on both slots (zero blind spots). */
    int chg = -1;
    if (s_srv.probe_post_shot_left > 0u) {
        uint8_t step = s_srv.probe_post_shot_left--;
        uint8_t slot = gal_pick_hot_slot();
        const GalSlotCache *sc = &s_store.slots[slot];
        if (sc->scanned) {
            if (step == 1u || sc->dir_count == 0u) {
                chg = gal_store_probe_root_changed(&s_store, slot);
            } else {
                uint32_t newest_dir = (sc->dir_count <= GAL_STORE_MAX_DIRS)
                                    ? (sc->dir_count - 1u)
                                    : (GAL_STORE_MAX_DIRS - 1u);
                chg = gal_store_probe_dir_changed(&s_store, slot, newest_dir);
            }
        }
        if (s_srv.probe_post_shot_left > 0u) {
            s_srv.probe_due_ms    = gal_now_ms() + GAL_PROBE_AFTER_SHOT_MS;
            s_srv.probe_due_armed = 1u;
        }
    } else if ((s_srv.probe_parity & 1u) == 0u) {
        s_srv.probe_parity = 1u;
        uint8_t slot = gal_pick_hot_slot();
        const GalSlotCache *sc = &s_store.slots[slot];
        if (sc->scanned) {
            if (sc->dir_count > 0u) {
                uint32_t newest_dir = (sc->dir_count <= GAL_STORE_MAX_DIRS)
                                    ? (sc->dir_count - 1u)
                                    : (GAL_STORE_MAX_DIRS - 1u);
                chg = gal_store_probe_dir_changed(&s_store, slot, newest_dir);
            } else {
                chg = gal_store_probe_root_changed(&s_store, slot);
            }
        }
    } else {
        s_srv.probe_parity = 0u;
        uint8_t slot = s_srv.probe_slot_next & 1u;
        const GalSlotCache *sc = &s_store.slots[slot];
        if (!sc->scanned) {
            s_srv.probe_slot_next = (uint8_t)(slot ^ 1u);
            s_srv.probe_phase     = 0u;
            s_srv.probe_dir_idx   = 0u;
            return;
        }
        if (s_srv.probe_phase == 0u || sc->dir_count == 0u) {
            chg = gal_store_probe_root_changed(&s_store, slot);
            if (sc->dir_count > 0u) {
                s_srv.probe_phase   = 1u;
                s_srv.probe_dir_idx = 0u;
            } else {
                s_srv.probe_slot_next = (uint8_t)(slot ^ 1u);
                s_srv.probe_phase     = 0u;
            }
        } else {
            chg = gal_store_probe_dir_changed(&s_store, slot, s_srv.probe_dir_idx);
            s_srv.probe_dir_idx++;
            if (s_srv.probe_dir_idx >= sc->dir_count || s_srv.probe_dir_idx >= GAL_STORE_MAX_DIRS) {
                s_srv.probe_dir_idx   = 0u;
                s_srv.probe_phase     = 0u;
                s_srv.probe_slot_next = (uint8_t)(slot ^ 1u);
            }
        }
    }
    if (chg > 0) {
        s_srv.change_seq++;
    }
}

static void gal_emit_hello_rsp(uint16_t req_id) {
    uint32_t sd1_cnt = gal_store_live_count(&s_store, 0u);
    uint32_t sd2_cnt = gal_store_live_count(&s_store, 1u);
    uint32_t caps = GAL_CAP_RW2_PREVIEW | GAL_CAP_EXIF_GPS | GAL_CAP_LIVE_SYNC | GAL_CAP_DELETE;
    if (s_srv.budp_opened)   caps |= GAL_CAP_BUDP;
    if (s_srv.perf_boosted)  caps |= GAL_CAP_HIGH_SPEED;
    if (sd1_cnt > 0u)        caps |= GAL_CAP_SD1;
    if (sd2_cnt > 0u)        caps |= GAL_CAP_SD2;
    if (gal_has_standby_api()) caps |= GAL_CAP_STANDBY;

    uint8_t rsp[48];
    for (uint32_t i = 0u; i < sizeof(rsp); ++i) rsp[i] = 0u;
    gal_wr_u16le(rsp + 0u,  GAL_PROTO_VERSION);
    gal_wr_u16le(rsp + 2u,  s_srv.budp_opened ? s_srv.budp_port : 0u);
    gal_wr_u32le(rsp + 4u,  caps);
    gal_wr_u32le(rsp + 8u,  GAL_STREAM_CHUNK_SZ);
    gal_wr_u32le(rsp + 12u, sd1_cnt);
    gal_wr_u32le(rsp + 16u, sd2_cnt);
    const char *m = "LUMIX DC-S5";
    for (uint32_t i = 0u; m[i] && i < 27u; ++i) rsp[20u + i] = (uint8_t)m[i];

    (void)gal_tcp_queue_frame(GAL_RSP_HELLO, 0u, req_id, rsp, sizeof(rsp));
    gal_ui_invalidate();
}

static void gal_handle_hello(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request: [u16 proto_ver][u16 client_budp_port][u32 client_flags] (8 B) */
    uint16_t cli_port  = (plen >= 4u) ? gal_rd_u16le(p + 2u) : 0u;
    uint32_t cli_flags = (plen >= 8u) ? gal_rd_u32le(p + 4u) : 0u;

    s_srv.client_hello     = 1u;
    s_srv.client_budp_port = cli_port;
    s_srv.client_use_budp  = ((cli_flags & GAL_CLI_F_USE_BUDP) && cli_port != 0u) ? 1u : 0u;

    if (s_auto_perf || (cli_flags & GAL_CLI_F_REQ_HIGH_SPEED))
        gal_apply_perf(1);

    uint8_t need_mask = 0u;
    if (!s_store.slots[0].scanned || !s_store.slots[0].items) need_mask |= 1u;
    if (!s_store.slots[1].scanned || !s_store.slots[1].items) need_mask |= 2u;

    if (need_mask != 0u) {
        if (s_srv.scan_active) {
            uint8_t cur_bit = s_store.scan_in_prog ? (uint8_t)(1u << s_store.scan_slot) : 0u;
            s_srv.scan_slot_mask |= (uint8_t)(need_mask & (uint8_t)~cur_bit);
            if (s_srv.scan_wait_kind == GAL_SCAN_WAIT_NONE) {
                s_srv.scan_wait_kind = GAL_SCAN_WAIT_HELLO;
                s_srv.scan_req_id    = req_id;
            } else {
                gal_send_err(req_id, GAL_ST_ERR_BUSY);
            }
            return;
        }
        if (gal_start_async_scan(need_mask, 0, GAL_SCAN_WAIT_HELLO, req_id, 0u, 0u, 0u) == 0)
            return;
    }
    gal_emit_hello_rsp(req_id);
}

static void gal_emit_list_rsp(uint16_t req_id, uint8_t slot, uint16_t limit, uint32_t start) {
    uint32_t n0 = (slot == GAL_SLOT_SD1 || slot == GAL_SLOT_ALL) ? gal_store_live_count(&s_store, 0u) : 0u;
    uint32_t n1 = (slot == GAL_SLOT_SD2 || slot == GAL_SLOT_ALL) ? gal_store_live_count(&s_store, 1u) : 0u;
    uint32_t total = n0 + n1;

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
    /* P2-8: Single linear forward cursor per slot — O(N) per page instead of O(count * N) */
    uint32_t cur_slot = 0u, raw_idx = 0u, live_seen = 0u;
    uint32_t target_start = start;
    if (slot == GAL_SLOT_SD2) {
        cur_slot = 1u;
    } else if (slot == GAL_SLOT_ALL && start >= n0) {
        cur_slot = 1u;
        target_start = start - n0;
    }
    /* Advance to target_start in current slot */
    if (cur_slot < 2u) {
        const GalSlotCache *sc = &s_store.slots[cur_slot];
        while (sc->items && raw_idx < sc->item_count && live_seen < target_start) {
            if ((sc->items[raw_idx].flags & GAL_ITEM_F_DELETED) == 0u) live_seen++;
            raw_idx++;
        }
    }
    uint32_t emitted = 0u;
    while (emitted < count && cur_slot < 2u) {
        const GalSlotCache *sc = &s_store.slots[cur_slot];
        if (!sc->items || raw_idx >= sc->item_count) {
            if (slot == GAL_SLOT_ALL && cur_slot == 0u) {
                cur_slot = 1u;
                raw_idx = 0u;
                continue;
            }
            break;
        }
        const GalItem *it = &sc->items[raw_idx++];
        if ((it->flags & GAL_ITEM_F_DELETED) != 0u) continue;
        gal_store_encode_item(&s_store, body + pos, it);
        pos += GAL_LIST_ENTRY_WIRE_SZ;
        emitted++;
    }
    if (emitted != count) {
        payload_len = 12u + emitted * GAL_LIST_ENTRY_WIRE_SZ;
        gal_encode_hdr(dst, GAL_RSP_LIST, 0u, req_id, payload_len);
        gal_wr_u32le(body + 8u, emitted);
    }
    s_srv.tcp_tx_len += GAL_FRAME_HDR_SZ + payload_len;
    gal_tcp_flush();
}

static void gal_handle_list(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (8 B): [u8 slot][u8 force_rescan][u16 limit][u32 start_idx] */
    if (plen < 8u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    uint8_t  slot  = p[0];
    if (slot > GAL_SLOT_ALL) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    uint8_t  force = p[1];
    uint16_t limit = gal_rd_u16le(p + 2u);
    uint32_t start = gal_rd_u32le(p + 4u);

    uint8_t want_mask = 0u;
    if (slot == GAL_SLOT_SD1 || slot == GAL_SLOT_ALL) {
        if (force || !s_store.slots[0].scanned || !s_store.slots[0].items) want_mask |= 1u;
    }
    if (slot == GAL_SLOT_SD2 || slot == GAL_SLOT_ALL) {
        if (force || !s_store.slots[1].scanned || !s_store.slots[1].items) want_mask |= 2u;
    }

    if (want_mask != 0u) {
        /* Reject force rescan while a transfer/batch/scan/delete is active so obj_ids don't shift mid-flight */
        if (gal_is_busy()) {
            gal_send_err(req_id, GAL_ST_ERR_BUSY);
            return;
        }
        if (gal_start_async_scan(want_mask, force ? 1 : 0, GAL_SCAN_WAIT_LIST,
                                 req_id, slot, limit, start) != 0) {
            gal_send_err(req_id, GAL_ST_ERR_BUSY);
        }
        return;
    }

    gal_emit_list_rsp(req_id, slot, limit, start);
}

static void gal_handle_thumb_batch(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request: [u16 count][u16 reserved][u32 obj_id[0..count-1]] */
    if (plen < 4u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    if (gal_is_busy()) {
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
        return;
    }
    uint16_t cnt = gal_rd_u16le(p);
    if (cnt == 0u || plen < 4u + (uint32_t)cnt * 4u) {
        gal_send_err(req_id, GAL_ST_ERR_INVAL);
        return;
    }
    if (cnt > GAL_THUMB_BATCH_MAX) cnt = GAL_THUMB_BATCH_MAX;

    s_srv.batch_gen++;
    s_srv.batch_active = 1u;
    s_srv.batch_count  = (uint8_t)cnt;
    s_srv.batch_idx    = 0u;
    s_srv.batch_packed = 0u;
    s_srv.batch_req_id = req_id;
    s_srv.batch_off    = 0u;
    for (uint32_t i = 0u; i < cnt; ++i)
        s_srv.batch_ids[i] = gal_rd_u32le(p + 4u + i * 4u);

    /* Always defer so cold SD reads never block s5_net_poll */
    if (!s_api->sched_post_deferred ||
        s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_batch_thumb_job,
                                   (void *)(uintptr_t)s_srv.batch_gen) != 0) {
        s_srv.batch_active = 0u;
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
    }
}

static void gal_handle_meta(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (4 B): [u32 obj_id] */
    if (plen < 4u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    if (s_srv.scan_active || s_srv.del_active) { gal_send_err(req_id, GAL_ST_ERR_BUSY); return; }
    uint32_t oid = gal_rd_u32le(p);
    if (gal_store_probe_and_thumb(&s_store, oid, &s_srv.exif_scratch, 0, 0u) == 0u) {
        gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND);
        return;
    }
    gal_encode_exif(s_srv.meta_wire, &s_srv.exif_scratch);
    (void)gal_tcp_queue_frame(GAL_RSP_META, 0u, req_id, s_srv.meta_wire, sizeof(s_srv.meta_wire));
}

static void gal_emit_thumb_asset(uint16_t req_id, uint32_t oid) {
    GalStream *st = &s_srv.strm;
    uint32_t tlen = gal_store_cache_get_thumb(&s_store, oid, st->tx_buf[0], GAL_STREAM_CHUNK_SZ);
    if (tlen == 0u)
        tlen = gal_store_probe_and_thumb_ex(&s_store, oid, 0, st->tx_buf[0], GAL_STREAM_CHUNK_SZ, 0);
    if (tlen == 0u) { gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND); return; }

    uint32_t xid = gal_next_xfer_id();
    st->mode           = GAL_STREAM_ASSET_WAIT;
    st->asset_kind     = GAL_ASSET_THUMB;
    st->req_id         = req_id;
    st->obj_id         = oid;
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

    uint8_t rsp[28];
    rsp[0] = GAL_ST_OK; rsp[1] = GAL_XPORT_BUDP; rsp[2] = GAL_ASSET_THUMB; rsp[3] = 0u;
    gal_wr_u32le(rsp + 4u,  tlen);
    gal_wr_u32le(rsp + 8u,  tlen);
    gal_wr_u32le(rsp + 12u, tlen);
    gal_wr_u32le(rsp + 16u, xid);
    gal_wr_u32le(rsp + 20u, 1u);
    gal_wr_u32le(rsp + 24u, oid);
    if (gal_tcp_queue_frame(GAL_RSP_ASSET_META, 0u, req_id, rsp, sizeof(rsp)) != 0)
        gal_stream_reset(1);
}

static void gal_handle_get_asset(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (8 B): [u32 obj_id][u8 asset_kind][u8 flags][u16 reserved] */
    if (plen < 8u) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    if (gal_is_busy()) {
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
        return;
    }
    if (!s_srv.client_use_budp || !s_srv.budp_opened || s_srv.client_budp_port == 0u) {
        gal_send_err(req_id, GAL_ST_ERR_UNSUP);
        return;
    }
    uint32_t oid  = gal_rd_u32le(p);
    uint8_t  kind = p[4];
    if (kind > GAL_ASSET_FULL_RAW) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    GalItem *it = gal_store_find_noscan(&s_store, oid);
    if (!it) { gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND); return; }

    GalStream *st = &s_srv.strm;
    if (!st->tx_buf[0] || !st->tx_buf[1]) { gal_send_err(req_id, GAL_ST_ERR_OOM); return; }

    if (kind == GAL_ASSET_THUMB) {
        gal_emit_thumb_asset(req_id, oid);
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
    } else {
        /* GAL_ASSET_FULL_JPG or GAL_ASSET_PREVIEW (PREVIEW falls back to thumb on video / no embedded JPEG) */
        int allow_thumb_fallback = (kind != GAL_ASSET_FULL_JPG);
        if (allow_thumb_fallback && is_vid) {
            gal_emit_thumb_asset(req_id, oid);
            return;
        }
        if (it->has_jpg) {
            want_raw = 0;
            total_sz = it->jpg_size;
        } else if (it->has_raw) {
            if (gal_store_probe_and_thumb(&s_store, oid, &s_srv.exif_scratch, 0, 0u) &&
                (s_srv.exif_scratch.flags & GAL_EXIF_F_HAS_PREVIEW) && s_srv.exif_scratch.preview_len >= 1024u) {
                want_raw  = 1;
                start_off = s_srv.exif_scratch.preview_off;
                total_sz  = s_srv.exif_scratch.preview_len;
            } else if (allow_thumb_fallback) {
                gal_emit_thumb_asset(req_id, oid);
                return;
            } else {
                gal_send_err(req_id, GAL_ST_ERR_NOT_FOUND);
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
    if (!s_api->file_open || s_api->file_open(path, S5_FOPEN_READ, &fd) != 0) {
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
    /* P0-4: Overflow-free ceiling division even near 4 GiB */
    uint32_t total_chunks = 1u + (rem_after_first == 0u ? 0u : (1u + (rem_after_first - 1u) / next_sz));

    uint32_t base_xid = gal_next_xfer_id();
    if (base_xid > 0xFFFFFFFFu - total_chunks) base_xid = 1u;
    s_srv.next_xfer_id = base_xid + total_chunks;
    if (s_srv.next_xfer_id == 0u) s_srv.next_xfer_id = 1u;

    st->mode            = GAL_STREAM_CHUNK0_LOAD;
    st->asset_kind      = kind;
    st->req_id          = req_id;
    st->obj_id          = oid;
    st->tx_slot         = 0u;
    st->fd              = fd;
    st->fd_open         = 1u;
    st->total_size      = total_sz;
    st->file_rem        = total_sz;
    st->file_eof        = 0u;
    st->first_chunk_sz  = first_sz;
    st->next_chunk_sz   = next_sz;
    st->base_xfer_id    = base_xid;
    st->total_chunks    = total_chunks;
    st->cur_chunk       = 0u;
    st->filled[0]       = 0u;
    st->filled[1]       = 0u;
    st->xfer_id[0]      = base_xid;

    /* Load chunk 0 via sliced deferred SD reads (<= 64 KiB/tick) so s5_net_poll stays < 1 ms! */
    if (gal_stream_kick_preread_slot(0u, 0u, first_sz) != 0) {
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
        gal_stream_reset(1);
    }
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
    s_srv.batch_gen++;
    s_srv.batch_active = 0u;
    s_srv.del_gen++;
    s_srv.del_active   = 0u;
    /* Advance transfer IDs past any late in-flight cancel-SACK window (never wraps to 0). */
    for (uint32_t g = 0u; g < 4u; ++g)
        (void)gal_next_xfer_id();
    st->done_status  = GAL_ST_OK;
    st->done_pending = 0u;
    if (st->tx_busy) {
        /* CPU3 BUDP TX is in flight; close fd and await TX_DONE (iOS sends instant cancel-SACK) */
        st->preread_gen++;
        st->cancel_pending = 1u;
        st->preread_active = 0u;
        gal_stream_close_fd(st);
    } else {
        gal_stream_reset(0);
    }
}

static void gal_delete_job(void *ctx) {
    uint32_t gen = (uint32_t)(uintptr_t)ctx;
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) return;
    if (!s_srv.del_active || gen != s_srv.del_gen || s_srv.conn_id < 0) return;

    s_srv.del_active = 0u;

    uint8_t del_mask = 0u, rem_media = 0u;
    uint8_t st = gal_store_delete_verified(
        &s_store,
        s_srv.del_obj_id,
        s_srv.del_slot,
        s_srv.del_mask,
        s_srv.del_media_type,
        s_srv.del_jpg_size,
        s_srv.del_raw_size,
        s_srv.del_dir,
        s_srv.del_stem,
        &del_mask,
        &rem_media
    );
    if (st != GAL_ST_OK) {
        gal_send_err(s_srv.del_req_id, st);
    } else {
        uint8_t rsp[GAL_DEL_RSP_WIRE_SZ];
        rsp[0] = GAL_ST_OK;
        rsp[1] = del_mask;
        rsp[2] = rem_media;
        rsp[3] = 0u;
        gal_wr_u32le(rsp + 4u, s_srv.del_obj_id);
        (void)gal_tcp_queue_frame(GAL_RSP_DELETE, 0u, s_srv.del_req_id, rsp, sizeof(rsp));
    }
    s_srv.last_activity_ms = gal_now_ms();
    gal_ui_invalidate();
}

static void gal_handle_delete(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    /* Request (44 B LE):
     *   [0..3]   u32 obj_id
     *   [4]      u8  slot_idx
     *   [5]      u8  delete_mask (bit0=JPG/VID, bit1=RAW)
     *   [6]      u8  media_type
     *   [7]      u8  reserved
     *   [8..11]  u32 expected_jpg_size
     *   [12..15] u32 expected_raw_size
     *   [16..23] char expected_dir[8]
     *   [24..39] char expected_stem[16]
     *   [40..43] u32 reserved2 */
    if (plen < GAL_DEL_REQ_WIRE_SZ) { gal_send_err(req_id, GAL_ST_ERR_INVAL); return; }
    if (gal_is_busy()) {
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
        return;
    }

    s_srv.del_gen++;
    s_srv.del_active     = 1u;
    s_srv.del_req_id     = req_id;
    s_srv.del_obj_id     = gal_rd_u32le(p + 0u);
    s_srv.del_slot       = p[4];
    s_srv.del_mask       = p[5];
    s_srv.del_media_type = p[6];
    s_srv.del_jpg_size   = gal_rd_u32le(p + 8u);
    s_srv.del_raw_size   = gal_rd_u32le(p + 12u);
    for (uint32_t i = 0u; i < 8u; ++i)  s_srv.del_dir[i]  = (char)p[16u + i];
    s_srv.del_dir[8] = '\0';
    for (uint32_t i = 0u; i < 16u; ++i) s_srv.del_stem[i] = (char)p[24u + i];
    s_srv.del_stem[16] = '\0';

    if (!s_api->sched_post_deferred ||
        s_api->sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, gal_delete_job,
                                   (void *)(uintptr_t)s_srv.del_gen) != 0) {
        s_srv.del_active = 0u;
        gal_send_err(req_id, GAL_ST_ERR_BUSY);
    }
}

static void gal_handle_poll_status(uint16_t req_id) {
    uint32_t cur_shot = __atomic_load_n(&s_srv.shot_seq, __ATOMIC_ACQUIRE);
    uint32_t flags = 0u;
    if (cur_shot != s_srv.last_notified_shot_seq)
        flags |= GAL_STAT_F_SHOT_SETTLING;
    if (s_srv.scan_active)
        flags |= GAL_STAT_F_SCAN_ACTIVE;
    if (s_srv.batch_active || s_srv.del_active ||
        s_srv.strm.mode != GAL_STREAM_IDLE || s_srv.strm.tx_busy)
        flags |= GAL_STAT_F_BUSY;
    if (s_sys_pwr && s_sys_pwr->pwr_get_state) {
        S5PwrState pst;
        if (s_sys_pwr->pwr_get_state(&pst) == S5_PWR_OK) {
            if (pst.in_standby) flags |= GAL_STAT_F_STANDBY;
            else s_srv.standby_owned = 0u;
        }
    }

    uint8_t rsp[GAL_STATUS_RSP_WIRE_SZ];
    gal_wr_u32le(rsp + 0u,  s_srv.change_seq);
    gal_wr_u32le(rsp + 4u,  gal_store_live_count(&s_store, 0u));
    gal_wr_u32le(rsp + 8u,  gal_store_live_count(&s_store, 1u));
    gal_wr_u32le(rsp + 12u, flags);
    (void)gal_tcp_queue_frame(GAL_RSP_STATUS, 0u, req_id, rsp, sizeof(rsp));
}

static void gal_handle_set_standby(uint16_t req_id, const uint8_t *p, uint32_t plen) {
    if (!gal_has_standby_api()) {
        uint8_t rsp[4] = { GAL_ST_ERR_UNSUP, 0u, 0u, 0u };
        (void)gal_tcp_queue_frame(GAL_RSP_STANDBY, 0u, req_id, rsp, sizeof(rsp));
        return;
    }
    uint8_t en = (plen >= 1u) ? p[0] : 1u;

    int rc = en ? s_sys_pwr->pwr_sleep(S5_PWR_MODE_STANDBY, S5_PWR_F_CLOSE_UI | S5_PWR_F_ALLOW_NON_LV)
                : s_sys_pwr->pwr_wake_standby();
    if (rc == S5_PWR_OK)
        s_srv.standby_owned = en ? 1u : 0u;
    S5PwrState pst;
    memset(&pst, 0, sizeof(pst));
    (void)s_sys_pwr->pwr_get_state(&pst);
    if (!pst.in_standby)
        s_srv.standby_owned = 0u;

    uint8_t st = GAL_ST_OK;
    if (rc == S5_PWR_ERR_INVAL) st = GAL_ST_ERR_INVAL;
    else if (rc != S5_PWR_OK)   st = GAL_ST_ERR_BUSY;
    uint8_t err_abs = (rc < 0) ? (((-rc) > 255) ? 255u : (uint8_t)(-rc)) : 0u;

    uint8_t rsp[4] = { st, pst.in_standby, err_abs, 0u };
    (void)gal_tcp_queue_frame(GAL_RSP_STANDBY, 0u, req_id, rsp, sizeof(rsp));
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
    /* Require HELLO handshake before serving any gallery data commands */
    if (!s_srv.client_hello && type != GAL_CMD_HELLO && type != GAL_CMD_PING) {
        gal_send_err(req_id, GAL_ST_ERR_INVAL);
        return;
    }
    switch (type) {
        case GAL_CMD_HELLO:       gal_handle_hello(req_id, payload, plen);       break;
        case GAL_CMD_LIST:        gal_handle_list(req_id, payload, plen);        break;
        case GAL_CMD_THUMB_BATCH: gal_handle_thumb_batch(req_id, payload, plen); break;
        case GAL_CMD_META:        gal_handle_meta(req_id, payload, plen);        break;
        case GAL_CMD_GET_ASSET:   gal_handle_get_asset(req_id, payload, plen);   break;
        case GAL_CMD_STREAM_GO:   gal_handle_stream_go(req_id, payload, plen);   break;
        case GAL_CMD_CANCEL:      gal_handle_cancel(req_id);                     break;
        case GAL_CMD_SET_PERF:    gal_handle_set_perf(req_id, payload, plen);    break;
        case GAL_CMD_DELETE:      gal_handle_delete(req_id, payload, plen);      break;
        case GAL_CMD_POLL_STATUS: gal_handle_poll_status(req_id);                break;
        case GAL_CMD_SET_STANDBY: gal_handle_set_standby(req_id, payload, plen); break;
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
    s_srv.conn_ipv4_be     = 0u;
    s_srv.wifi_down_ticks  = 0u;
    s_srv.client_hello     = 0u;
    s_srv.client_budp_port = 0u;
    s_srv.client_use_budp  = 0u;
    s_srv.rx_len           = 0u;
    s_srv.tcp_tx_len       = 0u;
    s_srv.tcp_tx_off       = 0u;
    if (s_srv.scan_wait_kind == GAL_SCAN_WAIT_HELLO || s_srv.scan_wait_kind == GAL_SCAN_WAIT_LIST)
        s_srv.scan_wait_kind = GAL_SCAN_WAIT_NONE;
    s_srv.probe_gen++;
    s_srv.probe_active         = 0u;
    s_srv.probe_due_armed      = 0u;
    s_srv.probe_due_ms         = 0u;
    s_srv.probe_post_shot_left = 0u;
    s_srv.probe_parity         = 0u;
    s_srv.probe_hot_slot       = 0u;
    gal_handle_cancel(0u);
    gal_apply_perf(0);
    gal_ui_invalidate();
}

static void on_tcp_accept(void *ctx, int32_t lid, int32_t cid,
                          uint32_t peer_ip_be, uint16_t peer_port) {
    (void)ctx; (void)peer_port;
    if (lid != s_srv.listener_id) {
        if (s_api && s_api->net_tcp_close)
            (void)s_api->net_tcp_close(cid);
        return;
    }
    s_srv.listener_has_accepted = 1u;
    if (s_srv.conn_id >= 0 && s_srv.conn_id != cid)
        gal_drop_client(1);
    s_srv.conn_id          = cid;
    s_srv.peer_ip_be       = peer_ip_be;
    s_srv.conn_ipv4_be     = 0u;
    s_srv.wifi_down_ticks  = 0u;
    if (s_api->net_get_status) {
        S5NetStatus ns;
        memset(&ns, 0, sizeof(ns));
        if (s_api->net_get_status(&ns) == 0 && ns.wifi_up && ns.ipv4_be != 0u)
            s_srv.conn_ipv4_be = ns.ipv4_be;
    }
    s_srv.client_hello     = 0u;
    s_srv.client_budp_port = 0u;
    s_srv.client_use_budp  = 0u;
    s_srv.rx_len           = 0u;
    s_srv.tcp_tx_len       = 0u;
    s_srv.tcp_tx_off       = 0u;
    s_srv.last_activity_ms = gal_now_ms();
    gal_ui_invalidate();
}

static void on_tcp_ev(void *ctx, int32_t cid, uint32_t ev,
                      const uint8_t *data, uint32_t len) {
    (void)ctx;
    /* Check conn_id FIRST: listener_id and conn_id come from independent 0-based pools
     * (so listener_id == conn_id == 0 on the very first accepted client!). */
    if (cid == s_srv.conn_id) {
        if (ev == S5_NET_EV_CLOSED) {
            gal_drop_client(0);
            return;
        }
    } else if (cid == s_srv.listener_id && ev == S5_NET_EV_CLOSED) {
        if (!s_srv.listener_has_accepted ||
            !s_api || !s_api->net_is_enabled || !s_api->net_is_enabled()) {
            s_srv.listener_id           = -1;
            s_srv.listener_has_accepted = 0u;
        }
        return;
    } else {
        return;
    }
    if (ev == S5_NET_EV_TICK) {
        gal_tcp_flush();
        if (s_srv.strm.done_pending)
            gal_stream_emit_chunk_done_or_retry(s_srv.strm.base_xfer_id, s_srv.strm.done_status);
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

/* Static 48B LGLD beacon: offsets +8..+19 (budp_port, flags, sd1_cnt, sd2_cnt)
 * are intentionally zeroed pre-auth; clients learn them post-LATH via HELLO. */
static const uint8_t k_disc_bcn[GAL_DISC_RSP_SZ] = {
    'L', 'G', 'L', 'D',
    (uint8_t)(GAL_PROTO_VERSION & 0xFFu), (uint8_t)(GAL_PROTO_VERSION >> 8),
    (uint8_t)(GAL_TCP_PORT_DEFAULT & 0xFFu), (uint8_t)(GAL_TCP_PORT_DEFAULT >> 8),
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    'L', 'U', 'M', 'I', 'X', ' ', 'D', 'C', '-', 'S', '5', 0u
};

static void on_disc_udp_ev(void *ctx, int32_t uid, uint32_t ev,
                           uint32_t peer_ip_be, uint16_t peer_port,
                           const uint8_t *data, uint32_t len) {
    (void)ctx;
    if (uid != s_srv.disc_udp_id) return;
    /* P1-3: Clear disc_udp_id on UDP_ACK failure / close */
    if (ev == S5_NET_EV_CLOSED) {
        s_srv.disc_udp_id = -1;
        return;
    }
    if (ev != S5_NET_EV_UDP_RECV || !data || len < 4u) return;
    if (gal_rd_u32le(data) != GAL_DISC_MAGIC) return;

    /* Ignore our own broadcast beacons echoed back */
    if (len >= GAL_DISC_RSP_SZ) return;

    if (s_api && s_api->net_udp_sendto)
        (void)s_api->net_udp_sendto(uid, peer_ip_be, peer_port, k_disc_bcn, sizeof(k_disc_bcn));
}

/* ============================================================================
 * Service Start / Stop Lifecycle (Lazy Resources, 0 Overhead When OFF)
 * ============================================================================ */

static uint32_t s_beacon_ticks = 0u;

static void gal_stop_service(void);

static void gal_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down) || !s_api) return;
    gal_keep_awake_tick();

    /* Live-sync shutter debounce (wrap-safe signed delta!) + single-dir idle DCIM probe */
    if (s_srv.conn_id >= 0) {
        uint32_t cur_shot = __atomic_load_n(&s_srv.shot_seq, __ATOMIC_ACQUIRE);
        if (cur_shot != s_srv.last_notified_shot_seq) {
            uint32_t shot_ms = __atomic_load_n(&s_srv.last_shot_ms, __ATOMIC_ACQUIRE);
            if ((int32_t)(now_ms - shot_ms) >= (int32_t)GAL_SHOT_SETTLE_MS) {
                s_srv.last_notified_shot_seq = cur_shot;
                s_srv.change_seq++;
                s_srv.probe_post_shot_left   = 3u;
                s_srv.probe_due_ms           = now_ms + GAL_PROBE_AFTER_SHOT_MS;
                s_srv.probe_due_armed        = 1u;
            }
        }
        if (!gal_is_busy() && !s_srv.probe_active) {
            int due = (s_srv.probe_due_armed && (int32_t)(now_ms - s_srv.probe_due_ms) >= 0) ||
                      ((int32_t)(now_ms - s_srv.probe_last_ms) >= (int32_t)GAL_PROBE_INTERVAL_MS);
            if (due && s_api->sched_post_deferred) {
                s_srv.probe_last_ms   = now_ms;
                s_srv.probe_due_armed = 0u;
                s_srv.probe_due_ms    = 0u;
                s_srv.probe_gen++;
                s_srv.probe_active    = 1u;
                if (s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, gal_probe_job,
                                               (void *)(uintptr_t)s_srv.probe_gen) != 0) {
                    s_srv.probe_active = 0u;
                }
            }
        }
    }
    if (s_srv.ui_rescan_deferred && !gal_is_busy()) {
        s_srv.ui_rescan_deferred = 0u;
        (void)gal_start_async_scan(3u, 1, GAL_SCAN_WAIT_UI_RESCAN, 0u, 0u, 0u, 0u);
    }

    S5NetStatus ns;
    memset(&ns, 0, sizeof(ns));
    int has_ns = (s_api->net_get_status && s_api->net_get_status(&ns) == 0) ? 1 : 0;

    /* P1-3: If s5_net unexpectedly went down (s5netd crash/abort), stop service & free ~3.85 MiB heap */
    if (has_ns && !ns.enabled) {
        s_srv.net_ref_held = 0u;
        s_srv.ap_started   = 0u;
        s_srv.perf_boosted = 0u;
        gal_drop_client(0);
        gal_stop_service();
        s_enable = 0;
        gal_ui_invalidate();
        return;
    }

    /* Reconcile ap_started if system Wi-Fi switched ap0->wlan0, stopped ap0, or timed out.
     * Gate ap_seen_up latching and transient-down clearing behind a 2s post-start settle window
     * and 2 consecutive down ticks so 5G <-> 2.4G band switches never orphan the new ap0. */
    if (s_srv.ap_started && has_ns && ns.linux_ready) {
        int ap_cleared = 0;
        int32_t elapsed = (int32_t)(now_ms - s_srv.ap_start_ms);
        if (elapsed >= 2000 && ns.wifi_up && ns.ipv4_be != 0u && gal_is_ap_iface(&ns)) {
            s_srv.ap_seen_up    = 1u;
            s_srv.ap_down_ticks = 0u;
        } else if (ns.wifi_up && ns.ipv4_be != 0u && !gal_is_ap_iface(&ns)) {
            if (elapsed >= 2000 && s_srv.ap_seen_up) {
                if (++s_srv.ap_down_ticks >= 2u)
                    ap_cleared = 1;
            }
        } else if (elapsed >= 2000 && s_srv.ap_seen_up && (!ns.wifi_up || ns.ipv4_be == 0u)) {
            if (++s_srv.ap_down_ticks >= 2u)
                ap_cleared = 1;
        } else if (!s_srv.ap_seen_up && elapsed >= 25000) {
            ap_cleared = 1;
        }
        if (ap_cleared) {
            s_srv.ap_started    = 0u;
            s_srv.ap_channel    = 0u;
            s_srv.ap_start_ms   = 0u;
            s_srv.ap_seen_up    = 0u;
            s_srv.ap_down_ticks = 0u;
            s_srv.perf_boosted  = 0u;
            s_ap_en             = 0;
            gal_ui_invalidate();
        }
    }

    /* Drop ghost client on Wi-Fi down (2 ticks), IPv4 switch, or idle timeout */
    if (s_srv.conn_id >= 0) {
        if (has_ns && (!ns.wifi_up || ns.ipv4_be == 0u)) {
            if (++s_srv.wifi_down_ticks >= 2u) {
                gal_drop_client(1);
            }
        } else if (has_ns && ns.wifi_up && ns.ipv4_be != 0u) {
            s_srv.wifi_down_ticks = 0u;
            if (s_srv.conn_ipv4_be == 0u) {
                s_srv.conn_ipv4_be = ns.ipv4_be;
            } else if (ns.ipv4_be != s_srv.conn_ipv4_be) {
                gal_drop_client(1);
            }
        }
        if (s_srv.conn_id >= 0 &&
            !s_srv.scan_active && !s_srv.batch_active && !s_srv.del_active &&
            (s_srv.strm.mode == GAL_STREAM_IDLE ||
             s_srv.strm.mode == GAL_STREAM_ASSET_WAIT ||
             s_srv.strm.mode == GAL_STREAM_THUMB_READY) &&
            !s_srv.strm.tx_busy && !s_srv.strm.preread_active &&
            (int32_t)(now_ms - s_srv.last_activity_ms) >= (int32_t)GAL_CLIENT_IDLE_TIMEOUT_MS) {
            gal_drop_client(1);
        }
    }

    /* Lazy-open listeners once CPU3 s5netd is ready */
    if (has_ns && ns.linux_ready &&
        (s_srv.listener_id < 0 || s_srv.disc_udp_id < 0 ||
         (s_api->net_budp_open && s_srv.budp_id < 0))) {
        if (s_srv.listener_id < 0 && s_api->net_tcp_listen) {
            s_srv.listener_has_accepted = 0u;
            s_srv.listener_id = s_api->net_tcp_listen(GAL_TCP_PORT_DEFAULT, on_tcp_accept, on_tcp_ev, 0);
        }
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
        gal_ui_invalidate();
    }
    /* Retry deferred AP start once linux_ready is up (never tramples active STA unless forced) */
    if (has_ns && ns.linux_ready && s_ap_en && !s_srv.ap_started) {
        if (!ns.wifi_up || s_srv.ap_req_force) {
            uint8_t ch = (s_srv.ap_req_channel == 6u) ? 6u : 36u;
            uint8_t hs = s_srv.ap_req_hs ? 1u : 0u;
            s_srv.ap_req_force = 0u;
            int ap_rc = gal_apply_ap_ch(1, ch, hs);
            if (ap_rc != 0) s_ap_en = 0; /* Clear on error (BUSY) or external STA active */
        } else if (!gal_is_ap_iface(&ns)) {
            s_ap_en = 0;
        }
    }

    /* While idle with Wi-Fi up, emit a 48B LGLD beacon every 2s so iOS auto-discovers immediately */
    if (has_ns && ns.linux_ready && ns.wifi_up && ns.ipv4_be != 0u &&
        s_srv.conn_id < 0 && s_srv.disc_udp_id >= 0 && s_api->net_udp_sendto) {
        s_beacon_ticks++;
        if ((s_beacon_ticks & 3u) == 1u) {
            uint32_t sub_bcast = (ns.ipv4_be & 0x00FFFFFFu) | 0xFF000000u;
            (void)s_api->net_udp_sendto(s_srv.disc_udp_id, sub_bcast, GAL_UDP_DISC_PORT, k_disc_bcn, sizeof(k_disc_bcn));
            (void)s_api->net_udp_sendto(s_srv.disc_udp_id, 0xFFFFFFFFu, GAL_UDP_DISC_PORT, k_disc_bcn, sizeof(k_disc_bcn));
        }
    }
}

static int gal_start_service(int from_ui) {
    if (gal_load_u8(&s_running)) return 0;
    if (s_srv.strm.tx_busy) return S5_NET_ERR_BUSY; /* Never reuse DMA slabs while late TX drains */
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

    /* P1-5: Require both TX slabs and io_scratch; roll back cleanly on partial OOM */
    if (!s_srv.strm.tx_buf[0] || !s_srv.strm.tx_buf[1] || !s_store.io_scratch) {
        gal_stop_service();
        return -1;
    }

    gal_store_u8(&s_running, 1u);
    if (s_photo_h == S5_PHOTO_INVALID_HANDLE && s_api->photo_register) {
        S5PhotoEffectSpec pspec;
        memset(&pspec, 0, sizeof(pspec));
        pspec.plugin_fourcc = FOURCC_GALIOS;
        pspec.flags         = S5_PHOTO_FLAG_NO_DAG_SERIAL;
        pspec.process       = 0; /* Zero CDU & Still-DAG overhead */
        pspec.on_exif       = gal_on_shot_exif;
        s_photo_h = s_api->photo_register(&pspec);
    }
    if (s_api->sched_add_timer && s_timer == S5_SCHED_INVALID_HANDLE)
        s_timer = s_api->sched_add_timer(GAL_TIMER_MS, gal_timer_cb, 0);

    gal_timer_cb(0, gal_now_ms());
    S5_API_LOG(s_api, "galios: started (:5588 TCP / :5589 UDP / BUDP)\n");
    return 0;
}

static void gal_reset_inactive_gens(void) {
    s_srv.batch_gen++;
    s_srv.scan_gen++;
    s_srv.del_gen++;
    s_srv.probe_gen++;
    s_srv.batch_active           = 0u;
    s_srv.scan_active            = 0u;
    s_srv.del_active             = 0u;
    s_srv.probe_active           = 0u;
    s_srv.probe_due_armed        = 0u;
    s_srv.probe_due_ms           = 0u;
    s_srv.probe_last_ms          = 0u;
    s_srv.probe_post_shot_left   = 0u;
    s_srv.probe_parity           = 0u;
    s_srv.probe_hot_slot         = 0u;
    s_srv.probe_slot_next        = 0u;
    s_srv.probe_dir_idx          = 0u;
    s_srv.probe_phase            = 0u;
    s_srv.last_notified_shot_seq = __atomic_load_n(&s_srv.shot_seq, __ATOMIC_ACQUIRE);
    s_srv.scan_wait_kind         = GAL_SCAN_WAIT_NONE;
    s_srv.ui_rescan_deferred     = 0u;
}

static void gal_clear_runtime_handles(void) {
    s_srv.conn_id               = -1;
    s_srv.listener_id           = -1;
    s_srv.listener_has_accepted = 0u;
    s_srv.disc_udp_id           = -1;
    s_srv.budp_id               = -1;
    s_srv.budp_opened           = 0u;
    s_srv.budp_port             = 0u;
    s_srv.client_hello          = 0u;
    s_srv.client_budp_port      = 0u;
    s_srv.client_use_budp       = 0u;
    s_srv.net_ref_held          = 0u;
    s_srv.perf_boosted          = 0u;
    s_srv.ap_started            = 0u;
    s_srv.ap_channel            = 0u;
    s_srv.ap_req_hs             = 0u;
    s_srv.ap_req_force          = 0u;
    s_srv.ap_start_ms      = 0u;
    s_srv.ap_seen_up       = 0u;
    s_srv.ap_down_ticks    = 0u;
    s_srv.standby_owned    = 0u;
    s_srv.conn_ipv4_be     = 0u;
    s_srv.wifi_down_ticks  = 0u;
    s_ap_en                = 0;
    s_srv.rx_len           = 0u;
    s_srv.tcp_tx_len       = 0u;
    s_srv.tcp_tx_off       = 0u;
}

static void gal_stop_service(void) {
    gal_store_u8(&s_running, 0u);
    gal_reset_inactive_gens();

    if (s_photo_h != S5_PHOTO_INVALID_HANDLE && s_api && s_api->photo_unregister) {
        (void)s_api->photo_unregister(s_photo_h);
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
    }
    if (s_timer != S5_SCHED_INVALID_HANDLE && s_api && s_api->sched_del_timer) {
        s_api->sched_del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }

    /* P0-2: Capture whether a CPU3 BUDP DMA TX is currently in flight BEFORE resetting state */
    uint8_t budp_dma_active = (s_srv.strm.tx_busy && s_srv.budp_id >= 0) ? 1u : 0u;
    gal_stream_reset(0);

    if (s_api) {
        if (s_srv.conn_id >= 0 && s_api->net_tcp_close)
            (void)s_api->net_tcp_close(s_srv.conn_id);
        if (s_srv.listener_id >= 0 && s_api->net_tcp_unlisten)
            (void)s_api->net_tcp_unlisten(s_srv.listener_id);
        if (s_srv.disc_udp_id >= 0 && s_api->net_udp_close)
            (void)s_api->net_udp_close(s_srv.disc_udp_id);
        if (s_srv.budp_id >= 0 && s_api->net_budp_close) {
            int brc = s_api->net_budp_close(s_srv.budp_id);
            if (brc == S5_NET_ERR_NOT_FOUND || brc == S5_NET_ERR_DISABLED) {
                /* Core already detached/drained BUDP slot (e.g. plugin_unload): skip 500 ms wait */
                budp_dma_active    = 0u;
                s_srv.strm.tx_busy = 0u;
            }
        }

        /* P0-2: Drain in-flight CPU3 BUDP DMA before freeing tx_buf[0/1] so /proc/s5_dma cannot UAF! */
        if (budp_dma_active && s_api->net_is_enabled && s_api->net_is_enabled()) {
            uint32_t t0 = gal_now_ms();
            for (uint32_t iter = 0u; iter < 250u && s_srv.strm.tx_busy; ++iter) {
                if (s_api->net_poll) (void)s_api->net_poll();
                if (!s_srv.strm.tx_busy) break;
                if (gal_now_ms() - t0 >= GAL_BUDP_DRAIN_MAX_MS) break;
                if (s_api->yield_ms) s_api->yield_ms(2u);
                else break;
            }
        }
        if (s_srv.strm.tx_busy && s_srv.budp_id >= 0)
            s_srv.draining_budp_id = s_srv.budp_id;
        else
            s_srv.draining_budp_id = -1;

        if (s_srv.ap_started)
            (void)gal_apply_ap_ch(0, 0u, 0); /* MODE_STOP teardown clears perf + SDIO HS on CPU3 too */
        else
            (void)gal_apply_perf(0);

        if (s_srv.standby_owned && s_sys_pwr && s_sys_pwr->pwr_wake_standby)
            (void)s_sys_pwr->pwr_wake_standby();
        s_srv.standby_owned = 0u;
        if (s_srv.net_ref_held && s_api->net_set_enabled)
            (void)s_api->net_set_enabled(0);
        if (s_srv.strm.tx_busy && s_api->net_get_status) {
            S5NetStatus ns;
            memset(&ns, 0, sizeof(ns));
            if (s_api->net_get_status(&ns) == 0 && !ns.enabled && !ns.linux_ready) {
                /* s5_net fully stopped CPU3 & wiped budps[] without emitting TX_DONE */
                s_srv.strm.tx_busy     = 0u;
                s_srv.draining_budp_id = -1;
            }
        }
    }

    gal_clear_runtime_handles();

    /* Only free DMA slabs after verified quiescence (never free if CPU3 DMA drain timed out) */
    if (!s_srv.strm.tx_busy && s_api && s_api->heap_free) {
        if (s_srv.strm.tx_buf[0]) { s_api->heap_free(s_srv.strm.tx_buf[0]); s_srv.strm.tx_buf[0] = 0; }
        if (s_srv.strm.tx_buf[1]) { s_api->heap_free(s_srv.strm.tx_buf[1]); s_srv.strm.tx_buf[1] = 0; }
    }
    gal_store_free_ex(&s_store, 1);
}

static void gal_deferred_autostart(void *ctx) {
    (void)ctx;
    if (gal_load_u8(&s_tearing_down) || !s_enable || gal_load_u8(&s_running)) return;
    if (gal_start_service(0) != 0) {
        /* P1-5: Keep UI toggle synchronized with actual running state on permanent startup failure */
        s_enable = 0;
        gal_ui_invalidate();
    }
}

/* ============================================================================
 * Luminol Camera UI Callbacks
 * ============================================================================ */

static int32_t ui_get_en(void *ctx)   { (void)ctx; return gal_load_u8(&s_running) ? 1 : s_enable; }
static int32_t ui_get_perf(void *ctx) { (void)ctx; return s_auto_perf; }
static int32_t ui_get_ap(void *ctx)   { (void)ctx; return s_ap_en; }

static void ui_set_en(void *ctx, int32_t v) {
    (void)ctx;
    int32_t nv = v ? 1 : 0;
    if (!s_boot_ready) {
        /* Boot KV replay: record flag only; actual network startup is deferred in on_config_ready */
        s_enable = nv;
        return;
    }
    if (nv) {
        if (!gal_load_u8(&s_running)) {
            if (gal_start_service(1) != 0) return;
        }
        s_enable = 1;
        if (s_api->ui_toast) s_api->ui_toast("gal.toast.on", 1500u);
    } else {
        int was_running = gal_load_u8(&s_running) ? 1 : 0;
        s_enable = 0;
        s_ap_en  = 0;
        if (was_running) {
            gal_stop_service();
            if (s_api->ui_toast) s_api->ui_toast("gal.toast.off", 1500u);
        }
    }
    if (s_api->ui_invalidate) s_api->ui_invalidate();
}

static void ui_set_perf(void *ctx, int32_t v) {
    (void)ctx;
    s_auto_perf = v ? 1 : 0;
    if (!s_boot_ready) return;
    if (gal_load_u8(&s_running) && s_srv.conn_id >= 0) gal_apply_perf(s_auto_perf);
}

static void ui_set_ap(void *ctx, int32_t v) {
    (void)ctx;
    if (!s_boot_ready) return; /* Session-only: never restore AP from boot KV */
    if (v && !gal_load_u8(&s_running)) {
        s_ap_en = 0;
        if (s_api->ui_invalidate) s_api->ui_invalidate();
        return;
    }
    if (v) gal_ensure_ap_creds();
    s_ap_en = v ? 1 : 0;
    if (gal_load_u8(&s_running)) {
        uint8_t ch = (s_srv.ap_req_channel == 6u) ? 6u : 36u;
        s_srv.ap_req_hs    = s_srv.perf_boosted ? 1u : 0u;
        s_srv.ap_req_force = s_ap_en ? 1u : 0u;
        int ap_rc = gal_apply_ap_ch(s_ap_en, ch, s_srv.ap_req_hs ? 1 : 0);
        if (ap_rc == 0) s_srv.ap_req_force = 0u;
        if (s_ap_en && ap_rc != 0) {
            s_ap_en            = 0;
            s_srv.ap_req_force = 0u;
        }
    }
    if (s_api->ui_invalidate) s_api->ui_invalidate();
}

static void ui_fmt_addr(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!gal_load_u8(&s_running)) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "gal.st.off"));
        return;
    }
    S5NetStatus ns;
    memset(&ns, 0, sizeof(ns));
    if (!s_api->net_get_status || s_api->net_get_status(&ns) != 0 || !ns.linux_ready) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "gal.st.starting"));
        return;
    }
    if (!ns.wifi_up || ns.ipv4_be == 0u) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "gal.st.wait_wifi"));
        return;
    }
    (void)gal_append_ipv4(buf, 0u, cap, ns.ipv4_be);
}

static void ui_fmt_ap_info(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    /* Pure read-only EGL render callback: never touch KV/heap/mutex here! */
    if (!s_ap_en || !__atomic_load_n(&s_srv.ap_creds_ready, __ATOMIC_ACQUIRE)) {
        s5_str_append(buf, &pos, cap, "-");
        return;
    }
    s5_str_append(buf, &pos, cap, s_srv.ap_ssid);
    s5_str_append(buf, &pos, cap, " / ");
    s5_str_append(buf, &pos, cap, s_srv.ap_psk);
}

static void ui_fmt_client(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!gal_load_u8(&s_running)) {
        s5_str_append(buf, &pos, cap, "-");
        return;
    }
    if (s_srv.conn_id < 0) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "gal.st.idle"));
        return;
    }
    const char *lbl = (s_srv.client_use_budp && s_srv.budp_opened)
                    ? S5_API_TR(s_api, "gal.st.conn_budp")
                    : S5_API_TR(s_api, "gal.st.conn_tcp");
    s5_str_append(buf, &pos, cap, lbl);
}

static void ui_fmt_stats(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!gal_load_u8(&s_running)) {
        s5_str_append(buf, &pos, cap, "-");
        return;
    }
    uint32_t total = gal_store_live_count(&s_store, 0u) + gal_store_live_count(&s_store, 1u);
    s5_str_append_u32(buf, &pos, cap, total);
}

static void ui_act_rescan(void *ctx) {
    (void)ctx;
    if (!gal_load_u8(&s_running) || gal_load_u8(&s_tearing_down)) return;
    /* P1-8: Never invalidate obj_ids mid-transfer; defer until stream/batch/delete is idle */
    if (gal_is_busy()) {
        s_srv.ui_rescan_deferred = 1u;
        return;
    }
    (void)gal_start_async_scan(3u, 1, GAL_SCAN_WAIT_UI_RESCAN, 0u, 0u, 0u, 0u);
}

/* ============================================================================
 * Inter-Plugin Service (S5_SVC_GALIOS v1 — used by Core S5_SVC_BLEBUS EP_WIFI)
 * ============================================================================ */

static int gal_svc_remote_start(uint8_t band, uint8_t high_speed) {
    if (gal_load_u8(&s_tearing_down) || !s_api) return -1;
    uint8_t want_ch = (band == 2u) ? 6u : 36u;
    int started_here = 0;

    /* Session-only remote start: NEVER mutate persisted `s_enable`, so opening/closing
     * the Luminol menu later cannot persist a one-off BLE Wi-Fi session into boot KV! */
    if (!gal_load_u8(&s_running)) {
        if (gal_start_service(0) != 0) return -1;
        started_here = 1;
    }

    if (band != 0u) {
        gal_ensure_ap_creds();
        s_srv.ap_req_channel = want_ch;
        s_srv.ap_req_hs      = high_speed ? 1u : 0u;
        s_srv.ap_req_force   = 1u;
        s_ap_en = 1;
        S5NetStatus ns;
        memset(&ns, 0, sizeof(ns));
        if (s_api->net_get_status && s_api->net_get_status(&ns) == 0 && ns.linux_ready) {
            int ap_rc = gal_apply_ap_ch(1, want_ch, high_speed ? 1 : 0);
            s_srv.ap_req_force = 0u;
            if (ap_rc < 0) {
                s_ap_en = 0;
                /* BUG-3: Roll back freshly started service so heap/timer aren't leaked on failure */
                if (started_here)
                    gal_stop_service();
                return ap_rc;
            }
        }
    } else {
        (void)gal_apply_perf(high_speed ? 1 : 0);
    }

    if (s_api->ui_toast) s_api->ui_toast("gal.toast.on", 1500u);
    gal_ui_invalidate();
    return 0;
}

static int gal_svc_remote_stop(uint8_t stop_service) {
    if (gal_load_u8(&s_tearing_down)) return -1;
    s_ap_en = 0;
    (void)gal_apply_ap_ch(0, 0u, 0);
    if (stop_service && gal_load_u8(&s_running)) {
        s_enable = 0;
        gal_stop_service();
        if (s_api && s_api->ui_toast) s_api->ui_toast("gal.toast.off", 1500u);
    }
    gal_ui_invalidate();
    return 0;
}

static int gal_svc_get_wifi_info(S5GaliosWifiInfo *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(S5GaliosWifiInfo);
    uint32_t fl = 0u;
    if (gal_load_u8(&s_running)) {
        fl |= S5_GAL_WIFI_F_RUNNING;
        out->tcp_port = GAL_TCP_PORT_DEFAULT;
    }
    if (s_srv.ap_started)   fl |= S5_GAL_WIFI_F_AP_ACTIVE;
    if (s_srv.perf_boosted) fl |= S5_GAL_WIFI_F_HIGH_SPEED;

    S5NetStatus ns;
    memset(&ns, 0, sizeof(ns));
    if (s_api && s_api->net_get_status && s_api->net_get_status(&ns) == 0 &&
        ns.wifi_up && ns.ipv4_be != 0u) {
        /* When AP is active/starting, only report WIFI_UP once ap0 (not stale wlan0) is up */
        if (!s_srv.ap_started || gal_is_ap_iface(&ns)) {
            fl |= S5_GAL_WIFI_F_WIFI_UP;
            out->ipv4_be = ns.ipv4_be;
        }
    }
    out->flags = fl;

    /* Export AP credentials ONLY when our standalone AP is active or starting (never alongside external STA IPv4!) */
    if (s_srv.ap_started || (s_ap_en && (fl & S5_GAL_WIFI_F_WIFI_UP) == 0u)) {
        gal_ensure_ap_creds();
        uint8_t ch = s_srv.ap_started ? s_srv.ap_channel
                   : ((s_srv.ap_req_channel == 6u) ? 6u : 36u);
        out->channel = ch;
        out->band    = (ch == 6u) ? 2u : 5u;
        for (uint32_t i = 0u; s_srv.ap_ssid[i] && i + 1u < sizeof(out->ssid); ++i)
            out->ssid[i] = s_srv.ap_ssid[i];
        for (uint32_t i = 0u; s_srv.ap_psk[i] && i + 1u < sizeof(out->psk); ++i)
            out->psk[i] = s_srv.ap_psk[i];
    }
    return 0;
}

static const S5GaliosSvc s_galios_svc = {
    .version       = S5_GALIOS_SVC_VER,
    .struct_size   = (uint32_t)sizeof(S5GaliosSvc),
    .remote_start  = gal_svc_remote_start,
    .remote_stop   = gal_svc_remote_stop,
    .get_wifi_info = gal_svc_get_wifi_info,
};

/* ============================================================================
 * S5P3 3-Stage Fast-Boot Plugin Lifecycle
 * ============================================================================ */

static void gal_ble_on_link(void *ctx, uint32_t ev, uint32_t arg) {
    (void)ctx; (void)arg;
    if (ev == S5_BLE_EV_BUS_STOPPED) {
        s_ble_active = 0u;
        s_ble_en     = 0;
        if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
            s_api->ui_invalidate();
    }
}

static const S5BleEpOps k_gal_ble_ops = {
    .on_rx   = 0,
    .on_link = gal_ble_on_link,
};

static int gal_ble_apply(int enable) {
    if (!s_ble_bus || !s_ble_bus->set_active) return S5_NET_ERR_DISABLED;
    if (enable) {
        if (!s_ble_ep_reg) return S5_NET_ERR_DISABLED;
        int rc = s_ble_bus->set_active(S5_BLE_EP_GALLERY, 1);
        if (rc == 0) s_ble_active = 1u;
        return rc;
    } else {
        if (s_ble_active) {
            (void)s_ble_bus->set_active(S5_BLE_EP_GALLERY, 0);
            s_ble_active = 0u;
        }
        return 0;
    }
}

static void gal_deferred_ble_autostart(void *ctx) {
    (void)ctx;
    if (gal_load_u8(&s_tearing_down) || !s_ble_en) return;
    if (gal_ble_apply(1) != 0) s_ble_en = 0;
    gal_ui_invalidate();
}

static int32_t ui_get_ble(void *ctx) { (void)ctx; return s_ble_en; }
static void ui_set_ble(void *ctx, int32_t v) {
    (void)ctx;
    int nv = v ? 1 : 0;
    if (!s_boot_ready) {
        s_ble_en = nv;
        return;
    }
    if (nv) {
        int rc = gal_ble_apply(1);
        if (rc != 0) {
            s_ble_en = 0;
            if (s_api->ui_toast) {
                s_api->ui_toast((rc == S5_NET_ERR_BUSY) ? "gal.toast.ble_busy"
                                : (rc == S5_NET_ERR_NO_DAEMON ? "gal.toast.ble_no_n" : "gal.toast.ble_fail"),
                                1800u);
            }
            if (s_api->ui_invalidate) s_api->ui_invalidate();
            return;
        }
        s_ble_en = 1;
        if (s_api->ui_toast) s_api->ui_toast("gal.toast.ble_on", 1400u);
    } else {
        s_ble_en = 0;
        (void)gal_ble_apply(0);
        if (s_api->ui_toast) s_api->ui_toast("gal.toast.ble_off", 1400u);
    }
    if (s_api->ui_invalidate) s_api->ui_invalidate();
}

static int gal_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0) return -1;
    s_api           = &s_api_store;
    s_ctx_unreg_svc = ctx->unregister_service;
    s_ble_bus       = (const S5BleBusSvc *)ctx->query_service(S5_SVC_BLEBUS, 1u);
    s_sys_pwr       = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 4u);
    s_ble_en        = 0;
    s_ble_ep_reg    = 0u;
    s_ble_active    = 0u;
    s_boot_ready    = 0u;
    s_enable        = 0;
    s_auto_perf     = 1;
    s_ap_en         = 0;
    gal_store_u8(&s_tearing_down, 0u);
    gal_store_u8(&s_running, 0u);
    s_timer         = S5_SCHED_INVALID_HANDLE;
    s_photo_h       = S5_PHOTO_INVALID_HANDLE;

    memset(&s_store, 0, sizeof(s_store));
    memset(&s_srv, 0, sizeof(s_srv));
    s_store.api          = s_api;
    s_srv.listener_id    = -1;
    s_srv.conn_id        = -1;
    s_srv.disc_udp_id    = -1;
    s_srv.budp_id          = -1;
    s_srv.draining_budp_id = -1;
    s_srv.ap_req_channel   = 36u;

    if (ctx->register_service)
        (void)ctx->register_service(S5_SVC_GALIOS, S5_GALIOS_SVC_VER, &s_galios_svc);
    if (s_ble_bus && s_ble_bus->register_ep) {
        if (s_ble_bus->register_ep(S5_BLE_EP_GALLERY, &k_gal_ble_ops, 0) == 0)
            s_ble_ep_reg = 1u;
    }

    S5_API_REG_TR(s_api, k_gal_tr);

    if (s_api->kv_open_self)
        s_kv = s_api->kv_open_self();

    if (s_api->ui_add_l1_tab && s_api->ui_register_item) {
        S5UiHandle page = s_api->ui_add_l1_tab("gal.tab", FOURCC_GALIOS);
        if (page != S5_UI_INVALID_HANDLE) {
            /* Standalone AP (id=3) is strictly session-only (never S5_UI_FLAG_PERSIST) so boot
             * never hijacks MT6630 into ap0 ahead of Core Wi-Fi STA auto-connect! */
            static const S5UiItemSpec k_gal_items[] = {
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 1u, .kind = S5_UI_TOGGLE,
                  .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
                  .label = "gal.item.en", .get_val = ui_get_en, .set_val = ui_set_en },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 2u, .kind = S5_UI_TOGGLE,
                  .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
                  .label = "gal.item.perf", .get_val = ui_get_perf, .set_val = ui_set_perf },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 3u, .kind = S5_UI_TOGGLE,
                  .flags = S5_UI_FLAG_HIGHLIGHT_ON,
                  .label = "gal.item.ap", .get_val = ui_get_ap, .set_val = ui_set_ap },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 9u, .kind = S5_UI_TOGGLE,
                  .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
                  .label = "gal.item.ble", .get_val = ui_get_ble, .set_val = ui_set_ble },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 4u, .kind = S5_UI_INFO,
                  .flags = S5_UI_FLAG_LIVE, .refresh_ms = 1000u,
                  .label = "gal.item.addr", .format_val = ui_fmt_addr },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 8u, .kind = S5_UI_INFO,
                  .flags = S5_UI_FLAG_LIVE, .refresh_ms = 1000u,
                  .label = "gal.item.ap_info", .format_val = ui_fmt_ap_info },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 5u, .kind = S5_UI_INFO,
                  .flags = S5_UI_FLAG_LIVE, .refresh_ms = 1000u,
                  .label = "gal.item.client", .format_val = ui_fmt_client },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 6u, .kind = S5_UI_INFO,
                  .flags = S5_UI_FLAG_LIVE, .refresh_ms = 1000u,
                  .label = "gal.item.stats", .format_val = ui_fmt_stats },
                { .plugin_fourcc = FOURCC_GALIOS, .item_id = 7u, .kind = S5_UI_ACTION,
                  .label = "gal.item.rescan", .on_action = ui_act_rescan },
            };
            for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_gal_items) / sizeof(k_gal_items[0])); ++i)
                (void)s_api->ui_register_item(page, &k_gal_items[i]);
        }
    }
    return 0;
}

static void gal_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (!s_api) return;
    s_boot_ready = 1u;
    /* Strict fast-boot: defer network/heap startup to low-priority job */
    if (s_enable && s_api->sched_post_deferred)
        (void)s_api->sched_post_deferred(200u, S5_SCHED_PRIO_LOW, gal_deferred_autostart, 0);
    if (s_ble_en && s_api->sched_post_deferred)
        (void)s_api->sched_post_deferred(250u, S5_SCHED_PRIO_LOW, gal_deferred_ble_autostart, 0);
}

static void gal_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    gal_store_u8(&s_tearing_down, 1u);
    if (reason == S5_DEINIT_POWER_OFF) {
        /* P0-1: In dram_sleep (POWER_OFF), pure RAM teardown only — 0 SDK/VFS/sched/net/heap calls! */
        gal_store_u8(&s_running, 0u);
        gal_reset_inactive_gens();
        s_timer           = S5_SCHED_INVALID_HANDLE;
        s_photo_h         = S5_PHOTO_INVALID_HANDLE;
        s_srv.strm.fd     = 0u;
        s_srv.strm.fd_open = 0u;
        s_srv.strm.mode   = GAL_STREAM_IDLE;
        s_srv.strm.tx_busy = 0u;
        s_srv.strm.tx_buf[0] = 0;
        s_srv.strm.tx_buf[1] = 0;
        gal_clear_runtime_handles();
        gal_store_free_ex(&s_store, 0);
        return;
    }
    if (s_ble_bus) {
        if (s_ble_active && s_ble_bus->set_active)
            (void)s_ble_bus->set_active(S5_BLE_EP_GALLERY, 0);
        if (s_ble_ep_reg && s_ble_bus->unregister_ep)
            (void)s_ble_bus->unregister_ep(S5_BLE_EP_GALLERY);
    }
    s_ble_active = 0u;
    s_ble_ep_reg = 0u;
    if (s_ctx_unreg_svc)
        (void)s_ctx_unreg_svc(S5_SVC_GALIOS);
    gal_stop_service();
}

#ifndef S5_HOST_TEST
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
#endif
