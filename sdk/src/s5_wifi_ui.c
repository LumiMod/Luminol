/* Luminol Core SDK — Built-in Network Menu, Wi-Fi STA Manager & Throughput Benchmark
 *
 * Design invariants:
 *   - Core .bss footprint: 4 bytes (runtime context allocated lazily on s5_heap).
 *   - Strict zero overhead when Wi-Fi & Benchmark are OFF.
 *   - Persists saved Wi-Fi profiles (up to 8) & auto-connect preference in Core KV
 *     ("__core__" namespace: "wifi.profiles" blob + "wifi.auto" i32).
 *   - Uses Core Virtual Keyboard (s5_ui_show_osk) for in-camera SSID & password entry.
 *   - Built-in TCP benchmark server on port 2224 measures true PC -> Camera (ZC RX)
 *     and Camera -> PC (ZC TX) throughput + RTT right on the camera LCD.
 */
#include "s5_wifi_ui.h"
#include "s5_ssh_core.h"
#include "s5_ui_abi.h"
#include "s5_kv_abi.h"
#include "s5_heap_abi.h"
#include "s5_net_abi.h"
#include "s5_sched_abi.h"
#include "s5_sdk.h"

#define S5_WIFI_FOURCC       0x57494649u /* "WIFI" */
#define S5_UI_FOURCC_SYS_NET 0x53595335u /* "5SYS": built-in Core L1 tab ordering */
#define S5_WIFI_PROF_MAGIC   0x57463153u /* "S1FW" */
#define S5_WIFI_KV_PROFILES  "wifi.profiles"
#define S5_WIFI_KV_AUTO      "wifi.auto"
#define S5_WIFI_KV_PERF      "wifi.perf"
#define S5_WIFI_KV_SDIO_HS   "wifi.sdio_hs" /* Legacy migration key (read-only) */
#define S5_WIFI_KV_BAND      "wifi.band"
#define S5_WIFI_BENCH_MAX_B      (256u * 1024u * 1024u)
#define S5_WIFI_BENCH_PHYS_SZ    (256u * 1024u)
#define S5_WIFI_BENCH_PHYS_SLOTS 2u
#define S5_WIFI_AUTO_DELAY_MS    1500u

#define WIFI_PEND_NONE       0u
#define WIFI_PEND_SCAN       1u
#define WIFI_PEND_CONNECT    2u

typedef struct {
    uint8_t  used;
    uint8_t  sec;
    uint8_t  pad[2];
    uint32_t last_ok_seq;
    char     ssid[32];
    char     psk[64];
} S5WifiProfile;

typedef struct {
    uint32_t      magic;
    uint32_t      seq;
    S5WifiProfile items[S5_WIFI_MAX_SAVED];
} S5WifiProfileStore;

typedef struct {
    S5KvHandle          kv;
    S5WifiProfileStore  store;
    S5NetWifiScanResult scan;
    char                scan_labels[S5_WIFI_SCAN_UI_MAX][36];
    char                saved_labels[S5_WIFI_MAX_SAVED][36];
    S5UiHandle          scan_handles[S5_WIFI_SCAN_UI_MAX];
    S5UiHandle          saved_handles[S5_WIFI_MAX_SAVED];

    uint8_t  inited;
    uint8_t  net_held;
    uint8_t  wifi_en;
    uint8_t  sta_want;
    uint8_t  auto_connect;
    uint8_t  perf_mode;      /* 0=S5_WIFI_PERF_STOCK (default), 1=S5_WIFI_PERF_FAST (High Speed) */
    uint8_t  band_pref;      /* S5_WIFI_BAND_AUTO=0 (default), 5G=1, 2.4G=2 */
    uint8_t  boot_auto_pending;
    uint8_t  auto_scan_connecting;
    uint8_t  pending_op;
    uint8_t  last_sta_state;
    uint8_t  scan_active;
    uint8_t  osk_mode;       /* 0=none, 1=pass_for_target, 2=manual_ssid, 3=manual_pass, 4=edit_saved_pass */
    uint8_t  selected_saved;
    uint8_t  target_sec;
    uint8_t  target_band;    /* 0=auto(prefer 5G), 2=2.4G, 5=5G */
    uint8_t  deferred_release;
    uint8_t  kv_flush_pending;
    uint8_t  sta_wait_transition;
    uint8_t  sta_wait_need_leave;
    uint32_t sta_wait_deadline_ms;

    uint32_t boot_elapsed_ms;
    char     target_ssid[32];
    char     target_psk[64];

    /* Built-in Benchmark TCP server (port 2224) */
    uint8_t  bench_en;
    uint8_t  bench_mode;
    uint8_t  bench_hdr_got;
    uint8_t  bench_tx_done;
    int32_t  bench_lid;
    int32_t  bench_cid;
    uint8_t  bench_hdr_buf[sizeof(S5WifiBenchReq)];
    uint32_t bench_target_bytes;
    uint32_t bench_cur_bytes;
    uint32_t bench_t0_ms;
    uint32_t bench_last_rx_kibs;
    uint32_t bench_last_tx_kibs;
    uint32_t bench_last_bytes;
    uint32_t bench_ping_cnt;
    uint32_t bench_zc_pkts;
    uint8_t  bench_phys_inflight; /* Bitmask: bit 0=slot0, bit 1=slot1 */
    uint8_t  bench_pad[3];
    uint32_t bench_queued_bytes;  /* Bytes submitted via SEND_PHYS (completed + in-flight) */
    uint32_t bench_phys_tok_seq;  /* Monotonic non-zero token generator */
    uint32_t bench_phys_tok[S5_WIFI_BENCH_PHYS_SLOTS];
    uint32_t bench_phys_len[S5_WIFI_BENCH_PHYS_SLOTS];
    void    *bench_phys_buf[S5_WIFI_BENCH_PHYS_SLOTS];
} S5WifiUiCtx;

static S5WifiUiCtx *s_wctx       = 0;
static S5UiHandle   s_l2_wifi_pg  = S5_UI_INVALID_HANDLE;
static S5UiHandle   s_l2_saved_pg = S5_UI_INVALID_HANDLE;
#ifdef S5_HOST_TEST
static S5WifiUiCtx  s_wctx_host_fallback;
static uint8_t      s_wctx_on_heap = 0u;
#endif

static S5WifiUiCtx *wifi_ensure_ctx(void);
static void wifi_sync_scan_ui_items(void);
static void wifi_sync_saved_ui_items(void);

/* ========================= FREESTANDING HELPERS ========================= */

static void w_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = 0u;
}

static void w_zero_secure(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) *p++ = 0u;
}

static void w_strcpy(char *dst, const char *src, uint32_t cap) {
    if (!dst || cap == 0u) return;
    uint32_t i = 0u;
    if (src) {
        while (src[i] && i + 1u < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int w_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { a++; b++; }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static void w_append_str(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos + 1u < cap) buf[(*pos)++] = *s++;
    if (cap > 0u) buf[*pos] = '\0';
}

static void w_append_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos + 1u < cap) { buf[(*pos)++] = '0'; buf[*pos] = '\0'; }
        return;
    }
    while (v > 0u && n < sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0u && *pos + 1u < cap) buf[(*pos)++] = tmp[--n];
    if (cap > 0u) buf[*pos] = '\0';
}

static void w_append_i32(char *buf, uint32_t *pos, uint32_t cap, int32_t v) {
    if (v < 0) {
        w_append_str(buf, pos, cap, "-");
        w_append_u32(buf, pos, cap, (uint32_t)(-v));
    } else {
        w_append_u32(buf, pos, cap, (uint32_t)v);
    }
}

static void w_append_ipv4(char *buf, uint32_t *pos, uint32_t cap, uint32_t ip_be) {
    w_append_u32(buf, pos, cap, ip_be & 0xFFu);         w_append_str(buf, pos, cap, ".");
    w_append_u32(buf, pos, cap, (ip_be >> 8) & 0xFFu);  w_append_str(buf, pos, cap, ".");
    w_append_u32(buf, pos, cap, (ip_be >> 16) & 0xFFu); w_append_str(buf, pos, cap, ".");
    w_append_u32(buf, pos, cap, (ip_be >> 24) & 0xFFu);
}

static uint32_t w_calc_kibs(uint32_t bytes, uint32_t elapsed_ms) {
    if (bytes == 0u) return 0u;
    if (elapsed_ms == 0u) elapsed_ms = 1u;
    if (bytes < 4000000u && elapsed_ms < 4000000u)
        return (bytes * 1000u) / (elapsed_ms * 1024u);
    return ((bytes >> 10) * 1000u) / elapsed_ms;
}

static void w_invalidate_if_open(void) {
    if (s5_ui_is_open()) s5_ui_invalidate();
}

/* ========================= KV PROFILE STORAGE ========================= */

static void wifi_refresh_saved_labels(void) {
    if (!s_wctx) return;
    /* Keep saved_labels[i] 1:1 with store.items[i] so sparse slots stay visible */
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (s_wctx->store.items[i].used && s_wctx->store.items[i].ssid[0]) {
            w_strcpy(s_wctx->saved_labels[i], s_wctx->store.items[i].ssid,
                     sizeof(s_wctx->saved_labels[i]));
        } else {
            s_wctx->saved_labels[i][0] = '\0';
        }
    }
}

static void wifi_kv_load(void) {
    if (!s_wctx) return;
    s_wctx->kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    w_zero(&s_wctx->store, (uint32_t)sizeof(s_wctx->store));
    s_wctx->store.magic = S5_WIFI_PROF_MAGIC;
    s_wctx->auto_connect = 0u;
    s_wctx->perf_mode    = S5_WIFI_PERF_STOCK; /* Default: 100% stock Wi-Fi */
    s_wctx->band_pref    = S5_WIFI_BAND_AUTO; /* Default Auto (prefer 5G, fallback 2.4G) */

    if (s_wctx->kv != S5_KV_INVALID_HANDLE) {
        uint32_t got = 0u;
        if (s5_kv_get_blob(s_wctx->kv, S5_WIFI_KV_PROFILES, &s_wctx->store,
                           (uint32_t)sizeof(s_wctx->store), &got) == S5_KV_OK &&
            got == (uint32_t)sizeof(s_wctx->store) &&
            s_wctx->store.magic == S5_WIFI_PROF_MAGIC) {
            /* Force NUL termination on loaded strings */
            for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
                s_wctx->store.items[i].ssid[31] = '\0';
                s_wctx->store.items[i].psk[63]  = '\0';
                if (!s_wctx->store.items[i].ssid[0]) s_wctx->store.items[i].used = 0u;
            }
        } else {
            w_zero(&s_wctx->store, (uint32_t)sizeof(s_wctx->store));
            s_wctx->store.magic = S5_WIFI_PROF_MAGIC;
        }
        int32_t ac = 0;
        if (s5_kv_get_i32(s_wctx->kv, S5_WIFI_KV_AUTO, &ac) == S5_KV_OK)
            s_wctx->auto_connect = ac ? 1u : 0u;
        int32_t pm = 0;
        if (s5_kv_get_i32(s_wctx->kv, S5_WIFI_KV_PERF, &pm) == S5_KV_OK) {
            s_wctx->perf_mode = (pm == (int32_t)S5_WIFI_PERF_FAST) ? S5_WIFI_PERF_FAST : S5_WIFI_PERF_STOCK;
        } else {
            /* Migrate legacy wifi.sdio_hs=1 to High Speed; otherwise default Stock */
            int32_t shs = 0;
            if (s5_kv_get_i32(s_wctx->kv, S5_WIFI_KV_SDIO_HS, &shs) == S5_KV_OK && shs != 0)
                s_wctx->perf_mode = S5_WIFI_PERF_FAST;
        }
        int32_t bp = 0;
        if (s5_kv_get_i32(s_wctx->kv, S5_WIFI_KV_BAND, &bp) == S5_KV_OK &&
            bp >= (int32_t)S5_WIFI_BAND_AUTO && bp <= (int32_t)S5_WIFI_BAND_2G)
            s_wctx->band_pref = (uint8_t)bp;
    }
    wifi_refresh_saved_labels();
}

#ifndef S5_HOST_TEST
static void wifi_deferred_kv_flush_job(void *ctx) {
    (void)ctx;
    if (s_wctx) s_wctx->kv_flush_pending = 0u;
    (void)s5_ui_cfg_save();
}
#endif

static void wifi_schedule_kv_flush(void) {
#ifdef S5_HOST_TEST
    (void)s5_ui_cfg_save();
#else
    if (!s_wctx) { (void)s5_ui_cfg_save(); return; }
    if (s_wctx->kv_flush_pending) return;
    s_wctx->kv_flush_pending = 1u;
    if (s5_sched_post_deferred(0u, S5_SCHED_PRIO_LOW, wifi_deferred_kv_flush_job, 0) != S5_OK) {
        s_wctx->kv_flush_pending = 0u;
        (void)s5_ui_cfg_save();
    }
#endif
}

static void wifi_kv_save_profiles(int flush_now) {
    if (!s_wctx || s_wctx->kv == S5_KV_INVALID_HANDLE) return;
    s_wctx->store.magic = S5_WIFI_PROF_MAGIC;
    (void)s5_kv_set_blob(s_wctx->kv, S5_WIFI_KV_PROFILES, &s_wctx->store,
                         (uint32_t)sizeof(s_wctx->store));
    s5_ui_mark_cfg_dirty();
    if (flush_now) wifi_schedule_kv_flush();
}

int s5_wifi_ui_find_profile(const char *ssid) {
    if (!s_wctx || !ssid || !ssid[0]) return -1;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (s_wctx->store.items[i].used && w_streq(s_wctx->store.items[i].ssid, ssid))
            return (int)i;
    }
    return -1;
}

uint32_t s5_wifi_ui_saved_count(void) {
    if (!s_wctx) return 0u;
    uint32_t c = 0u;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i)
        if (s_wctx->store.items[i].used && s_wctx->store.items[i].ssid[0]) c++;
    return c;
}

int s5_wifi_ui_save_profile(const char *ssid, const char *psk, uint8_t sec) {
    if (!wifi_ensure_ctx() || !ssid || !ssid[0]) return -1;
    int idx = s5_wifi_ui_find_profile(ssid);
    if (idx < 0) {
        for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
            if (!s_wctx->store.items[i].used) { idx = (int)i; break; }
        }
    }
    if (idx < 0) {
        /* Evict least-recently-used slot */
        uint32_t oldest = 0u;
        for (uint32_t i = 1u; i < S5_WIFI_MAX_SAVED; ++i) {
            if (s_wctx->store.items[i].last_ok_seq < s_wctx->store.items[oldest].last_ok_seq)
                oldest = i;
        }
        idx = (int)oldest;
    }
    S5WifiProfile *pr = &s_wctx->store.items[idx];
    w_zero_secure(pr, (uint32_t)sizeof(*pr));
    pr->used = 1u;
    pr->sec  = sec;
    pr->last_ok_seq = ++s_wctx->store.seq;
    w_strcpy(pr->ssid, ssid, sizeof(pr->ssid));
    w_strcpy(pr->psk, psk ? psk : "", sizeof(pr->psk));
    wifi_refresh_saved_labels();
    wifi_sync_saved_ui_items();
    wifi_kv_save_profiles(1);
    return idx;
}

int s5_wifi_ui_delete_profile(const char *ssid) {
    int idx = s5_wifi_ui_find_profile(ssid);
    if (idx < 0) return -1;
    /* Compact remaining entries so saved_labels indices match store indices */
    for (uint32_t i = (uint32_t)idx; i + 1u < S5_WIFI_MAX_SAVED; ++i)
        s_wctx->store.items[i] = s_wctx->store.items[i + 1u];
    w_zero_secure(&s_wctx->store.items[S5_WIFI_MAX_SAVED - 1u], (uint32_t)sizeof(S5WifiProfile));
    wifi_refresh_saved_labels();
    wifi_sync_saved_ui_items();
    wifi_kv_save_profiles(1);
    return 0;
}

int s5_wifi_ui_set_auto_connect(int enable) {
    if (!wifi_ensure_ctx()) return -1;
    s_wctx->auto_connect = enable ? 1u : 0u;
    if (s_wctx->kv != S5_KV_INVALID_HANDLE)
        (void)s5_kv_set_i32(s_wctx->kv, S5_WIFI_KV_AUTO, (int32_t)s_wctx->auto_connect);
    s5_ui_mark_cfg_dirty();
    return 0;
}

int s5_wifi_ui_get_auto_connect(void) {
    return s_wctx ? (int)s_wctx->auto_connect : 0;
}

int s5_wifi_ui_set_perf_mode(int mode) {
    if (!wifi_ensure_ctx()) return -1;
    uint8_t m = (mode == (int)S5_WIFI_PERF_FAST) ? S5_WIFI_PERF_FAST : S5_WIFI_PERF_STOCK;
    s_wctx->perf_mode = m;
    if (s_wctx->kv != S5_KV_INVALID_HANDLE)
        (void)s5_kv_set_i32(s_wctx->kv, S5_WIFI_KV_PERF, (int32_t)m);
    s5_ui_mark_cfg_dirty();
    wifi_schedule_kv_flush();
    if (s5_net_is_enabled()) {
        S5NetWifiCtrlReq req;
        w_zero(&req, (uint32_t)sizeof(req));
        req.mode  = S5_NET_WIFI_MODE_PERF;
        req.flags = (m == S5_WIFI_PERF_FAST) ? S5_NET_WIFI_F_HIGH_SPEED : 0u;
        (void)s5_net_wifi_ctrl(&req);
    }
    return 0;
}

int s5_wifi_ui_get_perf_mode(void) {
    return s_wctx ? (int)s_wctx->perf_mode : (int)S5_WIFI_PERF_STOCK;
}

int s5_wifi_ui_set_power_save(int enable) {
    return s5_wifi_ui_set_perf_mode(enable ? (int)S5_WIFI_PERF_STOCK : (int)S5_WIFI_PERF_FAST);
}

int s5_wifi_ui_get_power_save(void) {
    return (s5_wifi_ui_get_perf_mode() == (int)S5_WIFI_PERF_STOCK) ? 1 : 0;
}

int s5_wifi_ui_set_sdio_hs(int enable) {
    return s5_wifi_ui_set_perf_mode(enable ? (int)S5_WIFI_PERF_FAST : (int)S5_WIFI_PERF_STOCK);
}

int s5_wifi_ui_get_sdio_hs(void) {
    return (s5_wifi_ui_get_perf_mode() == (int)S5_WIFI_PERF_FAST) ? 1 : 0;
}

static uint8_t wifi_band_pref_to_ch(void) {
    if (!s_wctx) return 0u;
    if (s_wctx->band_pref == S5_WIFI_BAND_5G) return 5u;
    if (s_wctx->band_pref == S5_WIFI_BAND_2G) return 2u;
    return 0u;
}

static void wifi_begin_connect(const char *ssid, const char *psk, uint8_t band, int interactive);

int s5_wifi_ui_set_band_pref(int mode) {
    if (!wifi_ensure_ctx()) return -1;
    uint8_t m = (mode == (int)S5_WIFI_BAND_5G) ? S5_WIFI_BAND_5G :
                (mode == (int)S5_WIFI_BAND_2G) ? S5_WIFI_BAND_2G : S5_WIFI_BAND_AUTO;
    s_wctx->band_pref = m;
    if (s_wctx->kv != S5_KV_INVALID_HANDLE)
        (void)s5_kv_set_i32(s_wctx->kv, S5_WIFI_KV_BAND, (int32_t)m);
    s5_ui_mark_cfg_dirty();
    wifi_schedule_kv_flush();

    /* If actively connected/connecting on a mismatched band under an Only mode, switch immediately */
    uint8_t want_ch = wifi_band_pref_to_ch();
    if (want_ch != 0u && s_wctx->sta_want && s_wctx->target_ssid[0]) {
        S5NetStaInfo si;
        uint8_t cur_band = s_wctx->target_band;
        if (s5_net_get_sta_info(&si) == S5_NET_OK && si.sta_band != 0u)
            cur_band = si.sta_band;
        if (cur_band != want_ch) {
            char ssid_copy[32];
            char psk_copy[64];
            w_strcpy(ssid_copy, s_wctx->target_ssid, sizeof(ssid_copy));
            w_strcpy(psk_copy,  s_wctx->target_psk,  sizeof(psk_copy));
            wifi_begin_connect(ssid_copy, psk_copy, want_ch, 1);
            w_zero_secure(psk_copy, (uint32_t)sizeof(psk_copy));
            return 0;
        }
    }
    w_invalidate_if_open();
    return 0;
}

int s5_wifi_ui_get_band_pref(void) {
    return s_wctx ? (int)s_wctx->band_pref : (int)S5_WIFI_BAND_AUTO;
}

/* ========================= NET BRIDGE & STA ACTIONS ========================= */

static int wifi_ensure_net_held(int interactive) {
    if (!s_wctx) return S5_NET_ERR_INVAL;
    if (s_wctx->net_held) return S5_NET_OK;
    int rc = s5_net_set_enabled(1);
    if (rc != S5_NET_OK) {
        if (interactive) {
            if (rc == S5_NET_ERR_NO_DAEMON)
                s5_ui_toast("CORE.net.need_base", 2200u);
            else
                s5_ui_toast("CORE.net.err_fail", 1600u);
        }
        return rc;
    }
    s_wctx->net_held = 1u;
    return S5_NET_OK;
}

static void bench_free_phys_if_idle(void);

static void wifi_release_net_if_unused(void) {
    if (!s_wctx || !s_wctx->net_held) return;
    if (!s_wctx->wifi_en && !s_wctx->sta_want && !s_wctx->bench_en && !s_wctx->scan_active) {
        s_wctx->net_held = 0u;
        (void)s5_net_set_enabled(0);
        if (!s5_net_is_enabled()) {
            /* CPU3 s5netd is now stopped; no SEND_PHYS_DONE can arrive -> reclaim bench DMA slabs */
            s_wctx->bench_phys_inflight = 0u;
            for (uint32_t i = 0u; i < S5_WIFI_BENCH_PHYS_SLOTS; ++i) {
                s_wctx->bench_phys_tok[i] = 0u;
                s_wctx->bench_phys_len[i] = 0u;
            }
            bench_free_phys_if_idle();
        }
    }
}

static int wifi_dispatch_sta_connect(void) {
    if (!s_wctx || !s_wctx->target_ssid[0]) return S5_NET_ERR_INVAL;
    S5NetWifiCtrlReq req;
    w_zero(&req, (uint32_t)sizeof(req));
    req.mode    = S5_NET_WIFI_MODE_STA;
    req.channel = s_wctx->target_band; /* 0=auto(prefer 5G), 2=2.4G, 5=5G */
    req.flags   = (uint16_t)((s_wctx->perf_mode == S5_WIFI_PERF_FAST)
                             ? (S5_NET_WIFI_F_HIGH_SPEED | S5_NET_WIFI_F_SDIO_HS)
                             : S5_NET_WIFI_F_STA_PS);
    w_strcpy(req.ssid, s_wctx->target_ssid, sizeof(req.ssid));
    w_strcpy(req.psk,  s_wctx->target_psk,  sizeof(req.psk));
    int rc = s5_net_wifi_ctrl(&req);
    w_zero_secure(req.psk, (uint32_t)sizeof(req.psk));
    return rc;
}

static int wifi_dispatch_scan(void) {
    S5NetWifiCtrlReq req;
    w_zero(&req, (uint32_t)sizeof(req));
    req.mode    = S5_NET_WIFI_MODE_SCAN;
    req.channel = wifi_band_pref_to_ch(); /* 0=auto(both), 5=5G Only, 2=2.4G Only */
    return s5_net_wifi_ctrl(&req);
}

static void wifi_begin_connect(const char *ssid, const char *psk, uint8_t band, int interactive) {
    if (!s_wctx || !ssid || !ssid[0]) return;
    if (wifi_ensure_net_held(interactive) != S5_NET_OK) return;

    w_strcpy(s_wctx->target_ssid, ssid, sizeof(s_wctx->target_ssid));
    w_strcpy(s_wctx->target_psk,  psk ? psk : "", sizeof(s_wctx->target_psk));
    s_wctx->target_band          = (band == 5u || band == 2u) ? band : 0u;
    s_wctx->wifi_en              = 1u;
    s_wctx->sta_want             = 1u;
    s_wctx->auto_scan_connecting = 0u;
    s_wctx->last_sta_state       = S5_NET_STA_CONNECTING;
    s_wctx->sta_wait_transition  = 1u;
    s_wctx->sta_wait_need_leave  = 0u;
    s_wctx->sta_wait_deadline_ms = s5_sys_tick_ms() + 2000u;
    {
        S5NetStaInfo cur_si;
        if (s5_net_get_sta_info(&cur_si) == S5_NET_OK &&
            cur_si.sta_state == S5_NET_STA_CONNECTED &&
            cur_si.sta_ssid[0] && w_streq(cur_si.sta_ssid, s_wctx->target_ssid) &&
            (s_wctx->target_band == 0u || cur_si.sta_band == s_wctx->target_band)) {
            s_wctx->sta_wait_need_leave = 1u;
        }
    }

    S5NetStatus st;
    if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
        s_wctx->pending_op = WIFI_PEND_NONE;
        int rc = wifi_dispatch_sta_connect();
        if (rc != S5_NET_OK) {
            s_wctx->sta_want            = 0u;
            s_wctx->wifi_en             = 0u;
            s_wctx->sta_wait_transition = 0u;
            s_wctx->sta_wait_need_leave = 0u;
            s_wctx->last_sta_state      = S5_NET_STA_IDLE;
            w_zero_secure(s_wctx->target_psk, (uint32_t)sizeof(s_wctx->target_psk));
            if (interactive) {
                s5_ui_toast(rc == S5_NET_ERR_BUSY ? "CORE.net.busy" : "CORE.net.err_fail", 1800u);
                wifi_release_net_if_unused();
            } else {
                s_wctx->deferred_release = 1u;
            }
            w_invalidate_if_open();
            return;
        }
    } else {
        s_wctx->pending_op = WIFI_PEND_CONNECT;
    }
    if (interactive) s5_ui_toast("CORE.net.connecting", 1400u);
    s5_ui_invalidate();
}

static void wifi_begin_scan(int for_auto, int interactive) {
    if (!s_wctx) return;
    if (wifi_ensure_net_held(interactive) != S5_NET_OK) return;

    s_wctx->wifi_en              = 1u;
    s_wctx->scan_active          = 1u;
    s_wctx->auto_scan_connecting = for_auto ? 1u : 0u;

    S5NetStatus st;
    if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
        s_wctx->pending_op = WIFI_PEND_NONE;
        int rc = wifi_dispatch_scan();
        if (rc != S5_NET_OK) {
            s_wctx->scan_active = 0u;
            s_wctx->auto_scan_connecting = 0u;
            if (!s_wctx->sta_want) s_wctx->wifi_en = 0u;
            if (interactive) {
                s5_ui_toast(rc == S5_NET_ERR_BUSY ? "CORE.net.busy" : "CORE.net.err_fail", 1800u);
            }
            wifi_release_net_if_unused();
            s5_ui_invalidate();
            return;
        }
    } else {
        s_wctx->pending_op = WIFI_PEND_SCAN;
    }
    if (interactive) s5_ui_toast("CORE.net.scanning", 1400u);
    s5_ui_invalidate();
}

static void wifi_stop_sta(void) {
    if (!s_wctx) return;
    s_wctx->wifi_en              = 0u;
    s_wctx->sta_want             = 0u;
    s_wctx->scan_active          = 0u;
    s_wctx->auto_scan_connecting = 0u;
    s_wctx->pending_op           = WIFI_PEND_NONE;
    s_wctx->last_sta_state       = S5_NET_STA_IDLE;
    s_wctx->sta_wait_transition  = 0u;
    w_zero_secure(s_wctx->target_psk, (uint32_t)sizeof(s_wctx->target_psk));
    if (s_wctx->net_held && s5_net_is_enabled()) {
        S5NetWifiCtrlReq req;
        w_zero(&req, (uint32_t)sizeof(req));
        req.mode = S5_NET_WIFI_MODE_STOP;
        (void)s5_net_wifi_ctrl(&req);
    }
    wifi_release_net_if_unused();
    s5_ui_invalidate();
}

/* Pick best saved profile matching scanned APs (respects band_pref: Auto prefers 5G) */
static int wifi_pick_best_saved_from_scan(uint8_t *out_band) {
    uint8_t forced = wifi_band_pref_to_ch();
    if (out_band) *out_band = forced;
    if (!s_wctx) return -1;
    int best_pidx = -1;
    uint8_t best_band = forced;
    int32_t best_score = -10000;

    uint32_t sc = s_wctx->scan.count;
    if (sc > S5_NET_WIFI_SCAN_MAX) sc = S5_NET_WIFI_SCAN_MAX;
    for (uint32_t i = 0u; i < sc; ++i) {
        if (forced != 0u && s_wctx->scan.entries[i].band != forced)
            continue;
        int pidx = s5_wifi_ui_find_profile(s_wctx->scan.entries[i].ssid);
        if (pidx >= 0) {
            int32_t score = (int32_t)s_wctx->scan.entries[i].rssi +
                            ((s_wctx->scan.entries[i].band == 5u) ? 15 : 0);
            if (score > best_score) {
                best_score = score;
                best_pidx  = pidx;
                best_band  = forced ? forced : s_wctx->scan.entries[i].band;
            }
        }
    }
    if (best_pidx >= 0) {
        if (out_band) *out_band = best_band;
        return best_pidx;
    }

    /* Fallback: most recently connected saved profile (e.g. hidden SSID or band not yet beaconed) */
    uint32_t best_seq = 0u;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (s_wctx->store.items[i].used && s_wctx->store.items[i].ssid[0]) {
            if (best_pidx < 0 || s_wctx->store.items[i].last_ok_seq >= best_seq) {
                best_seq  = s_wctx->store.items[i].last_ok_seq;
                best_pidx = (int)i;
            }
        }
    }
    return best_pidx;
}

static void on_wifi_scan_res(void *ctx, const S5NetWifiScanResult *res) {
    (void)ctx;
    if (!s_wctx || !res) return;
    s_wctx->scan = *res;
    if (s_wctx->scan.count > S5_NET_WIFI_SCAN_MAX)
        s_wctx->scan.count = S5_NET_WIFI_SCAN_MAX;
    for (uint32_t i = 0u; i < s_wctx->scan.count; ++i)
        s_wctx->scan.entries[i].ssid[sizeof(s_wctx->scan.entries[i].ssid) - 1u] = '\0';
    s_wctx->scan_active = 0u;

    uint32_t vis = s_wctx->scan.count;
    if (vis > S5_WIFI_SCAN_UI_MAX) vis = S5_WIFI_SCAN_UI_MAX;
    for (uint32_t i = 0u; i < vis; ++i)
        w_strcpy(s_wctx->scan_labels[i], s_wctx->scan.entries[i].ssid, sizeof(s_wctx->scan_labels[i]));
    for (uint32_t i = vis; i < S5_WIFI_SCAN_UI_MAX; ++i)
        s_wctx->scan_labels[i][0] = '\0';
    wifi_sync_scan_ui_items();

    if (s_wctx->auto_scan_connecting) {
        s_wctx->auto_scan_connecting = 0u;
        uint8_t best_band = 0u;
        int pidx = wifi_pick_best_saved_from_scan(&best_band);
        if (pidx >= 0) {
            S5WifiProfile *pr = &s_wctx->store.items[pidx];
            wifi_begin_connect(pr->ssid, pr->psk, best_band, 0);
        } else {
            if (!s_wctx->sta_want) s_wctx->wifi_en = 0u;
            s_wctx->deferred_release = 1u;
        }
    } else if (!s_wctx->sta_want) {
        /* Scan finished while user is browsing; keep scan results visible */
        s5_ui_toast(s_wctx->scan.count > 0u ? "CORE.net.scan_done" : "CORE.net.scan_empty", 1400u);
    }
    w_invalidate_if_open();
}

/* ========================= BENCHMARK SERVER (PORT 2224) ========================= */

static void bench_free_phys_if_idle(void) {
    if (!s_wctx) return;
    for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
        if ((s_wctx->bench_phys_inflight & (uint8_t)(1u << s)) == 0u && s_wctx->bench_phys_buf[s]) {
            s5_heap_free(s_wctx->bench_phys_buf[s]);
            s_wctx->bench_phys_buf[s] = 0;
        }
    }
}

static void bench_reset_conn(void) {
    if (!s_wctx) return;
    s_wctx->bench_cid          = -1;
    s_wctx->bench_mode         = 0u;
    s_wctx->bench_hdr_got      = 0u;
    s_wctx->bench_tx_done      = 0u;
    s_wctx->bench_target_bytes = 0u;
    s_wctx->bench_cur_bytes    = 0u;
    s_wctx->bench_queued_bytes = 0u;
    s_wctx->bench_t0_ms        = 0u;
    s_wctx->bench_zc_pkts      = 0u;
    bench_free_phys_if_idle();
}

static void bench_send_rx_result(int32_t cid) {
    if (!s_wctx) return;
    uint32_t dt = s5_sys_tick_ms() - s_wctx->bench_t0_ms;
    if (dt == 0u) dt = 1u;
    s_wctx->bench_last_rx_kibs = w_calc_kibs(s_wctx->bench_cur_bytes, dt);
    s_wctx->bench_last_bytes   = s_wctx->bench_cur_bytes;

    S5WifiBenchResp rsp;
    rsp.magic      = S5_WIFI_BENCH_RSP_MAGIC;
    rsp.bytes_done = s_wctx->bench_cur_bytes;
    rsp.elapsed_ms = dt;
    rsp.zc_pkts    = s_wctx->bench_zc_pkts;
    (void)s5_net_tcp_send(cid, &rsp, (uint32_t)sizeof(rsp));
    w_invalidate_if_open();
}

static void bench_finish_tx(int32_t cid) {
    if (!s_wctx) return;
    uint32_t dt = s5_sys_tick_ms() - s_wctx->bench_t0_ms;
    if (dt == 0u) dt = 1u;
    s_wctx->bench_tx_done      = 1u;
    s_wctx->bench_last_tx_kibs = w_calc_kibs(s_wctx->bench_cur_bytes, dt);
    s_wctx->bench_last_bytes   = s_wctx->bench_cur_bytes;
    (void)s5_net_tcp_close(cid);
    bench_reset_conn();
    w_invalidate_if_open();
}

static void bench_pump_tx(int32_t cid) {
    if (!s_wctx || s_wctx->bench_mode != S5_WIFI_BENCH_MODE_TX || s_wctx->bench_tx_done)
        return;
    if (s_wctx->bench_target_bytes == 0u) {
        bench_finish_tx(cid);
        return;
    }

#ifndef S5_HOST_TEST
    /* Fast path: double-buffered Plan B SEND_PHYS (2x 256 KiB Bank-0 Cached via /proc/s5_dma) */
    if (s_wctx->bench_queued_bytes == 0u && s_wctx->bench_cur_bytes == 0u) {
        for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
            if (!s_wctx->bench_phys_buf[s]) {
                uint8_t *buf = (uint8_t *)s5_heap_alloc(S5_WIFI_BENCH_PHYS_SZ, 64u);
                if (buf) {
                    buf[0] = 0x53u;
                    buf[S5_WIFI_BENCH_PHYS_SZ - 1u] = 0x35u;
                    s_wctx->bench_phys_buf[s] = buf;
                }
            }
        }
    }
    if (s_wctx->bench_phys_buf[0]) {
        for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
            if (!s_wctx->bench_phys_buf[s]) continue;
            if ((s_wctx->bench_phys_inflight & (uint8_t)(1u << s)) != 0u) continue;
            if (s_wctx->bench_queued_bytes >= s_wctx->bench_target_bytes) break;
            uint32_t rem = s_wctx->bench_target_bytes - s_wctx->bench_queued_bytes;
            uint32_t chunk = (rem > S5_WIFI_BENCH_PHYS_SZ) ? S5_WIFI_BENCH_PHYS_SZ : rem;
            uint32_t tok = ++s_wctx->bench_phys_tok_seq;
            if (tok == 0u) tok = ++s_wctx->bench_phys_tok_seq;
            S5NetSendPhysDesc pd;
            w_zero(&pd, (uint32_t)sizeof(pd));
            pd.phys_addr = (uint32_t)(uintptr_t)s_wctx->bench_phys_buf[s];
            pd.len       = chunk;
            pd.token     = tok;
            pd.proto     = S5_NET_ZC_PROTO_TCP;
            int prc = s5_net_send_phys(cid, &pd);
            if (prc == S5_NET_OK) {
                s_wctx->bench_phys_tok[s] = tok;
                s_wctx->bench_phys_len[s] = chunk;
                s_wctx->bench_phys_inflight |= (uint8_t)(1u << s);
                s_wctx->bench_queued_bytes += chunk;
            } else if (prc == S5_NET_ERR_FULL) {
                break;
            } else {
                if (s_wctx->bench_phys_inflight == 0u && s_wctx->bench_queued_bytes == 0u) {
                    /* Fallback to Plan A ZC TX if SEND_PHYS rejected */
                    bench_free_phys_if_idle();
                    goto plan_a_tx;
                }
                break;
            }
        }
        return;
    }
plan_a_tx:
#endif

    for (uint32_t burst = 0u; burst < 32u && s_wctx->bench_cur_bytes < s_wctx->bench_target_bytes; ++burst) {
        uint32_t rem = s_wctx->bench_target_bytes - s_wctx->bench_cur_bytes;
        uint32_t chunk = (rem > S5_NET_ZC_SLOT_SIZE) ? S5_NET_ZC_SLOT_SIZE : rem;
        int32_t slot = -1;
        uint8_t *dst = (uint8_t *)s5_net_zc_tx_alloc(&slot);
        if (!dst || slot < 0) break;
        /* Touch first & last word only for deterministic framing without wasting CPU memset time */
        dst[0] = 0x53u;
        dst[chunk - 1u] = 0x35u;
        int rc = s5_net_zc_tx_send_tcp(slot, cid, chunk);
        if (rc < 0) {
            s5_net_zc_tx_free(slot);
            break;
        }
        s_wctx->bench_cur_bytes += chunk;
        s_wctx->bench_zc_pkts++;
    }
    uint32_t dt = s5_sys_tick_ms() - s_wctx->bench_t0_ms;
    if (dt >= 50u && s_wctx->bench_cur_bytes > 0u) {
        s_wctx->bench_last_tx_kibs = w_calc_kibs(s_wctx->bench_cur_bytes, dt);
        s_wctx->bench_last_bytes   = s_wctx->bench_cur_bytes;
    }
    if (s_wctx->bench_cur_bytes >= s_wctx->bench_target_bytes) {
        bench_finish_tx(cid);
    }
}

static void bench_on_accept(void *ctx, int32_t lid, int32_t cid, uint32_t ip, uint16_t port) {
    (void)ctx; (void)lid; (void)ip; (void)port;
    if (!s_wctx) return;
    if (s_wctx->bench_cid >= 0 && s_wctx->bench_cid != cid)
        (void)s5_net_tcp_close(s_wctx->bench_cid);
    bench_reset_conn();
    s_wctx->bench_cid = cid;
}

static void bench_on_event(void *ctx, int32_t cid, uint32_t ev, const uint8_t *data, uint32_t len) {
    (void)ctx;
    if (!s_wctx) return;

    /* Always process Plan B SEND_PHYS_DONE even after EV_CLOSED to safely release DMA buffers */
    if (ev == S5_NET_EV_PHYS_DONE && data && len >= (uint32_t)sizeof(S5NetSendPhysDone)) {
        S5NetSendPhysDone done;
        uint8_t *dd = (uint8_t *)&done;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(done); ++i) dd[i] = data[i];
        int match_s = -1;
        for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
            if ((s_wctx->bench_phys_inflight & (uint8_t)(1u << s)) != 0u &&
                done.token == s_wctx->bench_phys_tok[s]) {
                match_s = (int)s;
                break;
            }
        }
        if (match_s >= 0) {
            uint32_t submitted = s_wctx->bench_phys_len[match_s];
            s_wctx->bench_phys_inflight &= (uint8_t)~(1u << (uint32_t)match_s);
            s_wctx->bench_phys_tok[match_s] = 0u;
            s_wctx->bench_phys_len[match_s] = 0u;
            if (cid == s_wctx->bench_cid && s_wctx->bench_mode == S5_WIFI_BENCH_MODE_TX &&
                !s_wctx->bench_tx_done) {
                if (done.bytes_or_err > 0 && (uint32_t)done.bytes_or_err >= submitted) {
                    s_wctx->bench_cur_bytes += (uint32_t)done.bytes_or_err;
                    s_wctx->bench_zc_pkts++;
                    uint32_t dt = s5_sys_tick_ms() - s_wctx->bench_t0_ms;
                    if (dt >= 50u) {
                        s_wctx->bench_last_tx_kibs = w_calc_kibs(s_wctx->bench_cur_bytes, dt);
                        s_wctx->bench_last_bytes   = s_wctx->bench_cur_bytes;
                    }
                    if (s_wctx->bench_cur_bytes >= s_wctx->bench_target_bytes &&
                        s_wctx->bench_phys_inflight == 0u) {
                        bench_finish_tx(cid);
                    } else {
                        bench_pump_tx(cid);
                    }
                } else {
                    (void)s5_net_tcp_close(cid);
                    bench_reset_conn();
                }
            } else {
                bench_free_phys_if_idle();
            }
        }
        return;
    }

    if (cid != s_wctx->bench_cid) return;

    if (ev == S5_NET_EV_DATA && data && len > 0u) {
        uint32_t off = 0u;
        if (s_wctx->bench_mode == 0u) {
            while (off < len && s_wctx->bench_hdr_got < (uint8_t)sizeof(S5WifiBenchReq))
                s_wctx->bench_hdr_buf[s_wctx->bench_hdr_got++] = data[off++];
            if (s_wctx->bench_hdr_got < (uint8_t)sizeof(S5WifiBenchReq))
                return;
            S5WifiBenchReq req;
            uint8_t *d = (uint8_t *)&req;
            for (uint32_t i = 0u; i < sizeof(req); ++i) d[i] = s_wctx->bench_hdr_buf[i];
            if (req.magic != S5_WIFI_BENCH_REQ_MAGIC ||
                req.mode < S5_WIFI_BENCH_MODE_RX || req.mode > S5_WIFI_BENCH_MODE_PING) {
                (void)s5_net_tcp_close(cid);
                bench_reset_conn();
                return;
            }
            s_wctx->bench_mode         = req.mode;
            s_wctx->bench_target_bytes = (req.total_bytes > S5_WIFI_BENCH_MAX_B)
                                         ? S5_WIFI_BENCH_MAX_B : req.total_bytes;
            s_wctx->bench_cur_bytes    = 0u;
            s_wctx->bench_queued_bytes = 0u;
            s_wctx->bench_t0_ms        = s5_sys_tick_ms();
            s_wctx->bench_zc_pkts      = 0u;
            if (req.mode == S5_WIFI_BENCH_MODE_TX) {
                bench_pump_tx(cid);
                return;
            }
        }
        uint32_t rem = len - off;
        if (rem == 0u) return;

        if (s_wctx->bench_mode == S5_WIFI_BENCH_MODE_RX) {
            s_wctx->bench_cur_bytes += rem;
            s_wctx->bench_zc_pkts++;
            uint32_t dt = s5_sys_tick_ms() - s_wctx->bench_t0_ms;
            if (dt >= 100u) {
                s_wctx->bench_last_rx_kibs = w_calc_kibs(s_wctx->bench_cur_bytes, dt);
                s_wctx->bench_last_bytes   = s_wctx->bench_cur_bytes;
            }
            if (s_wctx->bench_target_bytes > 0u &&
                s_wctx->bench_cur_bytes >= s_wctx->bench_target_bytes) {
                bench_send_rx_result(cid);
                s_wctx->bench_mode = 0u;
                s_wctx->bench_hdr_got = 0u;
            }
        } else if (s_wctx->bench_mode == S5_WIFI_BENCH_MODE_PING) {
            s_wctx->bench_ping_cnt++;
            (void)s5_net_tcp_send(cid, data + off, rem);
        }
    } else if (ev == S5_NET_EV_TICK) {
        if (s_wctx->bench_mode == S5_WIFI_BENCH_MODE_TX)
            bench_pump_tx(cid);
    } else if (ev == S5_NET_EV_CLOSED) {
        if (s_wctx->bench_mode == S5_WIFI_BENCH_MODE_RX && s_wctx->bench_cur_bytes > 0u) {
            uint32_t dt = s5_sys_tick_ms() - s_wctx->bench_t0_ms;
            if (dt == 0u) dt = 1u;
            s_wctx->bench_last_rx_kibs = w_calc_kibs(s_wctx->bench_cur_bytes, dt);
            s_wctx->bench_last_bytes   = s_wctx->bench_cur_bytes;
            w_invalidate_if_open();
        }
        bench_reset_conn();
    }
}

int s5_wifi_ui_set_bench_enabled(int enable) {
    if (enable) {
        if (!wifi_ensure_ctx()) return -1;
        if (s_wctx->bench_en && s_wctx->bench_lid >= 0) return 0;
        int rc = wifi_ensure_net_held(1);
        if (rc != S5_NET_OK) return rc;
        int lid = s5_net_tcp_listen(S5_WIFI_BENCH_PORT, bench_on_accept, bench_on_event, 0);
        if (lid < 0) {
            wifi_release_net_if_unused();
            return lid;
        }
        s_wctx->bench_lid = lid;
        s_wctx->bench_en  = 1u;
        bench_reset_conn();
    } else {
        if (!s_wctx) return 0;
        /* Unlisten BEFORE closing bench_cid so conns[bench_cid].on_event stays intact to
         * receive any trailing SEND_PHYS_DONE and free the 512 KiB DMA slab! */
        if (s_wctx->bench_lid >= 0) (void)s5_net_tcp_unlisten(s_wctx->bench_lid);
        if (s_wctx->bench_cid >= 0) (void)s5_net_tcp_close(s_wctx->bench_cid);
        s_wctx->bench_lid = -1;
        s_wctx->bench_en  = 0u;
        bench_reset_conn();
        wifi_release_net_if_unused();
    }
    w_invalidate_if_open();
    return 0;
}

int s5_wifi_ui_is_bench_enabled(void) {
    return (s_wctx && s_wctx->bench_en && s_wctx->bench_lid >= 0) ? 1 : 0;
}

uint32_t s5_wifi_ui_get_last_rx_kibs(void) {
    return s_wctx ? s_wctx->bench_last_rx_kibs : 0u;
}

uint32_t s5_wifi_ui_get_last_tx_kibs(void) {
    return s_wctx ? s_wctx->bench_last_tx_kibs : 0u;
}

/* ========================= OSK & DIALOG CALLBACKS ========================= */

static void wifi_on_osk_result(void *ctx, int32_t ok, const char *text) {
    (void)ctx;
    if (!s_wctx || !ok || !text) {
        if (s_wctx) s_wctx->osk_mode = 0u;
        return;
    }
    uint8_t mode = s_wctx->osk_mode;
    s_wctx->osk_mode = 0u;

    if (mode == 1u) {
        /* Password entered for scanned AP -> save to KV & connect on selected band */
        (void)s5_wifi_ui_save_profile(s_wctx->target_ssid, text, s_wctx->target_sec);
        wifi_begin_connect(s_wctx->target_ssid, text, s_wctx->target_band, 1);
    } else if (mode == 2u) {
        /* Manual SSID entered -> now ask for password (empty = Open) */
        if (!text[0]) return;
        w_strcpy(s_wctx->target_ssid, text, sizeof(s_wctx->target_ssid));
        s_wctx->target_sec  = S5_NET_WIFI_SEC_WPA2;
        s_wctx->target_band = 0u;
        s_wctx->osk_mode    = 3u;
        S5UiOskSpec osk;
        w_zero(&osk, (uint32_t)sizeof(osk));
        osk.title     = "CORE.net.enter_pass_opt";
        osk.max_len   = 63u;
        osk.min_len   = 0u;
        osk.on_result = wifi_on_osk_result;
        (void)s5_ui_show_osk(&osk);
    } else if (mode == 3u) {
        /* Manual password entered: 0 = Open, 8..63 = WPA2, 1..7 invalid */
        uint32_t plen = 0u;
        while (text[plen]) plen++;
        if (plen > 0u && plen < 8u) {
            s5_ui_toast("CORE.net.pass_len_err", 1800u);
            return;
        }
        uint8_t sec = (plen == 0u) ? S5_NET_WIFI_SEC_OPEN : S5_NET_WIFI_SEC_WPA2;
        (void)s5_wifi_ui_save_profile(s_wctx->target_ssid, text, sec);
        wifi_begin_connect(s_wctx->target_ssid, text, wifi_band_pref_to_ch(), 1);
    } else if (mode == 4u) {
        /* Edit saved profile password */
        uint32_t plen = 0u;
        while (text[plen]) plen++;
        if (plen > 0u && plen < 8u) {
            s5_ui_toast("CORE.net.pass_len_err", 1800u);
            return;
        }
        uint8_t sec = (plen == 0u) ? S5_NET_WIFI_SEC_OPEN : S5_NET_WIFI_SEC_WPA2;
        (void)s5_wifi_ui_save_profile(s_wctx->target_ssid, text, sec);
        s5_ui_toast("CORE.net.pass_saved", 1500u);
        wifi_begin_connect(s_wctx->target_ssid, text, wifi_band_pref_to_ch(), 1);
    }
}

static void wifi_saved_manage_dlg_cb(void *ctx, int32_t btn) {
    (void)ctx;
    if (!s_wctx || s_wctx->selected_saved >= S5_WIFI_MAX_SAVED) return;
    S5WifiProfile *pr = &s_wctx->store.items[s_wctx->selected_saved];
    if (!pr->used || !pr->ssid[0]) return;

    if (btn == 0) {
        /* Forget network */
        char ssid_copy[32];
        w_strcpy(ssid_copy, pr->ssid, sizeof(ssid_copy));
        if (s_wctx->sta_want && w_streq(s_wctx->target_ssid, ssid_copy))
            wifi_stop_sta();
        else if (w_streq(s_wctx->target_ssid, ssid_copy))
            w_zero_secure(s_wctx->target_psk, (uint32_t)sizeof(s_wctx->target_psk));
        (void)s5_wifi_ui_delete_profile(ssid_copy);
        s5_ui_toast("CORE.net.forgotten", 1400u);
        w_invalidate_if_open();
    } else if (btn == 1) {
        /* Edit password */
        w_strcpy(s_wctx->target_ssid, pr->ssid, sizeof(s_wctx->target_ssid));
        s_wctx->target_sec = pr->sec;
        s_wctx->osk_mode   = 4u;
        S5UiOskSpec osk;
        w_zero(&osk, (uint32_t)sizeof(osk));
        osk.title        = "CORE.net.enter_pass_opt";
        osk.initial_text = pr->psk;
        osk.max_len      = 63u;
        osk.min_len      = 0u;
        osk.on_result    = wifi_on_osk_result;
        (void)s5_ui_show_osk(&osk);
    }
}

static void wifi_saved_action_dlg_cb(void *ctx, int32_t btn) {
    (void)ctx;
    if (!s_wctx || s_wctx->selected_saved >= S5_WIFI_MAX_SAVED) return;
    S5WifiProfile *pr = &s_wctx->store.items[s_wctx->selected_saved];
    if (!pr->used || !pr->ssid[0]) return;

    if (btn == 1) {
        /* Connect now (follows Wi-Fi band preference: Auto / 5G Only / 2.4G Only) */
        wifi_begin_connect(pr->ssid, pr->psk, wifi_band_pref_to_ch(), 1);
    } else if (btn == 0) {
        /* Manage: Forget vs Edit Password */
        S5UiDialogSpec dlg;
        w_zero(&dlg, (uint32_t)sizeof(dlg));
        dlg.title       = pr->ssid;
        dlg.message     = "CORE.net.manage_msg";
        dlg.btn_left    = "CORE.net.forget";
        dlg.btn_right   = "CORE.net.edit_pass";
        dlg.default_btn = 1u;
        dlg.on_result   = wifi_saved_manage_dlg_cb;
        (void)s5_ui_show_dialog(&dlg);
    }
}

/* ========================= UI CALLBACKS ========================= */

int s5_wifi_ui_is_enabled(void) {
    return (s_wctx && s_wctx->wifi_en) ? 1 : 0;
}

int s5_wifi_ui_set_enabled(int enable) {
    if (enable) {
        if (!wifi_ensure_ctx()) return S5_NET_ERR_INVAL;
        int rc = wifi_ensure_net_held(1);
        if (rc != S5_NET_OK) return rc;
        s_wctx->wifi_en = 1u;
        if (s5_wifi_ui_saved_count() > 0u)
            wifi_begin_scan(1, 1);
        else
            wifi_begin_scan(0, 1);
        w_invalidate_if_open();
        return S5_NET_OK;
    }
    if (s_wctx) wifi_stop_sta();
    s5_ui_toast("CORE.net.wifi_off", 1400u);
    return S5_NET_OK;
}

static int32_t ui_get_wifi_en(void *ctx) {
    (void)ctx;
    return s5_wifi_ui_is_enabled();
}

static void ui_set_wifi_en(void *ctx, int32_t v) {
    (void)ctx;
    (void)s5_wifi_ui_set_enabled(v ? 1 : 0);
}

static int32_t ui_get_auto_conn(void *ctx) {
    (void)ctx;
    return s5_wifi_ui_get_auto_connect();
}

static void ui_set_auto_conn(void *ctx, int32_t v) {
    (void)ctx;
    (void)s5_wifi_ui_set_auto_connect(v ? 1 : 0);
}

static const char *const k_wifi_perf_labels[2] = {
    "CORE.net.perf_stock",
    "CORE.net.perf_fast",
};

static int32_t ui_get_perf_mode(void *ctx) {
    (void)ctx;
    return s5_wifi_ui_get_perf_mode();
}

static void ui_set_perf_mode(void *ctx, int32_t v) {
    (void)ctx;
    (void)s5_wifi_ui_set_perf_mode((int)v);
}

static const char *const k_wifi_band_labels[3] = {
    "CORE.net.band_auto",
    "CORE.net.band_5g",
    "CORE.net.band_2g",
};

static int32_t ui_get_band_pref(void *ctx) {
    (void)ctx;
    return s5_wifi_ui_get_band_pref();
}

static void ui_set_band_pref(void *ctx, int32_t v) {
    (void)ctx;
    (void)s5_wifi_ui_set_band_pref((int)v);
}

static void ui_fmt_wifi_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    uint8_t lang = s5_ui_get_lang();

    S5NetStatus st;
    int st_rc = s5_net_get_status(&st);
    if (st_rc == S5_NET_ERR_NO_DAEMON) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.need_base", lang));
        return;
    }
    if (!s_wctx || (!s_wctx->wifi_en && !s_wctx->sta_want && !s_wctx->scan_active)) {
        if (st.wifi_up && st.ipv4_be != 0u) {
            w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_ext", lang));
            if (st.if_name[0]) {
                w_append_str(buf, &pos, cap, " (");
                w_append_str(buf, &pos, cap, st.if_name);
                w_append_str(buf, &pos, cap, ")");
            }
        } else {
            w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_off", lang));
        }
        return;
    }
    if (!st.linux_ready) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_wait_cpu3", lang));
        return;
    }
    S5NetStaInfo si;
    (void)s5_net_get_sta_info(&si);
    if (s_wctx->scan_active || si.sta_state == S5_NET_STA_SCANNING) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.scanning", lang));
    } else if (si.sta_state == S5_NET_STA_CONNECTED) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_conn", lang));
        const char *name = si.sta_ssid[0] ? si.sta_ssid : s_wctx->target_ssid;
        if (name[0]) { w_append_str(buf, &pos, cap, " "); w_append_str(buf, &pos, cap, name); }
    } else if (si.sta_state == S5_NET_STA_DHCP) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_dhcp", lang));
    } else if (si.sta_state == S5_NET_STA_CONNECTING || s_wctx->pending_op == WIFI_PEND_CONNECT) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.connecting", lang));
    } else if (si.sta_state == S5_NET_STA_FAILED) {
        if (si.sta_err == -1)
            w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.err_auth", lang));
        else if (si.sta_err == -3)
            w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.err_dhcp", lang));
        else
            w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.err_fail", lang));
    } else {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_idle", lang));
    }
}

static void ui_fmt_wifi_ip(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    S5NetStatus st;
    if (s5_net_get_status(&st) != S5_NET_OK || !st.wifi_up || st.ipv4_be == 0u) {
        w_append_str(buf, &pos, cap, "--");
        return;
    }
    w_append_ipv4(buf, &pos, cap, st.ipv4_be);
    S5NetStaInfo si;
    if (s5_net_get_sta_info(&si) == S5_NET_OK && si.sta_state == S5_NET_STA_CONNECTED) {
        if (si.sta_band == 5u || si.sta_band == 2u || si.sta_link_mbps > 0u || si.sta_rssi < 0) {
            int sep = 0;
            w_append_str(buf, &pos, cap, " (");
            if (si.sta_band == 5u) { w_append_str(buf, &pos, cap, "5G"); sep = 1; }
            else if (si.sta_band == 2u) { w_append_str(buf, &pos, cap, "2.4G"); sep = 1; }
            if (si.sta_link_mbps > 0u) {
                if (sep) w_append_str(buf, &pos, cap, " ");
                w_append_u32(buf, &pos, cap, (uint32_t)si.sta_link_mbps);
                w_append_str(buf, &pos, cap, "M");
                sep = 1;
            }
            if (si.sta_rssi < 0) {
                if (sep) w_append_str(buf, &pos, cap, " ");
                w_append_i32(buf, &pos, cap, (int32_t)si.sta_rssi);
                w_append_str(buf, &pos, cap, "dBm");
            }
            w_append_str(buf, &pos, cap, ")");
        }
    }
}

static void ui_action_scan(void *ctx) {
    (void)ctx;
    if (!wifi_ensure_ctx()) return;
    wifi_begin_scan(0, 1);
}

static void ui_action_add_manual(void *ctx) {
    (void)ctx;
    if (!wifi_ensure_ctx()) return;
    s_wctx->osk_mode = 2u;
    S5UiOskSpec osk;
    w_zero(&osk, (uint32_t)sizeof(osk));
    osk.title     = "CORE.net.enter_ssid";
    osk.max_len   = 31u;
    osk.min_len   = 1u;
    osk.on_result = wifi_on_osk_result;
    (void)s5_ui_show_osk(&osk);
}

static int ui_scan_slot_visible(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    if (!s_wctx || idx >= s_wctx->scan.count || idx >= S5_WIFI_SCAN_UI_MAX ||
        s_wctx->scan_labels[idx][0] == '\0')
        return 0;
    uint8_t forced = wifi_band_pref_to_ch();
    if (forced != 0u && s_wctx->scan.entries[idx].band != forced)
        return 0;
    return 1;
}

static void ui_scan_slot_fmt_val(void *ctx, char *buf, uint32_t cap) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    uint32_t pos = 0u;
    if (!s_wctx || idx >= s_wctx->scan.count) { buf[0] = '\0'; return; }
    const S5NetWifiScanEntry *e = &s_wctx->scan.entries[idx];
    if (s5_wifi_ui_find_profile(e->ssid) >= 0)
        w_append_str(buf, &pos, cap, "* ");
    w_append_str(buf, &pos, cap, (e->band == 5u) ? "5G " : "2.4G ");
    w_append_i32(buf, &pos, cap, (int32_t)e->rssi);
    w_append_str(buf, &pos, cap, "dBm");
    if (e->sec == S5_NET_WIFI_SEC_OPEN)
        w_append_str(buf, &pos, cap, " Open");
}

static void ui_scan_slot_action(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    if (!s_wctx || idx >= s_wctx->scan.count) return;
    const S5NetWifiScanEntry *e = &s_wctx->scan.entries[idx];
    if (!e->ssid[0]) return;

    int saved_idx = s5_wifi_ui_find_profile(e->ssid);
    if (saved_idx >= 0) {
        wifi_begin_connect(s_wctx->store.items[saved_idx].ssid,
                           s_wctx->store.items[saved_idx].psk, e->band, 1);
        return;
    }
    if (e->sec == S5_NET_WIFI_SEC_OPEN) {
        (void)s5_wifi_ui_save_profile(e->ssid, "", S5_NET_WIFI_SEC_OPEN);
        wifi_begin_connect(e->ssid, "", e->band, 1);
        return;
    }
    w_strcpy(s_wctx->target_ssid, e->ssid, sizeof(s_wctx->target_ssid));
    s_wctx->target_sec  = e->sec;
    s_wctx->target_band = e->band;
    s_wctx->osk_mode    = 1u;
    S5UiOskSpec osk;
    w_zero(&osk, (uint32_t)sizeof(osk));
    osk.title     = "CORE.net.enter_pass";
    osk.max_len   = 63u;
    osk.min_len   = 8u;
    osk.on_result = wifi_on_osk_result;
    (void)s5_ui_show_osk(&osk);
}

static int ui_no_saved_visible(void *ctx) {
    (void)ctx;
    return (s5_wifi_ui_saved_count() == 0u) ? 1 : 0;
}

static int ui_saved_slot_visible(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    return (s_wctx && idx < S5_WIFI_MAX_SAVED &&
            s_wctx->store.items[idx].used &&
            s_wctx->saved_labels[idx][0] != '\0') ? 1 : 0;
}

static void ui_saved_slot_fmt_val(void *ctx, char *buf, uint32_t cap) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    uint32_t pos = 0u;
    uint8_t lang = s5_ui_get_lang();
    if (!s_wctx || idx >= S5_WIFI_MAX_SAVED || !s_wctx->store.items[idx].used) {
        buf[0] = '\0';
        return;
    }
    const S5WifiProfile *pr = &s_wctx->store.items[idx];
    S5NetStaInfo si;
    if (s5_net_get_sta_info(&si) == S5_NET_OK &&
        si.sta_state == S5_NET_STA_CONNECTED &&
        w_streq(si.sta_ssid, pr->ssid)) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_conn", lang));
        return;
    }
    w_append_str(buf, &pos, cap, pr->psk[0] ? "WPA2" : s5_ui_tr_lang("CORE.net.sec_open", lang));
}

static void ui_saved_slot_action(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    if (!s_wctx || idx >= S5_WIFI_MAX_SAVED || !s_wctx->store.items[idx].used) return;
    s_wctx->selected_saved = (uint8_t)idx;
    S5UiDialogSpec dlg;
    w_zero(&dlg, (uint32_t)sizeof(dlg));
    dlg.title       = s_wctx->store.items[idx].ssid;
    dlg.message     = "CORE.net.saved_act_msg";
    dlg.btn_left    = "CORE.net.manage";
    dlg.btn_right   = "CORE.net.connect_now";
    dlg.default_btn = 1u;
    dlg.on_result   = wifi_saved_action_dlg_cb;
    (void)s5_ui_show_dialog(&dlg);
}

/* ========================= LIFECYCLE & POLL TICK ========================= */

static S5WifiUiCtx *wifi_ensure_ctx(void) {
    if (s_wctx) return s_wctx;
    S5WifiUiCtx *p = (S5WifiUiCtx *)s5_heap_alloc((uint32_t)sizeof(S5WifiUiCtx), 64u);
#ifdef S5_HOST_TEST
    if (p) {
        s_wctx = p;
        s_wctx_on_heap = 1u;
    } else {
        s_wctx = &s_wctx_host_fallback;
        s_wctx_on_heap = 0u;
    }
#else
    if (!p) return 0;
    s_wctx = p;
#endif
    w_zero(s_wctx, (uint32_t)sizeof(*s_wctx));
    s_wctx->kv        = S5_KV_INVALID_HANDLE;
    s_wctx->bench_lid = -1;
    s_wctx->bench_cid = -1;
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) s_wctx->scan_handles[i]  = S5_UI_INVALID_HANDLE;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i)   s_wctx->saved_handles[i] = S5_UI_INVALID_HANDLE;
    s_wctx->inited    = 1u;
    wifi_kv_load();
    s5_net_set_wifi_scan_cb(on_wifi_scan_res, 0);
    return s_wctx;
}

static void wifi_sync_scan_ui_items(void) {
    if (!s_wctx || s_l2_wifi_pg < 0) return;
    uint32_t vis = s_wctx->scan.count;
    if (vis > S5_WIFI_SCAN_UI_MAX) vis = S5_WIFI_SCAN_UI_MAX;
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) {
        if (i < vis && s_wctx->scan_labels[i][0]) {
            if (s_wctx->scan_handles[i] < 0) {
                S5UiItemSpec it;
                w_zero(&it, (uint32_t)sizeof(it));
                it.plugin_fourcc = S5_WIFI_FOURCC;
                it.item_id       = (uint16_t)(0x100u + i);
                it.kind          = S5_UI_ACTION;
                it.label         = s_wctx->scan_labels[i];
                it.ctx           = (void *)(uintptr_t)i;
                it.is_visible    = ui_scan_slot_visible;
                it.format_val    = ui_scan_slot_fmt_val;
                it.on_action     = ui_scan_slot_action;
                s_wctx->scan_handles[i] = s5_ui_register_item(s_l2_wifi_pg, &it);
            }
        } else if (s_wctx->scan_handles[i] >= 0) {
            (void)s5_ui_unregister_item(s_wctx->scan_handles[i]);
            s_wctx->scan_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
}

static void wifi_sync_saved_ui_items(void) {
    if (!s_wctx || s_l2_saved_pg < 0) return;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (s_wctx->store.items[i].used && s_wctx->saved_labels[i][0]) {
            if (s_wctx->saved_handles[i] < 0) {
                S5UiItemSpec it;
                w_zero(&it, (uint32_t)sizeof(it));
                it.plugin_fourcc = S5_WIFI_FOURCC;
                it.item_id       = (uint16_t)(0x210u + i);
                it.kind          = S5_UI_ACTION;
                it.flags         = S5_UI_FLAG_LIVE;
                it.refresh_ms    = 500u;
                it.label         = s_wctx->saved_labels[i];
                it.ctx           = (void *)(uintptr_t)i;
                it.is_visible    = ui_saved_slot_visible;
                it.format_val    = ui_saved_slot_fmt_val;
                it.on_action     = ui_saved_slot_action;
                s_wctx->saved_handles[i] = s5_ui_register_item(s_l2_saved_pg, &it);
            }
        } else if (s_wctx->saved_handles[i] >= 0) {
            (void)s5_ui_unregister_item(s_wctx->saved_handles[i]);
            s_wctx->saved_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
}

void s5_wifi_ui_init(void) {
    /* Zero-heap-when-unused: only allocate S5WifiUiCtx on boot if saved Wi-Fi KV entries exist */
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    int has_kv = 0;
    if (kv != S5_KV_INVALID_HANDLE) {
        if (s5_kv_exists(kv, S5_WIFI_KV_PROFILES, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_AUTO, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_PERF, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_SDIO_HS, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_BAND, 0, 0) == S5_KV_OK)
            has_kv = 1;
    }
    if (!has_kv) return;
    if (!wifi_ensure_ctx()) return;
    if (s_wctx->auto_connect && s5_wifi_ui_saved_count() > 0u)
        s_wctx->boot_auto_pending = 1u;
}

void s5_wifi_ui_register_ui(void) {
    s_l2_wifi_pg  = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg = S5_UI_INVALID_HANDLE;
    s5_wifi_ui_init();

    S5UiHandle l1_net = s5_ui_add_l1_tab("CORE.net.tab", S5_UI_FOURCC_SYS_NET);
    if (l1_net < 0) return;

    /* L2 Tab 1: Wi-Fi Connection & Scan (only 6 static items; scanned AP rows added dynamically!) */
    S5UiHandle l2_wifi = s5_ui_add_l2_tab(l1_net, "CORE.net.wifi_tab");
    s_l2_wifi_pg = l2_wifi;
    if (l2_wifi >= 0) {
        S5UiItemSpec it;
        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 1u; it.kind = S5_UI_TOGGLE; it.flags = S5_UI_FLAG_HIGHLIGHT_ON;
        it.label = "CORE.net.wifi_en"; it.get_val = ui_get_wifi_en; it.set_val = ui_set_wifi_en;
        (void)s5_ui_register_item(l2_wifi, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 2u; it.kind = S5_UI_TOGGLE; it.flags = S5_UI_FLAG_HIGHLIGHT_ON;
        it.label = "CORE.net.auto_conn"; it.get_val = ui_get_auto_conn; it.set_val = ui_set_auto_conn;
        (void)s5_ui_register_item(l2_wifi, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 7u; it.kind = S5_UI_ENUM; it.flags = S5_UI_FLAG_HIGHLIGHT_ON;
        it.label = "CORE.net.perf_mode";
        it.enum_labels = k_wifi_perf_labels;
        it.enum_count  = 2u;
        it.get_val = ui_get_perf_mode;
        it.set_val = ui_set_perf_mode;
        (void)s5_ui_register_item(l2_wifi, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 8u; it.kind = S5_UI_ENUM; it.flags = S5_UI_FLAG_HIGHLIGHT_ON;
        it.label = "CORE.net.band_mode";
        it.enum_labels = k_wifi_band_labels;
        it.enum_count  = 3u;
        it.get_val = ui_get_band_pref;
        it.set_val = ui_set_band_pref;
        (void)s5_ui_register_item(l2_wifi, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 3u; it.kind = S5_UI_INFO; it.flags = S5_UI_FLAG_LIVE;
        it.label = "CORE.net.status"; it.refresh_ms = 500u; it.format_val = ui_fmt_wifi_status;
        (void)s5_ui_register_item(l2_wifi, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 4u; it.kind = S5_UI_INFO; it.flags = S5_UI_FLAG_LIVE;
        it.label = "CORE.net.ip"; it.refresh_ms = 500u; it.format_val = ui_fmt_wifi_ip;
        (void)s5_ui_register_item(l2_wifi, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 5u; it.kind = S5_UI_ACTION;
        it.label = "CORE.net.scan"; it.on_action = ui_action_scan;
        (void)s5_ui_register_item(l2_wifi, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 6u; it.kind = S5_UI_ACTION;
        it.label = "CORE.net.add_manual"; it.on_action = ui_action_add_manual;
        (void)s5_ui_register_item(l2_wifi, &it);
    }

    /* L2 Tab 2: Saved Networks (persisted in KV; saved rows added dynamically!) */
    S5UiHandle l2_saved = s5_ui_add_l2_tab(l1_net, "CORE.net.saved_tab");
    s_l2_saved_pg = l2_saved;
    if (l2_saved >= 0) {
        S5UiItemSpec it;
        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 0x200u; it.kind = S5_UI_INFO;
        it.label = "CORE.net.no_saved"; it.is_visible = ui_no_saved_visible;
        (void)s5_ui_register_item(l2_saved, &it);
        if (s_wctx) wifi_sync_saved_ui_items();
    }

    /* Note: Built-in Throughput Benchmark server (:2224) is retained in the backend
     * and controlled via SSH (`bench on|off|status` / `wifi_bench.py --ssh-auto`),
     * intentionally hidden from the user-facing camera menu. */

    /* L2 Tab 3: Wireless Debug SSH (S5Wire v2.0, default OFF -> strict 0 overhead) */
    s5_ssh_core_register_ui(l1_net);
}

void s5_wifi_ui_on_poll_tick(uint32_t elapsed_ms) {
    s5_ssh_core_on_poll_tick(elapsed_ms);
    if (!s_wctx || !s_wctx->inited) return;

    if (s_wctx->deferred_release) {
        s_wctx->deferred_release = 0u;
        wifi_release_net_if_unused();
    }

    /* 1. Deferred boot auto-connect (zero impact on boot critical path) */
    if (s_wctx->boot_auto_pending) {
        s_wctx->boot_elapsed_ms += elapsed_ms;
        if (s_wctx->boot_elapsed_ms >= S5_WIFI_AUTO_DELAY_MS) {
            s_wctx->boot_auto_pending = 0u;
            if (s_wctx->auto_connect && !s_wctx->sta_want && s5_wifi_ui_saved_count() > 0u)
                wifi_begin_scan(1, 0);
        }
    }

    if (!s_wctx->net_held) return;

    /* 1b. Re-sync local state if s5_net auto-tripped no_daemon fuse on non-NET base FW */
    if (!s5_net_is_enabled()) {
        s_wctx->net_held             = 0u;
        s_wctx->wifi_en              = 0u;
        s_wctx->sta_want             = 0u;
        s_wctx->scan_active          = 0u;
        s_wctx->auto_scan_connecting = 0u;
        s_wctx->pending_op           = WIFI_PEND_NONE;
        s_wctx->deferred_release     = 0u;
        s_wctx->bench_en             = 0u;
        s_wctx->bench_lid            = -1;
        s_wctx->bench_phys_inflight  = 0u;
        s_wctx->sta_wait_transition  = 0u;
        s_wctx->sta_wait_need_leave  = 0u;
        w_zero_secure(s_wctx->target_psk, (uint32_t)sizeof(s_wctx->target_psk));
        bench_reset_conn();
        w_invalidate_if_open();
        return;
    }

    /* 2. Dispatch queued STA/Scan request once CPU3 s5netd is ready */
    if (s_wctx->pending_op != WIFI_PEND_NONE) {
        S5NetStatus st;
        if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
            uint8_t op = s_wctx->pending_op;
            s_wctx->pending_op = WIFI_PEND_NONE;
            if (op == WIFI_PEND_SCAN) {
                int rc = wifi_dispatch_scan();
                if (rc != S5_NET_OK) {
                    s_wctx->scan_active = 0u;
                    s_wctx->auto_scan_connecting = 0u;
                    if (!s_wctx->sta_want) s_wctx->wifi_en = 0u;
                    wifi_release_net_if_unused();
                    w_invalidate_if_open();
                }
            } else if (op == WIFI_PEND_CONNECT) {
                int rc = wifi_dispatch_sta_connect();
                if (rc != S5_NET_OK) {
                    s_wctx->sta_want            = 0u;
                    s_wctx->wifi_en             = 0u;
                    s_wctx->sta_wait_transition = 0u;
                    s_wctx->sta_wait_need_leave = 0u;
                    s_wctx->last_sta_state      = S5_NET_STA_IDLE;
                    w_zero_secure(s_wctx->target_psk, (uint32_t)sizeof(s_wctx->target_psk));
                    wifi_release_net_if_unused();
                    s5_ui_toast(rc == S5_NET_ERR_BUSY ? "CORE.net.busy" : "CORE.net.err_fail", 1800u);
                    w_invalidate_if_open();
                } else {
                    s_wctx->sta_wait_deadline_ms = s5_sys_tick_ms() + 2000u;
                }
            }
        }
    }

    /* 3. Observe STA state transitions for toasts & profile recency update */
    if (s_wctx->sta_want) {
        S5NetStaInfo si;
        if (s5_net_get_sta_info(&si) == S5_NET_OK) {
            if (s_wctx->sta_wait_transition) {
                /* Wait until CPU3 acknowledges the new connect command (enters CONNECTING/DHCP)
                 * or reports CONNECTED on a newly targeted SSID & band (not stale prior CONNECTED).
                 * Bounded by a 2s deadline so fast <50ms immediate failures still emit their toast. */
                int same_target = (si.sta_ssid[0] && w_streq(si.sta_ssid, s_wctx->target_ssid) &&
                                   (s_wctx->target_band == 0u || si.sta_band == s_wctx->target_band));
                int timed_out   = ((int32_t)(s5_sys_tick_ms() - s_wctx->sta_wait_deadline_ms) >= 0) ? 1 : 0;
                if (si.sta_state == S5_NET_STA_CONNECTING || si.sta_state == S5_NET_STA_DHCP ||
                    (!s_wctx->sta_wait_need_leave && si.sta_state == S5_NET_STA_CONNECTED && same_target) ||
                    (timed_out && si.sta_state == S5_NET_STA_FAILED)) {
                    s_wctx->sta_wait_transition = 0u;
                    s_wctx->sta_wait_need_leave = 0u;
                } else {
                    return;
                }
            }
            if (si.sta_state != s_wctx->last_sta_state) {
                uint8_t prev = s_wctx->last_sta_state;
                s_wctx->last_sta_state = si.sta_state;
                if (si.sta_state == S5_NET_STA_CONNECTED && prev != S5_NET_STA_CONNECTED) {
                    int pidx = s5_wifi_ui_find_profile(si.sta_ssid[0] ? si.sta_ssid : s_wctx->target_ssid);
                    if (pidx >= 0) {
                        s_wctx->store.items[pidx].last_ok_seq = ++s_wctx->store.seq;
                        wifi_kv_save_profiles(0);
                    }
                    s5_ui_toast("CORE.net.connected", 1800u);
                    w_invalidate_if_open();
                } else if (si.sta_state == S5_NET_STA_FAILED && prev != S5_NET_STA_FAILED) {
                    if (si.sta_err == -1)
                        s5_ui_toast("CORE.net.err_auth", 2000u);
                    else if (si.sta_err == -3)
                        s5_ui_toast("CORE.net.err_dhcp", 2000u);
                    else
                        s5_ui_toast("CORE.net.err_fail", 2000u);
                    w_invalidate_if_open();
                }
            }
        }
    }
}

void s5_wifi_ui_shutdown(void) {
    s5_ssh_core_shutdown();
    s5_net_set_wifi_scan_cb(0, 0);
    s_l2_wifi_pg  = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg = S5_UI_INVALID_HANDLE;
    if (!s_wctx) return;
    /* Detach dynamic UI items pointing into s_wctx->scan_labels / saved_labels BEFORE freeing */
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) {
        if (s_wctx->scan_handles[i] >= 0) {
            (void)s5_ui_unregister_item(s_wctx->scan_handles[i]);
            s_wctx->scan_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (s_wctx->saved_handles[i] >= 0) {
            (void)s5_ui_unregister_item(s_wctx->saved_handles[i]);
            s_wctx->saved_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
    if (s_wctx->bench_en) (void)s5_wifi_ui_set_bench_enabled(0);
    if (s_wctx->wifi_en || s_wctx->sta_want || s_wctx->net_held) wifi_stop_sta();
    /* Only force-free in-flight SEND_PHYS buffers once CPU3 s5netd is stopped (!s5_net_is_enabled);
     * if another plugin still holds s5_net active, leave them pinned until s5_heap_shutdown(). */
    if (!s5_net_is_enabled())
        s_wctx->bench_phys_inflight = 0u;
    bench_free_phys_if_idle();
    S5WifiUiCtx *p = s_wctx;
    s_wctx = 0;
    /* Wipe saved plaintext Wi-Fi credentials from DRAM before returning slab to heap */
    w_zero_secure(p, (uint32_t)sizeof(*p));
#ifdef S5_HOST_TEST
    if (s_wctx_on_heap) {
        s_wctx_on_heap = 0u;
        s5_heap_free(p);
    }
#else
    s5_heap_free(p);
#endif
}

void s5_wifi_ui_shutdown_poweroff(void) {
    /* Pure-RAM dram_sleep path: zero FS, zero mutex, zero heap_free */
    s5_ssh_core_shutdown_poweroff();
    s5_net_set_wifi_scan_cb(0, 0);
    s_l2_wifi_pg  = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg = S5_UI_INVALID_HANDLE;
    if (s_wctx) {
        volatile uint8_t *zp = (volatile uint8_t *)s_wctx->target_psk;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(s_wctx->target_psk); ++i) zp[i] = 0u;
        volatile uint8_t *zs = (volatile uint8_t *)&s_wctx->store;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(s_wctx->store); ++i) zs[i] = 0u;
    }
    s_wctx = 0;
#ifdef S5_HOST_TEST
    s_wctx_on_heap = 0u;
#endif
}
