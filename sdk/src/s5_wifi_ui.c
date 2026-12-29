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
#include "s5_auth.h"
#include "s5_ssh_core.h"
#include "s5_ui_abi.h"
#include "s5_kv_abi.h"
#include "s5_heap_abi.h"
#include "s5_net_abi.h"
#include "s5_sched_abi.h"
#include "s5_sync.h"
#include "s5_sdk.h"

#define S5_WIFI_FOURCC       0x57494649u /* "WIFI" */
#define S5_UI_FOURCC_SYS_NET 0x53595335u /* "5SYS": built-in Core L1 tab ordering */
#define S5_WIFI_PROF_MAGIC   0x57463153u /* "S1FW" */
#define S5_WIFI_KV_PROFILES  "wifi.profiles"
#define S5_WIFI_KV_AUTO      "wifi.auto"
#define S5_WIFI_KV_PERF      "wifi.perf"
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

static S5WifiUiCtx      *s_wctx              = 0;
static S5UiHandle        s_l2_wifi_pg        = S5_UI_INVALID_HANDLE;
static S5UiHandle        s_l2_saved_pg       = S5_UI_INVALID_HANDLE;
static S5TaskMutex       s_wifi_lock         = S5_TASK_MUTEX_INIT;
static volatile uint32_t s_wctx_users        = 0u;
static volatile uint32_t s_wifi_poll_busy    = 0u;
static volatile uint32_t s_wifi_shutting_down = 0u;
#ifdef S5_HOST_TEST
static S5WifiUiCtx  s_wctx_host_fallback;
static uint8_t      s_wctx_on_heap = 0u;
#endif

static inline void wifi_dmb(void) {
#ifdef S5_HOST_TEST
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#else
    __asm__ volatile("dmb ish" ::: "memory");
#endif
}

static S5WifiUiCtx *wctx_acquire(void) {
    __atomic_add_fetch(&s_wctx_users, 1u, __ATOMIC_ACQ_REL);
    wifi_dmb();
    S5WifiUiCtx *w = __atomic_load_n(&s_wctx, __ATOMIC_ACQUIRE);
    if (!w || !w->inited || __atomic_load_n(&s_wifi_shutting_down, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_sub_fetch(&s_wctx_users, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    return w;
}

static void wctx_release(void) {
    __atomic_sub_fetch(&s_wctx_users, 1u, __ATOMIC_RELEASE);
}

static S5WifiUiCtx *wifi_ensure_ctx(void);
static void wifi_sync_scan_ui_items_ctx(S5WifiUiCtx *w);
static void wifi_sync_saved_ui_items_ctx(S5WifiUiCtx *w);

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

static void wifi_refresh_saved_labels_ctx(S5WifiUiCtx *w) {
    if (!w) return;
    /* Keep saved_labels[i] 1:1 with store.items[i] so sparse slots stay visible */
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (w->store.items[i].used && w->store.items[i].ssid[0]) {
            w_strcpy(w->saved_labels[i], w->store.items[i].ssid,
                     sizeof(w->saved_labels[i]));
        } else {
            w->saved_labels[i][0] = '\0';
        }
    }
}

static void wifi_kv_load_ctx(S5WifiUiCtx *w) {
    if (!w) return;
    w->kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    w_zero(&w->store, (uint32_t)sizeof(w->store));
    w->store.magic  = S5_WIFI_PROF_MAGIC;
    w->auto_connect = 0u;
    w->perf_mode    = S5_WIFI_PERF_STOCK; /* Default: 100% stock Wi-Fi */
    w->band_pref    = S5_WIFI_BAND_AUTO; /* Default Auto (prefer 5G, fallback 2.4G) */

    if (w->kv != S5_KV_INVALID_HANDLE) {
        uint32_t got = 0u;
        if (s5_kv_get_blob(w->kv, S5_WIFI_KV_PROFILES, &w->store,
                           (uint32_t)sizeof(w->store), &got) == S5_KV_OK &&
            got == (uint32_t)sizeof(w->store) &&
            w->store.magic == S5_WIFI_PROF_MAGIC) {
            /* Force NUL termination on loaded strings */
            for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
                w->store.items[i].ssid[31] = '\0';
                w->store.items[i].psk[63]  = '\0';
                if (!w->store.items[i].ssid[0]) w->store.items[i].used = 0u;
            }
        } else {
            w_zero(&w->store, (uint32_t)sizeof(w->store));
            w->store.magic = S5_WIFI_PROF_MAGIC;
        }
        int32_t ac = 0;
        if (s5_kv_get_i32(w->kv, S5_WIFI_KV_AUTO, &ac) == S5_KV_OK)
            w->auto_connect = ac ? 1u : 0u;
        int32_t pm = 0;
        if (s5_kv_get_i32(w->kv, S5_WIFI_KV_PERF, &pm) == S5_KV_OK)
            w->perf_mode = (pm == (int32_t)S5_WIFI_PERF_FAST) ? S5_WIFI_PERF_FAST : S5_WIFI_PERF_STOCK;
        int32_t bp = 0;
        if (s5_kv_get_i32(w->kv, S5_WIFI_KV_BAND, &bp) == S5_KV_OK &&
            bp >= (int32_t)S5_WIFI_BAND_AUTO && bp <= (int32_t)S5_WIFI_BAND_2G)
            w->band_pref = (uint8_t)bp;
    }
    wifi_refresh_saved_labels_ctx(w);
}

#ifndef S5_HOST_TEST
static void wifi_deferred_kv_flush_job(void *ctx) {
    (void)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (w) {
        w->kv_flush_pending = 0u;
        wctx_release();
    }
    (void)s5_ui_cfg_save();
}
#endif

static void wifi_schedule_kv_flush_ctx(S5WifiUiCtx *w) {
#ifdef S5_HOST_TEST
    (void)w;
    (void)s5_ui_cfg_save();
#else
    if (!w) { (void)s5_ui_cfg_save(); return; }
    if (w->kv_flush_pending) return;
    w->kv_flush_pending = 1u;
    if (s5_sched_post_deferred(0u, S5_SCHED_PRIO_LOW, wifi_deferred_kv_flush_job, 0) != S5_OK) {
        w->kv_flush_pending = 0u;
        (void)s5_ui_cfg_save();
    }
#endif
}

static void wifi_kv_save_profiles_ctx(S5WifiUiCtx *w, int flush_now) {
    if (!w || w->kv == S5_KV_INVALID_HANDLE) return;
    w->store.magic = S5_WIFI_PROF_MAGIC;
    (void)s5_kv_set_blob(w->kv, S5_WIFI_KV_PROFILES, &w->store,
                         (uint32_t)sizeof(w->store));
    s5_ui_mark_cfg_dirty();
    if (flush_now) wifi_schedule_kv_flush_ctx(w);
}

static int wifi_find_profile_ctx(S5WifiUiCtx *w, const char *ssid) {
    if (!w || !ssid || !ssid[0]) return -1;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (w->store.items[i].used && w_streq(w->store.items[i].ssid, ssid))
            return (int)i;
    }
    return -1;
}

static uint32_t wifi_saved_count_ctx(S5WifiUiCtx *w) {
    if (!w) return 0u;
    uint32_t c = 0u;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i)
        if (w->store.items[i].used && w->store.items[i].ssid[0]) c++;
    return c;
}

int s5_wifi_ui_find_profile(const char *ssid) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return -1;
    int idx = wifi_find_profile_ctx(w, ssid);
    wctx_release();
    return idx;
}

uint32_t s5_wifi_ui_saved_count(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0u;
    uint32_t c = wifi_saved_count_ctx(w);
    wctx_release();
    return c;
}

int s5_wifi_ui_save_profile(const char *ssid, const char *psk, uint8_t sec) {
    if (!ssid || !ssid[0] || !wifi_ensure_ctx()) return -1;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return -1;
    int idx = wifi_find_profile_ctx(w, ssid);
    if (idx < 0) {
        for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
            if (!w->store.items[i].used) { idx = (int)i; break; }
        }
    }
    if (idx < 0) {
        /* Evict least-recently-used slot */
        uint32_t oldest = 0u;
        for (uint32_t i = 1u; i < S5_WIFI_MAX_SAVED; ++i) {
            if (w->store.items[i].last_ok_seq < w->store.items[oldest].last_ok_seq)
                oldest = i;
        }
        idx = (int)oldest;
    }
    S5WifiProfile *pr = &w->store.items[idx];
    w_zero_secure(pr, (uint32_t)sizeof(*pr));
    pr->used = 1u;
    pr->sec  = sec;
    pr->last_ok_seq = ++w->store.seq;
    w_strcpy(pr->ssid, ssid, sizeof(pr->ssid));
    w_strcpy(pr->psk, psk ? psk : "", sizeof(pr->psk));
    wifi_refresh_saved_labels_ctx(w);
    wifi_sync_saved_ui_items_ctx(w);
    wifi_kv_save_profiles_ctx(w, 1);
    wctx_release();
    return idx;
}

int s5_wifi_ui_delete_profile(const char *ssid) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return -1;
    int idx = wifi_find_profile_ctx(w, ssid);
    if (idx < 0) { wctx_release(); return -1; }
    /* Compact remaining entries so saved_labels indices match store indices */
    for (uint32_t i = (uint32_t)idx; i + 1u < S5_WIFI_MAX_SAVED; ++i)
        w->store.items[i] = w->store.items[i + 1u];
    w_zero_secure(&w->store.items[S5_WIFI_MAX_SAVED - 1u], (uint32_t)sizeof(S5WifiProfile));
    wifi_refresh_saved_labels_ctx(w);
    wifi_sync_saved_ui_items_ctx(w);
    wifi_kv_save_profiles_ctx(w, 1);
    wctx_release();
    return 0;
}

int s5_wifi_ui_set_auto_connect(int enable) {
    if (!wifi_ensure_ctx()) return -1;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return -1;
    w->auto_connect = enable ? 1u : 0u;
    if (w->kv != S5_KV_INVALID_HANDLE)
        (void)s5_kv_set_i32(w->kv, S5_WIFI_KV_AUTO, (int32_t)w->auto_connect);
    s5_ui_mark_cfg_dirty();
    wctx_release();
    return 0;
}

int s5_wifi_ui_get_auto_connect(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0;
    int v = (int)w->auto_connect;
    wctx_release();
    return v;
}

int s5_wifi_ui_set_perf_mode(int mode) {
    if (!wifi_ensure_ctx()) return -1;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return -1;
    uint8_t m = (mode == (int)S5_WIFI_PERF_FAST) ? S5_WIFI_PERF_FAST : S5_WIFI_PERF_STOCK;
    w->perf_mode = m;
    if (w->kv != S5_KV_INVALID_HANDLE)
        (void)s5_kv_set_i32(w->kv, S5_WIFI_KV_PERF, (int32_t)m);
    s5_ui_mark_cfg_dirty();
    wifi_schedule_kv_flush_ctx(w);
    wctx_release();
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
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return (int)S5_WIFI_PERF_STOCK;
    int v = (int)w->perf_mode;
    wctx_release();
    return v;
}

static uint8_t wifi_band_pref_to_ch_ctx(S5WifiUiCtx *w) {
    if (!w) return 0u;
    if (w->band_pref == S5_WIFI_BAND_5G) return 5u;
    if (w->band_pref == S5_WIFI_BAND_2G) return 2u;
    return 0u;
}

static void wifi_begin_connect(const char *ssid, const char *psk, uint8_t band, int interactive);

int s5_wifi_ui_set_band_pref(int mode) {
    if (!wifi_ensure_ctx()) return -1;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return -1;
    uint8_t m = (mode == (int)S5_WIFI_BAND_5G) ? S5_WIFI_BAND_5G :
                (mode == (int)S5_WIFI_BAND_2G) ? S5_WIFI_BAND_2G : S5_WIFI_BAND_AUTO;
    w->band_pref = m;
    if (w->kv != S5_KV_INVALID_HANDLE)
        (void)s5_kv_set_i32(w->kv, S5_WIFI_KV_BAND, (int32_t)m);
    s5_ui_mark_cfg_dirty();
    wifi_schedule_kv_flush_ctx(w);

    /* If actively connected/connecting on a mismatched band under an Only mode, switch immediately */
    uint8_t want_ch = wifi_band_pref_to_ch_ctx(w);
    if (want_ch != 0u && w->sta_want && w->target_ssid[0]) {
        S5NetStaInfo si;
        uint8_t cur_band = w->target_band;
        if (s5_net_get_sta_info(&si) == S5_NET_OK && si.sta_band != 0u)
            cur_band = si.sta_band;
        if (cur_band != want_ch) {
            char ssid_copy[32];
            char psk_copy[64];
            s5_mutex_lock(&s_wifi_lock);
            w_strcpy(ssid_copy, w->target_ssid, sizeof(ssid_copy));
            w_strcpy(psk_copy,  w->target_psk,  sizeof(psk_copy));
            s5_mutex_unlock(&s_wifi_lock);
            wctx_release();
            wifi_begin_connect(ssid_copy, psk_copy, want_ch, 1);
            w_zero_secure(psk_copy, (uint32_t)sizeof(psk_copy));
            return 0;
        }
    }
    wctx_release();
    w_invalidate_if_open();
    return 0;
}

int s5_wifi_ui_get_band_pref(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return (int)S5_WIFI_BAND_AUTO;
    int v = (int)w->band_pref;
    wctx_release();
    return v;
}

/* ========================= NET BRIDGE & STA ACTIONS ========================= */

static void bench_free_phys_if_idle_locked(S5WifiUiCtx *w);

static int wifi_ensure_net_held_ctx(S5WifiUiCtx *w, int interactive) {
    if (!w) return S5_NET_ERR_INVAL;
    s5_mutex_lock(&s_wifi_lock);
    int held = (w->net_held != 0u) ? 1 : 0;
    s5_mutex_unlock(&s_wifi_lock);
    if (held) return S5_NET_OK;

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
    int dup = 0;
    s5_mutex_lock(&s_wifi_lock);
    if (w->net_held) dup = 1;
    else             w->net_held = 1u;
    s5_mutex_unlock(&s_wifi_lock);
    if (dup)
        (void)s5_net_set_enabled(0);
    return S5_NET_OK;
}

static void wifi_release_net_if_unused_ctx(S5WifiUiCtx *w) {
    if (!w) return;
    int do_disable = 0;
    s5_mutex_lock(&s_wifi_lock);
    if (w->net_held && !w->wifi_en && !w->sta_want && !w->bench_en && !w->scan_active) {
        w->net_held = 0u;
        do_disable  = 1;
    }
    s5_mutex_unlock(&s_wifi_lock);
    if (do_disable) {
        (void)s5_net_set_enabled(0);
        if (!s5_net_is_enabled()) {
            /* CPU3 s5netd is now stopped; no SEND_PHYS_DONE can arrive -> reclaim bench DMA slabs */
            s5_mutex_lock(&s_wifi_lock);
            w->bench_phys_inflight = 0u;
            for (uint32_t i = 0u; i < S5_WIFI_BENCH_PHYS_SLOTS; ++i) {
                w->bench_phys_tok[i] = 0u;
                w->bench_phys_len[i] = 0u;
            }
            bench_free_phys_if_idle_locked(w);
            s5_mutex_unlock(&s_wifi_lock);
        }
    }
}

static int wifi_dispatch_sta_connect_ctx(S5WifiUiCtx *w) {
    if (!w) return S5_NET_ERR_INVAL;
    S5NetWifiCtrlReq req;
    w_zero(&req, (uint32_t)sizeof(req));
    s5_mutex_lock(&s_wifi_lock);
    if (!w->target_ssid[0]) {
        s5_mutex_unlock(&s_wifi_lock);
        return S5_NET_ERR_INVAL;
    }
    req.mode    = S5_NET_WIFI_MODE_STA;
    req.channel = w->target_band; /* 0=auto(prefer 5G), 2=2.4G, 5=5G */
    req.flags   = (uint16_t)((w->perf_mode == S5_WIFI_PERF_FAST) ? S5_NET_WIFI_F_HIGH_SPEED : 0u);
    w_strcpy(req.ssid, w->target_ssid, sizeof(req.ssid));
    w_strcpy(req.psk,  w->target_psk,  sizeof(req.psk));
    s5_mutex_unlock(&s_wifi_lock);
    int rc = s5_net_wifi_ctrl(&req);
    w_zero_secure(req.psk, (uint32_t)sizeof(req.psk));
    return rc;
}

static int wifi_dispatch_scan_ctx(S5WifiUiCtx *w) {
    S5NetWifiCtrlReq req;
    w_zero(&req, (uint32_t)sizeof(req));
    req.mode    = S5_NET_WIFI_MODE_SCAN;
    req.channel = wifi_band_pref_to_ch_ctx(w); /* 0=auto(both), 5=5G Only, 2=2.4G Only */
    return s5_net_wifi_ctrl(&req);
}

static void wifi_begin_connect(const char *ssid, const char *psk, uint8_t band, int interactive) {
    if (!ssid || !ssid[0]) return;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    if (wifi_ensure_net_held_ctx(w, interactive) != S5_NET_OK) {
        wctx_release();
        return;
    }

    S5NetStaInfo cur_si;
    int has_cur_si = (s5_net_get_sta_info(&cur_si) == S5_NET_OK) ? 1 : 0;
    s5_mutex_lock(&s_wifi_lock);
    w_strcpy(w->target_ssid, ssid, sizeof(w->target_ssid));
    w_strcpy(w->target_psk,  psk ? psk : "", sizeof(w->target_psk));
    w->target_band          = (band == 5u || band == 2u) ? band : 0u;
    w->wifi_en              = 1u;
    w->sta_want             = 1u;
    w->auto_scan_connecting = 0u;
    w->last_sta_state       = S5_NET_STA_CONNECTING;
    w->sta_wait_transition  = 1u;
    w->sta_wait_need_leave  = 0u;
    w->sta_wait_deadline_ms = s5_sys_tick_ms() + 2000u;
    if (has_cur_si &&
        cur_si.sta_state == S5_NET_STA_CONNECTED &&
        cur_si.sta_ssid[0] && w_streq(cur_si.sta_ssid, w->target_ssid) &&
        (w->target_band == 0u || cur_si.sta_band == w->target_band)) {
        w->sta_wait_need_leave = 1u;
    }
    s5_mutex_unlock(&s_wifi_lock);

    S5NetStatus st;
    if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
        s5_mutex_lock(&s_wifi_lock);
        w->pending_op = WIFI_PEND_NONE;
        s5_mutex_unlock(&s_wifi_lock);
        int rc = wifi_dispatch_sta_connect_ctx(w);
        if (rc != S5_NET_OK) {
            s5_mutex_lock(&s_wifi_lock);
            w->sta_want            = 0u;
            w->wifi_en             = 0u;
            w->sta_wait_transition = 0u;
            w->sta_wait_need_leave = 0u;
            w->last_sta_state      = S5_NET_STA_IDLE;
            w_zero_secure(w->target_psk, (uint32_t)sizeof(w->target_psk));
            if (!interactive)
                w->deferred_release = 1u;
            s5_mutex_unlock(&s_wifi_lock);
            if (interactive) {
                s5_ui_toast(rc == S5_NET_ERR_BUSY ? "CORE.net.busy" : "CORE.net.err_fail", 1800u);
                wifi_release_net_if_unused_ctx(w);
            }
            w_invalidate_if_open();
            wctx_release();
            return;
        }
    } else {
        s5_mutex_lock(&s_wifi_lock);
        w->pending_op = WIFI_PEND_CONNECT;
        s5_mutex_unlock(&s_wifi_lock);
    }
    if (interactive) s5_ui_toast("CORE.net.connecting", 1400u);
    w_invalidate_if_open();
    wctx_release();
}

static void wifi_begin_scan(int for_auto, int interactive) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    if (wifi_ensure_net_held_ctx(w, interactive) != S5_NET_OK) {
        wctx_release();
        return;
    }

    s5_mutex_lock(&s_wifi_lock);
    w->wifi_en              = 1u;
    w->scan_active          = 1u;
    w->auto_scan_connecting = for_auto ? 1u : 0u;
    s5_mutex_unlock(&s_wifi_lock);

    S5NetStatus st;
    if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
        s5_mutex_lock(&s_wifi_lock);
        w->pending_op = WIFI_PEND_NONE;
        s5_mutex_unlock(&s_wifi_lock);
        int rc = wifi_dispatch_scan_ctx(w);
        if (rc != S5_NET_OK) {
            s5_mutex_lock(&s_wifi_lock);
            w->scan_active = 0u;
            w->auto_scan_connecting = 0u;
            if (!w->sta_want) w->wifi_en = 0u;
            s5_mutex_unlock(&s_wifi_lock);
            if (interactive) {
                s5_ui_toast(rc == S5_NET_ERR_BUSY ? "CORE.net.busy" : "CORE.net.err_fail", 1800u);
            }
            wifi_release_net_if_unused_ctx(w);
            w_invalidate_if_open();
            wctx_release();
            return;
        }
    } else {
        s5_mutex_lock(&s_wifi_lock);
        w->pending_op = WIFI_PEND_SCAN;
        s5_mutex_unlock(&s_wifi_lock);
    }
    if (interactive) s5_ui_toast("CORE.net.scanning", 1400u);
    w_invalidate_if_open();
    wctx_release();
}

static void wifi_stop_sta_ctx(S5WifiUiCtx *w) {
    if (!w) return;
    int held;
    s5_mutex_lock(&s_wifi_lock);
    w->wifi_en              = 0u;
    w->sta_want             = 0u;
    w->scan_active          = 0u;
    w->auto_scan_connecting = 0u;
    w->pending_op           = WIFI_PEND_NONE;
    w->last_sta_state       = S5_NET_STA_IDLE;
    w->sta_wait_transition  = 0u;
    w_zero_secure(w->target_psk, (uint32_t)sizeof(w->target_psk));
    held = (w->net_held != 0u) ? 1 : 0;
    s5_mutex_unlock(&s_wifi_lock);
    if (held && s5_net_is_enabled()) {
        S5NetWifiCtrlReq req;
        w_zero(&req, (uint32_t)sizeof(req));
        req.mode = S5_NET_WIFI_MODE_STOP;
        (void)s5_net_wifi_ctrl(&req);
    }
    wifi_release_net_if_unused_ctx(w);
    w_invalidate_if_open();
}

static void wifi_stop_sta(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    wifi_stop_sta_ctx(w);
    wctx_release();
}

/* Pick best saved profile matching scanned APs (respects band_pref: Auto prefers 5G) */
static int wifi_pick_best_saved_from_scan_ctx(S5WifiUiCtx *w, uint8_t *out_band) {
    uint8_t forced = wifi_band_pref_to_ch_ctx(w);
    if (out_band) *out_band = forced;
    if (!w) return -1;
    int best_pidx = -1;
    uint8_t best_band = forced;
    int32_t best_score = -10000;

    uint32_t sc = w->scan.count;
    if (sc > S5_NET_WIFI_SCAN_MAX) sc = S5_NET_WIFI_SCAN_MAX;
    for (uint32_t i = 0u; i < sc; ++i) {
        if (forced != 0u && w->scan.entries[i].band != forced)
            continue;
        int pidx = wifi_find_profile_ctx(w, w->scan.entries[i].ssid);
        if (pidx >= 0) {
            int32_t score = (int32_t)w->scan.entries[i].rssi +
                            ((w->scan.entries[i].band == 5u) ? 15 : 0);
            if (score > best_score) {
                best_score = score;
                best_pidx  = pidx;
                best_band  = forced ? forced : w->scan.entries[i].band;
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
        if (w->store.items[i].used && w->store.items[i].ssid[0]) {
            if (best_pidx < 0 || w->store.items[i].last_ok_seq >= best_seq) {
                best_seq  = w->store.items[i].last_ok_seq;
                best_pidx = (int)i;
            }
        }
    }
    return best_pidx;
}

static void on_wifi_scan_res(void *ctx, const S5NetWifiScanResult *res) {
    (void)ctx;
    if (!res) return;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    w->scan = *res;
    if (w->scan.count > S5_NET_WIFI_SCAN_MAX)
        w->scan.count = S5_NET_WIFI_SCAN_MAX;
    for (uint32_t i = 0u; i < w->scan.count; ++i)
        w->scan.entries[i].ssid[sizeof(w->scan.entries[i].ssid) - 1u] = '\0';
    s5_mutex_lock(&s_wifi_lock);
    w->scan_active = 0u;
    int do_auto = (w->auto_scan_connecting != 0u) ? 1 : 0;
    if (do_auto) w->auto_scan_connecting = 0u;
    s5_mutex_unlock(&s_wifi_lock);

    uint32_t vis = w->scan.count;
    if (vis > S5_WIFI_SCAN_UI_MAX) vis = S5_WIFI_SCAN_UI_MAX;
    for (uint32_t i = 0u; i < vis; ++i)
        w_strcpy(w->scan_labels[i], w->scan.entries[i].ssid, sizeof(w->scan_labels[i]));
    for (uint32_t i = vis; i < S5_WIFI_SCAN_UI_MAX; ++i)
        w->scan_labels[i][0] = '\0';
    wifi_sync_scan_ui_items_ctx(w);

    if (res->status == 1u) {
        /* CPU3 s5netd refused scan because a SoftAP (ap0) is currently active */
        s5_mutex_lock(&s_wifi_lock);
        if (!w->sta_want) w->wifi_en = 0u;
        w->deferred_release = 1u;
        s5_mutex_unlock(&s_wifi_lock);
        if (!do_auto || s5_ui_is_open())
            s5_ui_toast("CORE.net.busy", 1800u);
    } else if (do_auto) {
        uint8_t best_band = 0u;
        int pidx = wifi_pick_best_saved_from_scan_ctx(w, &best_band);
        if (pidx >= 0) {
            S5WifiProfile *pr = &w->store.items[pidx];
            wifi_begin_connect(pr->ssid, pr->psk, best_band, 0);
        } else {
            s5_mutex_lock(&s_wifi_lock);
            if (!w->sta_want) w->wifi_en = 0u;
            w->deferred_release = 1u;
            s5_mutex_unlock(&s_wifi_lock);
        }
    } else if (!w->sta_want) {
        /* Scan finished while user is browsing; keep scan results visible */
        s5_ui_toast(w->scan.count > 0u ? "CORE.net.scan_done" : "CORE.net.scan_empty", 1400u);
    }
    w_invalidate_if_open();
    wctx_release();
}

/* ========================= BENCHMARK SERVER (PORT 2224) ========================= */

static void bench_free_phys_if_idle_locked(S5WifiUiCtx *w) {
    if (!w) return;
    for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
        if ((w->bench_phys_inflight & (uint8_t)(1u << s)) == 0u && w->bench_phys_buf[s]) {
            s5_heap_free(w->bench_phys_buf[s]);
            w->bench_phys_buf[s] = 0;
        }
    }
}

static void bench_reset_conn_locked(S5WifiUiCtx *w) {
    if (!w) return;
    w->bench_cid          = -1;
    w->bench_mode         = 0u;
    w->bench_hdr_got      = 0u;
    w->bench_tx_done      = 0u;
    w->bench_target_bytes = 0u;
    w->bench_cur_bytes    = 0u;
    w->bench_queued_bytes = 0u;
    w->bench_t0_ms        = 0u;
    w->bench_zc_pkts      = 0u;
    bench_free_phys_if_idle_locked(w);
}

static void bench_send_rx_result_locked(S5WifiUiCtx *w, int32_t cid) {
    if (!w) return;
    uint32_t dt = s5_sys_tick_ms() - w->bench_t0_ms;
    if (dt == 0u) dt = 1u;
    w->bench_last_rx_kibs = w_calc_kibs(w->bench_cur_bytes, dt);
    w->bench_last_bytes   = w->bench_cur_bytes;

    S5WifiBenchResp rsp;
    rsp.magic      = S5_WIFI_BENCH_RSP_MAGIC;
    rsp.bytes_done = w->bench_cur_bytes;
    rsp.elapsed_ms = dt;
    rsp.zc_pkts    = w->bench_zc_pkts;
    (void)s5_net_tcp_send(cid, &rsp, (uint32_t)sizeof(rsp));
}

static void bench_finish_tx_locked(S5WifiUiCtx *w, int32_t cid) {
    if (!w) return;
    uint32_t dt = s5_sys_tick_ms() - w->bench_t0_ms;
    if (dt == 0u) dt = 1u;
    w->bench_tx_done      = 1u;
    w->bench_last_tx_kibs = w_calc_kibs(w->bench_cur_bytes, dt);
    w->bench_last_bytes   = w->bench_cur_bytes;
    (void)s5_net_tcp_close(cid);
    bench_reset_conn_locked(w);
}

static int bench_pump_tx_locked(S5WifiUiCtx *w, int32_t cid) {
    if (!w || w->bench_mode != S5_WIFI_BENCH_MODE_TX || w->bench_tx_done)
        return 0;
    if (w->bench_target_bytes == 0u) {
        bench_finish_tx_locked(w, cid);
        return 1;
    }

#ifndef S5_HOST_TEST
    /* Fast path: double-buffered Plan B SEND_PHYS (2x 256 KiB Bank-0 Cached via /proc/s5_dma) */
    if (w->bench_queued_bytes == 0u && w->bench_cur_bytes == 0u) {
        for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
            if (!w->bench_phys_buf[s]) {
                uint8_t *buf = (uint8_t *)s5_heap_alloc(S5_WIFI_BENCH_PHYS_SZ, 64u);
                if (buf) {
                    buf[0] = 0x53u;
                    buf[S5_WIFI_BENCH_PHYS_SZ - 1u] = 0x35u;
                    w->bench_phys_buf[s] = buf;
                }
            }
        }
    }
    if (w->bench_phys_buf[0]) {
        for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
            if (!w->bench_phys_buf[s]) continue;
            if ((w->bench_phys_inflight & (uint8_t)(1u << s)) != 0u) continue;
            if (w->bench_queued_bytes >= w->bench_target_bytes) break;
            uint32_t rem = w->bench_target_bytes - w->bench_queued_bytes;
            uint32_t chunk = (rem > S5_WIFI_BENCH_PHYS_SZ) ? S5_WIFI_BENCH_PHYS_SZ : rem;
            uint32_t tok = ++w->bench_phys_tok_seq;
            if (tok == 0u) tok = ++w->bench_phys_tok_seq;
            S5NetSendPhysDesc pd;
            w_zero(&pd, (uint32_t)sizeof(pd));
            pd.phys_addr = (uint32_t)(uintptr_t)w->bench_phys_buf[s];
            pd.len       = chunk;
            pd.token     = tok;
            pd.proto     = S5_NET_ZC_PROTO_TCP;
            int prc = s5_net_send_phys(cid, &pd);
            if (prc == S5_NET_OK) {
                w->bench_phys_tok[s] = tok;
                w->bench_phys_len[s] = chunk;
                w->bench_phys_inflight |= (uint8_t)(1u << s);
                w->bench_queued_bytes += chunk;
            } else if (prc == S5_NET_ERR_FULL) {
                break;
            } else {
                if (w->bench_phys_inflight == 0u && w->bench_queued_bytes == 0u) {
                    /* Fallback to Plan A ZC TX if SEND_PHYS rejected */
                    bench_free_phys_if_idle_locked(w);
                    goto plan_a_tx;
                }
                break;
            }
        }
        return 0;
    }
plan_a_tx:
#endif

    for (uint32_t burst = 0u; burst < 32u && w->bench_cur_bytes < w->bench_target_bytes; ++burst) {
        uint32_t rem = w->bench_target_bytes - w->bench_cur_bytes;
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
        w->bench_cur_bytes += chunk;
        w->bench_zc_pkts++;
    }
    uint32_t dt = s5_sys_tick_ms() - w->bench_t0_ms;
    if (dt >= 50u && w->bench_cur_bytes > 0u) {
        w->bench_last_tx_kibs = w_calc_kibs(w->bench_cur_bytes, dt);
        w->bench_last_bytes   = w->bench_cur_bytes;
    }
    if (w->bench_cur_bytes >= w->bench_target_bytes) {
        bench_finish_tx_locked(w, cid);
        return 1;
    }
    return 0;
}

static void bench_on_accept(void *ctx, int32_t lid, int32_t cid, uint32_t ip, uint16_t port) {
    (void)ctx; (void)lid; (void)ip; (void)port;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    s5_mutex_lock(&s_wifi_lock);
    if (w->bench_cid >= 0 && w->bench_cid != cid)
        (void)s5_net_tcp_close(w->bench_cid);
    bench_reset_conn_locked(w);
    w->bench_cid = cid;
    s5_mutex_unlock(&s_wifi_lock);
    wctx_release();
}

static void bench_on_event(void *ctx, int32_t cid, uint32_t ev, const uint8_t *data, uint32_t len) {
    (void)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    int need_inv = 0;

    s5_mutex_lock(&s_wifi_lock);
    /* Always process Plan B SEND_PHYS_DONE even after EV_CLOSED to safely release DMA buffers */
    if (ev == S5_NET_EV_PHYS_DONE && data && len >= (uint32_t)sizeof(S5NetSendPhysDone)) {
        S5NetSendPhysDone done;
        uint8_t *dd = (uint8_t *)&done;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(done); ++i) dd[i] = data[i];
        int match_s = -1;
        for (uint32_t s = 0u; s < S5_WIFI_BENCH_PHYS_SLOTS; ++s) {
            if ((w->bench_phys_inflight & (uint8_t)(1u << s)) != 0u &&
                done.token == w->bench_phys_tok[s]) {
                match_s = (int)s;
                break;
            }
        }
        if (match_s >= 0) {
            uint32_t submitted = w->bench_phys_len[match_s];
            w->bench_phys_inflight &= (uint8_t)~(1u << (uint32_t)match_s);
            w->bench_phys_tok[match_s] = 0u;
            w->bench_phys_len[match_s] = 0u;
            if (cid == w->bench_cid && w->bench_mode == S5_WIFI_BENCH_MODE_TX &&
                !w->bench_tx_done) {
                if (done.bytes_or_err > 0 && (uint32_t)done.bytes_or_err >= submitted) {
                    w->bench_cur_bytes += (uint32_t)done.bytes_or_err;
                    w->bench_zc_pkts++;
                    uint32_t dt = s5_sys_tick_ms() - w->bench_t0_ms;
                    if (dt >= 50u) {
                        w->bench_last_tx_kibs = w_calc_kibs(w->bench_cur_bytes, dt);
                        w->bench_last_bytes   = w->bench_cur_bytes;
                    }
                    if (w->bench_cur_bytes >= w->bench_target_bytes &&
                        w->bench_phys_inflight == 0u) {
                        bench_finish_tx_locked(w, cid);
                        need_inv = 1;
                    } else {
                        need_inv = bench_pump_tx_locked(w, cid);
                    }
                } else {
                    (void)s5_net_tcp_close(cid);
                    bench_reset_conn_locked(w);
                }
            } else {
                bench_free_phys_if_idle_locked(w);
            }
        }
        s5_mutex_unlock(&s_wifi_lock);
        if (need_inv) w_invalidate_if_open();
        wctx_release();
        return;
    }

    if (cid != w->bench_cid) {
        s5_mutex_unlock(&s_wifi_lock);
        wctx_release();
        return;
    }

    if (ev == S5_NET_EV_DATA && data && len > 0u) {
        uint32_t off = 0u;
        if (w->bench_mode == 0u) {
            while (off < len && w->bench_hdr_got < (uint8_t)sizeof(S5WifiBenchReq))
                w->bench_hdr_buf[w->bench_hdr_got++] = data[off++];
            if (w->bench_hdr_got < (uint8_t)sizeof(S5WifiBenchReq)) {
                s5_mutex_unlock(&s_wifi_lock);
                wctx_release();
                return;
            }
            S5WifiBenchReq req;
            uint8_t *d = (uint8_t *)&req;
            for (uint32_t i = 0u; i < sizeof(req); ++i) d[i] = w->bench_hdr_buf[i];
            if (req.magic != S5_WIFI_BENCH_REQ_MAGIC ||
                req.mode < S5_WIFI_BENCH_MODE_RX || req.mode > S5_WIFI_BENCH_MODE_PING) {
                (void)s5_net_tcp_close(cid);
                bench_reset_conn_locked(w);
                s5_mutex_unlock(&s_wifi_lock);
                wctx_release();
                return;
            }
            w->bench_mode         = req.mode;
            w->bench_target_bytes = (req.total_bytes > S5_WIFI_BENCH_MAX_B)
                                    ? S5_WIFI_BENCH_MAX_B : req.total_bytes;
            w->bench_cur_bytes    = 0u;
            w->bench_queued_bytes = 0u;
            w->bench_t0_ms        = s5_sys_tick_ms();
            w->bench_zc_pkts      = 0u;
            if (req.mode == S5_WIFI_BENCH_MODE_TX) {
                need_inv = bench_pump_tx_locked(w, cid);
                s5_mutex_unlock(&s_wifi_lock);
                if (need_inv) w_invalidate_if_open();
                wctx_release();
                return;
            }
        }
        uint32_t rem = len - off;
        if (rem > 0u) {
            if (w->bench_mode == S5_WIFI_BENCH_MODE_RX) {
                w->bench_cur_bytes += rem;
                w->bench_zc_pkts++;
                uint32_t dt = s5_sys_tick_ms() - w->bench_t0_ms;
                if (dt >= 100u) {
                    w->bench_last_rx_kibs = w_calc_kibs(w->bench_cur_bytes, dt);
                    w->bench_last_bytes   = w->bench_cur_bytes;
                }
                if (w->bench_target_bytes > 0u &&
                    w->bench_cur_bytes >= w->bench_target_bytes) {
                    bench_send_rx_result_locked(w, cid);
                    w->bench_mode = 0u;
                    w->bench_hdr_got = 0u;
                    need_inv = 1;
                }
            } else if (w->bench_mode == S5_WIFI_BENCH_MODE_PING) {
                w->bench_ping_cnt++;
                (void)s5_net_tcp_send(cid, data + off, rem);
            }
        }
    } else if (ev == S5_NET_EV_TICK) {
        if (w->bench_mode == S5_WIFI_BENCH_MODE_TX)
            need_inv = bench_pump_tx_locked(w, cid);
    } else if (ev == S5_NET_EV_CLOSED) {
        if (w->bench_mode == S5_WIFI_BENCH_MODE_RX && w->bench_cur_bytes > 0u) {
            uint32_t dt = s5_sys_tick_ms() - w->bench_t0_ms;
            if (dt == 0u) dt = 1u;
            w->bench_last_rx_kibs = w_calc_kibs(w->bench_cur_bytes, dt);
            w->bench_last_bytes   = w->bench_cur_bytes;
            need_inv = 1;
        }
        bench_reset_conn_locked(w);
    }
    s5_mutex_unlock(&s_wifi_lock);
    if (need_inv) w_invalidate_if_open();
    wctx_release();
}

int s5_wifi_ui_set_bench_enabled(int enable) {
    if (enable) {
        if (!wifi_ensure_ctx()) return -1;
        S5WifiUiCtx *w = wctx_acquire();
        if (!w) return -1;
        s5_mutex_lock(&s_wifi_lock);
        int already = (w->bench_en && w->bench_lid >= 0) ? 1 : 0;
        s5_mutex_unlock(&s_wifi_lock);
        if (already) { wctx_release(); return 0; }
        int rc = wifi_ensure_net_held_ctx(w, 1);
        if (rc != S5_NET_OK) { wctx_release(); return rc; }
        int lid = s5_net_tcp_listen_ex(S5_WIFI_BENCH_PORT, S5_NET_LISTEN_F_NO_AUTH,
                                       bench_on_accept, bench_on_event, 0);
        if (lid < 0) {
            wifi_release_net_if_unused_ctx(w);
            wctx_release();
            return lid;
        }
        s5_mutex_lock(&s_wifi_lock);
        w->bench_lid = lid;
        w->bench_en  = 1u;
        bench_reset_conn_locked(w);
        s5_mutex_unlock(&s_wifi_lock);
        wctx_release();
    } else {
        S5WifiUiCtx *w = wctx_acquire();
        if (!w) return 0;
        int32_t lid, cid;
        s5_mutex_lock(&s_wifi_lock);
        lid = w->bench_lid;
        cid = w->bench_cid;
        w->bench_lid = -1;
        w->bench_en  = 0u;
        bench_reset_conn_locked(w);
        s5_mutex_unlock(&s_wifi_lock);
        /* Unlisten BEFORE closing bench_cid so conns[bench_cid].on_event stays intact to
         * receive any trailing SEND_PHYS_DONE and free the 512 KiB DMA slab! */
        if (lid >= 0) (void)s5_net_tcp_unlisten(lid);
        if (cid >= 0) (void)s5_net_tcp_close(cid);
        wifi_release_net_if_unused_ctx(w);
        wctx_release();
    }
    w_invalidate_if_open();
    return 0;
}

int s5_wifi_ui_is_bench_enabled(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0;
    int v = (w->bench_en && w->bench_lid >= 0) ? 1 : 0;
    wctx_release();
    return v;
}

uint32_t s5_wifi_ui_get_last_rx_kibs(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0u;
    uint32_t v = w->bench_last_rx_kibs;
    wctx_release();
    return v;
}

uint32_t s5_wifi_ui_get_last_tx_kibs(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0u;
    uint32_t v = w->bench_last_tx_kibs;
    wctx_release();
    return v;
}

/* ========================= OSK & DIALOG CALLBACKS ========================= */

static void wifi_on_osk_result(void *ctx, int32_t ok, const char *text) {
    (void)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    if (!ok || !text) {
        w->osk_mode = 0u;
        wctx_release();
        return;
    }
    uint8_t mode = w->osk_mode;
    w->osk_mode = 0u;

    if (mode == 1u) {
        /* Password entered for scanned AP -> save to KV & connect on selected band */
        (void)s5_wifi_ui_save_profile(w->target_ssid, text, w->target_sec);
        wifi_begin_connect(w->target_ssid, text, w->target_band, 1);
    } else if (mode == 2u) {
        /* Manual SSID entered -> now ask for password (empty = Open) */
        if (!text[0]) { wctx_release(); return; }
        w_strcpy(w->target_ssid, text, sizeof(w->target_ssid));
        w->target_sec  = S5_NET_WIFI_SEC_WPA2;
        w->target_band = 0u;
        w->osk_mode    = 3u;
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
            wctx_release();
            return;
        }
        uint8_t sec = (plen == 0u) ? S5_NET_WIFI_SEC_OPEN : S5_NET_WIFI_SEC_WPA2;
        (void)s5_wifi_ui_save_profile(w->target_ssid, text, sec);
        wifi_begin_connect(w->target_ssid, text, wifi_band_pref_to_ch_ctx(w), 1);
    } else if (mode == 4u) {
        /* Edit saved profile password */
        uint32_t plen = 0u;
        while (text[plen]) plen++;
        if (plen > 0u && plen < 8u) {
            s5_ui_toast("CORE.net.pass_len_err", 1800u);
            wctx_release();
            return;
        }
        uint8_t sec = (plen == 0u) ? S5_NET_WIFI_SEC_OPEN : S5_NET_WIFI_SEC_WPA2;
        (void)s5_wifi_ui_save_profile(w->target_ssid, text, sec);
        s5_ui_toast("CORE.net.pass_saved", 1500u);
        wifi_begin_connect(w->target_ssid, text, wifi_band_pref_to_ch_ctx(w), 1);
    }
    wctx_release();
}

static void wifi_saved_manage_dlg_cb(void *ctx, int32_t btn) {
    (void)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w || w->selected_saved >= S5_WIFI_MAX_SAVED) {
        if (w) wctx_release();
        return;
    }
    S5WifiProfile *pr = &w->store.items[w->selected_saved];
    if (!pr->used || !pr->ssid[0]) { wctx_release(); return; }

    if (btn == 0) {
        /* Forget network */
        char ssid_copy[32];
        w_strcpy(ssid_copy, pr->ssid, sizeof(ssid_copy));
        if (w->sta_want && w_streq(w->target_ssid, ssid_copy))
            wifi_stop_sta_ctx(w);
        else if (w_streq(w->target_ssid, ssid_copy))
            w_zero_secure(w->target_psk, (uint32_t)sizeof(w->target_psk));
        (void)s5_wifi_ui_delete_profile(ssid_copy);
        s5_ui_toast("CORE.net.forgotten", 1400u);
        w_invalidate_if_open();
    } else if (btn == 1) {
        /* Edit password */
        w_strcpy(w->target_ssid, pr->ssid, sizeof(w->target_ssid));
        w->target_sec = pr->sec;
        w->osk_mode   = 4u;
        S5UiOskSpec osk;
        w_zero(&osk, (uint32_t)sizeof(osk));
        osk.title        = "CORE.net.enter_pass_opt";
        osk.initial_text = pr->psk;
        osk.max_len      = 63u;
        osk.min_len      = 0u;
        osk.on_result    = wifi_on_osk_result;
        (void)s5_ui_show_osk(&osk);
    }
    wctx_release();
}

static void wifi_saved_action_dlg_cb(void *ctx, int32_t btn) {
    (void)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w || w->selected_saved >= S5_WIFI_MAX_SAVED) {
        if (w) wctx_release();
        return;
    }
    S5WifiProfile *pr = &w->store.items[w->selected_saved];
    if (!pr->used || !pr->ssid[0]) { wctx_release(); return; }

    if (btn == 1) {
        /* Connect now (follows Wi-Fi band preference: Auto / 5G Only / 2.4G Only) */
        wifi_begin_connect(pr->ssid, pr->psk, wifi_band_pref_to_ch_ctx(w), 1);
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
    wctx_release();
}

/* ========================= UI CALLBACKS ========================= */

int s5_wifi_ui_is_enabled(void) {
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0;
    int en = (w->wifi_en != 0u) ? 1 : 0;
    wctx_release();
    return en;
}

int s5_wifi_ui_set_enabled(int enable) {
    if (enable) {
        if (!wifi_ensure_ctx()) return S5_NET_ERR_INVAL;
        S5WifiUiCtx *w = wctx_acquire();
        if (!w) return S5_NET_ERR_INVAL;
        int rc = wifi_ensure_net_held_ctx(w, 1);
        if (rc != S5_NET_OK) { wctx_release(); return rc; }
        s5_mutex_lock(&s_wifi_lock);
        w->wifi_en = 1u;
        s5_mutex_unlock(&s_wifi_lock);
        if (s5_wifi_ui_saved_count() > 0u)
            wifi_begin_scan(1, 1);
        else
            wifi_begin_scan(0, 1);
        w_invalidate_if_open();
        wctx_release();
        return S5_NET_OK;
    }
    wifi_stop_sta();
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
    S5WifiUiCtx *w = wctx_acquire();
    if (!w || (!w->wifi_en && !w->sta_want && !w->scan_active)) {
        if (w) wctx_release();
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
        wctx_release();
        return;
    }
    S5NetStaInfo si;
    (void)s5_net_get_sta_info(&si);
    if (w->scan_active || si.sta_state == S5_NET_STA_SCANNING) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.scanning", lang));
    } else if (si.sta_state == S5_NET_STA_CONNECTED) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_conn", lang));
        const char *name = si.sta_ssid[0] ? si.sta_ssid : w->target_ssid;
        if (name[0]) { w_append_str(buf, &pos, cap, " "); w_append_str(buf, &pos, cap, name); }
    } else if (si.sta_state == S5_NET_STA_DHCP) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_dhcp", lang));
    } else if (si.sta_state == S5_NET_STA_CONNECTING || w->pending_op == WIFI_PEND_CONNECT) {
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
    wctx_release();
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
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    w->osk_mode = 2u;
    S5UiOskSpec osk;
    w_zero(&osk, (uint32_t)sizeof(osk));
    osk.title     = "CORE.net.enter_ssid";
    osk.max_len   = 31u;
    osk.min_len   = 1u;
    osk.on_result = wifi_on_osk_result;
    (void)s5_ui_show_osk(&osk);
    wctx_release();
}

static int ui_scan_slot_visible(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0;
    int vis = 1;
    if (idx >= w->scan.count || idx >= S5_WIFI_SCAN_UI_MAX || w->scan_labels[idx][0] == '\0') {
        vis = 0;
    } else {
        uint8_t forced = wifi_band_pref_to_ch_ctx(w);
        if (forced != 0u && w->scan.entries[idx].band != forced)
            vis = 0;
    }
    wctx_release();
    return vis;
}

static void ui_scan_slot_fmt_val(void *ctx, char *buf, uint32_t cap) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    uint32_t pos = 0u;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w || idx >= w->scan.count) {
        if (w) wctx_release();
        buf[0] = '\0';
        return;
    }
    const S5NetWifiScanEntry *e = &w->scan.entries[idx];
    if (wifi_find_profile_ctx(w, e->ssid) >= 0)
        w_append_str(buf, &pos, cap, "* ");
    w_append_str(buf, &pos, cap, (e->band == 5u) ? "5G " : "2.4G ");
    w_append_i32(buf, &pos, cap, (int32_t)e->rssi);
    w_append_str(buf, &pos, cap, "dBm");
    if (e->sec == S5_NET_WIFI_SEC_OPEN)
        w_append_str(buf, &pos, cap, " Open");
    wctx_release();
}

static void ui_scan_slot_action(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w || idx >= w->scan.count) {
        if (w) wctx_release();
        return;
    }
    const S5NetWifiScanEntry *e = &w->scan.entries[idx];
    if (!e->ssid[0]) { wctx_release(); return; }

    int saved_idx = wifi_find_profile_ctx(w, e->ssid);
    if (saved_idx >= 0) {
        wifi_begin_connect(w->store.items[saved_idx].ssid,
                           w->store.items[saved_idx].psk, e->band, 1);
        wctx_release();
        return;
    }
    if (e->sec == S5_NET_WIFI_SEC_OPEN) {
        (void)s5_wifi_ui_save_profile(e->ssid, "", S5_NET_WIFI_SEC_OPEN);
        wifi_begin_connect(e->ssid, "", e->band, 1);
        wctx_release();
        return;
    }
    w_strcpy(w->target_ssid, e->ssid, sizeof(w->target_ssid));
    w->target_sec  = e->sec;
    w->target_band = e->band;
    w->osk_mode    = 1u;
    S5UiOskSpec osk;
    w_zero(&osk, (uint32_t)sizeof(osk));
    osk.title     = "CORE.net.enter_pass";
    osk.max_len   = 63u;
    osk.min_len   = 8u;
    osk.on_result = wifi_on_osk_result;
    (void)s5_ui_show_osk(&osk);
    wctx_release();
}

static int ui_no_saved_visible(void *ctx) {
    (void)ctx;
    return (s5_wifi_ui_saved_count() == 0u) ? 1 : 0;
}

static int ui_saved_slot_visible(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return 0;
    int vis = (idx < S5_WIFI_MAX_SAVED &&
               w->store.items[idx].used &&
               w->saved_labels[idx][0] != '\0') ? 1 : 0;
    wctx_release();
    return vis;
}

static void ui_saved_slot_fmt_val(void *ctx, char *buf, uint32_t cap) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    uint32_t pos = 0u;
    uint8_t lang = s5_ui_get_lang();
    S5WifiUiCtx *w = wctx_acquire();
    if (!w || idx >= S5_WIFI_MAX_SAVED || !w->store.items[idx].used) {
        if (w) wctx_release();
        buf[0] = '\0';
        return;
    }
    const S5WifiProfile *pr = &w->store.items[idx];
    S5NetStaInfo si;
    if (s5_net_get_sta_info(&si) == S5_NET_OK &&
        si.sta_state == S5_NET_STA_CONNECTED &&
        w_streq(si.sta_ssid, pr->ssid)) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_conn", lang));
        wctx_release();
        return;
    }
    w_append_str(buf, &pos, cap, pr->psk[0] ? "WPA2" : s5_ui_tr_lang("CORE.net.sec_open", lang));
    wctx_release();
}

static void ui_saved_slot_action(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w || idx >= S5_WIFI_MAX_SAVED || !w->store.items[idx].used) {
        if (w) wctx_release();
        return;
    }
    w->selected_saved = (uint8_t)idx;
    S5UiDialogSpec dlg;
    w_zero(&dlg, (uint32_t)sizeof(dlg));
    dlg.title       = w->store.items[idx].ssid;
    dlg.message     = "CORE.net.saved_act_msg";
    dlg.btn_left    = "CORE.net.manage";
    dlg.btn_right   = "CORE.net.connect_now";
    dlg.default_btn = 1u;
    dlg.on_result   = wifi_saved_action_dlg_cb;
    (void)s5_ui_show_dialog(&dlg);
    wctx_release();
}

/* ========================= LIFECYCLE & POLL TICK ========================= */

static S5WifiUiCtx *wifi_ensure_ctx(void) {
    if (__atomic_load_n(&s_wifi_shutting_down, __ATOMIC_ACQUIRE) != 0u) return 0;
    S5WifiUiCtx *cur = __atomic_load_n(&s_wctx, __ATOMIC_ACQUIRE);
    if (cur) return cur;

    s5_mutex_lock(&s_wifi_lock);
    if (__atomic_load_n(&s_wifi_shutting_down, __ATOMIC_ACQUIRE) != 0u) {
        s5_mutex_unlock(&s_wifi_lock);
        return 0;
    }
    cur = __atomic_load_n(&s_wctx, __ATOMIC_ACQUIRE);
    if (cur) {
        s5_mutex_unlock(&s_wifi_lock);
        return cur;
    }
    S5WifiUiCtx *p = (S5WifiUiCtx *)s5_heap_alloc((uint32_t)sizeof(S5WifiUiCtx), 64u);
#ifdef S5_HOST_TEST
    if (p) {
        s_wctx_on_heap = 1u;
    } else {
        p = &s_wctx_host_fallback;
        s_wctx_on_heap = 0u;
    }
#else
    if (!p) {
        s5_mutex_unlock(&s_wifi_lock);
        return 0;
    }
#endif
    w_zero(p, (uint32_t)sizeof(*p));
    p->kv        = S5_KV_INVALID_HANDLE;
    p->bench_lid = -1;
    p->bench_cid = -1;
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) p->scan_handles[i]  = S5_UI_INVALID_HANDLE;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i)   p->saved_handles[i] = S5_UI_INVALID_HANDLE;
    wifi_kv_load_ctx(p);
    p->inited    = 1u;
    wifi_dmb();
    __atomic_store_n(&s_wctx, p, __ATOMIC_RELEASE);
    s5_mutex_unlock(&s_wifi_lock);
    s5_net_set_wifi_scan_cb(on_wifi_scan_res, 0);
    return p;
}

static void wifi_sync_scan_ui_items_ctx(S5WifiUiCtx *w) {
    if (!w || s_l2_wifi_pg < 0) return;
    uint32_t vis = w->scan.count;
    if (vis > S5_WIFI_SCAN_UI_MAX) vis = S5_WIFI_SCAN_UI_MAX;
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) {
        if (i < vis && w->scan_labels[i][0]) {
            if (w->scan_handles[i] < 0) {
                S5UiItemSpec it;
                w_zero(&it, (uint32_t)sizeof(it));
                it.plugin_fourcc = S5_WIFI_FOURCC;
                it.item_id       = (uint16_t)(0x100u + i);
                it.kind          = S5_UI_ACTION;
                it.label         = w->scan_labels[i];
                it.ctx           = (void *)(uintptr_t)i;
                it.is_visible    = ui_scan_slot_visible;
                it.format_val    = ui_scan_slot_fmt_val;
                it.on_action     = ui_scan_slot_action;
                w->scan_handles[i] = s5_ui_register_item(s_l2_wifi_pg, &it);
            }
        } else if (w->scan_handles[i] >= 0) {
            (void)s5_ui_unregister_item(w->scan_handles[i]);
            w->scan_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
}

static void wifi_sync_saved_ui_items_ctx(S5WifiUiCtx *w) {
    if (!w || s_l2_saved_pg < 0) return;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (w->store.items[i].used && w->saved_labels[i][0]) {
            if (w->saved_handles[i] < 0) {
                S5UiItemSpec it;
                w_zero(&it, (uint32_t)sizeof(it));
                it.plugin_fourcc = S5_WIFI_FOURCC;
                it.item_id       = (uint16_t)(0x210u + i);
                it.kind          = S5_UI_ACTION;
                it.flags         = S5_UI_FLAG_LIVE;
                it.refresh_ms    = 500u;
                it.label         = w->saved_labels[i];
                it.ctx           = (void *)(uintptr_t)i;
                it.is_visible    = ui_saved_slot_visible;
                it.format_val    = ui_saved_slot_fmt_val;
                it.on_action     = ui_saved_slot_action;
                w->saved_handles[i] = s5_ui_register_item(s_l2_saved_pg, &it);
            }
        } else if (w->saved_handles[i] >= 0) {
            (void)s5_ui_unregister_item(w->saved_handles[i]);
            w->saved_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
}

static void ui_fmt_auth_key(void *ctx, char *out, uint32_t cap) {
    (void)ctx;
    if (!out || cap == 0u) return;
    if (cap < S5_AUTH_KEY_LEN + 1u) {
        out[0] = '\0';
        return;
    }
    s5_auth_get_key(out);
}

static void wifi_reset_auth_dlg_cb(void *ctx, int32_t btn) {
    (void)ctx;
    if (btn != 1) return;
    int rc = s5_auth_rotate_epoch(0);
    s5_ui_toast((rc == S5_AUTH_OK) ? "CORE.net.auth_rst_ok" : "CORE.list.save_fail", 3000u);
    w_invalidate_if_open();
}

static void ui_action_reset_auth_key(void *ctx) {
    (void)ctx;
    S5UiDialogSpec dlg;
    w_zero(&dlg, (uint32_t)sizeof(dlg));
    dlg.title       = "CORE.net.auth_rst";
    dlg.message     = "CORE.net.auth_rst";
    dlg.btn_left    = "CORE.cancel";
    dlg.btn_right   = "CORE.ok";
    dlg.default_btn = 0u;
    dlg.on_result   = wifi_reset_auth_dlg_cb;
    (void)s5_ui_show_dialog(&dlg);
}

void s5_wifi_ui_init(void) {
    __atomic_store_n(&s_wifi_shutting_down, 0u, __ATOMIC_RELEASE);
    /* Zero-heap-when-unused: only allocate S5WifiUiCtx on boot if saved Wi-Fi KV entries exist */
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    int has_kv = 0;
    if (kv != S5_KV_INVALID_HANDLE) {
        if (s5_kv_exists(kv, S5_WIFI_KV_PROFILES, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_AUTO, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_PERF, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_BAND, 0, 0) == S5_KV_OK)
            has_kv = 1;
    }
    if (!has_kv) return;
    if (!wifi_ensure_ctx()) return;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) return;
    if (w->auto_connect && wifi_saved_count_ctx(w) > 0u)
        w->boot_auto_pending = 1u;
    wctx_release();
}

void s5_wifi_ui_register_ui(void) {
    s_l2_wifi_pg  = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg = S5_UI_INVALID_HANDLE;
    s5_wifi_ui_init();

    S5UiHandle l1_net = s5_ui_add_l1_tab("CORE.net.tab", S5_UI_FOURCC_SYS_NET);
    if (l1_net < 0) return;

    /* L2 Tab 1: Wi-Fi Connection & Scan (static items; scanned AP rows added dynamically!) */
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
        S5WifiUiCtx *w = wctx_acquire();
        if (w) {
            wifi_sync_saved_ui_items_ctx(w);
            wctx_release();
        }
    }

    /* L2 Tab 3: Security (Hardware Pairing Key & Epoch Rotation) */
    S5UiHandle l2_sec = s5_ui_add_l2_tab(l1_net, "CORE.net.sec_tab");
    if (l2_sec >= 0) {
        S5UiItemSpec it;
        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 9u; it.kind = S5_UI_INFO; it.flags = S5_UI_FLAG_LIVE;
        it.label = "CORE.net.auth_key"; it.refresh_ms = 1000u; it.format_val = ui_fmt_auth_key;
        (void)s5_ui_register_item(l2_sec, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 10u; it.kind = S5_UI_ACTION;
        it.label = "CORE.net.auth_rst"; it.on_action = ui_action_reset_auth_key;
        (void)s5_ui_register_item(l2_sec, &it);
    }

    /* Note: Built-in Throughput Benchmark server (:2224) is retained in the backend
     * and controlled via SSH (`bench on|off|status` / `wifi_bench.py --ssh-auto`),
     * intentionally hidden from the user-facing camera menu. */

    /* L2 Tab 4: Wireless Debug SSH (S5Wire v2.0, default OFF -> strict 0 overhead) */
    s5_ssh_core_register_ui(l1_net);
}

void s5_wifi_ui_on_poll_tick(uint32_t elapsed_ms) {
    s5_ssh_core_on_poll_tick(elapsed_ms);
    if (__sync_lock_test_and_set(&s_wifi_poll_busy, 1u) != 0u) return;
    S5WifiUiCtx *w = wctx_acquire();
    if (!w) {
        __sync_lock_release(&s_wifi_poll_busy);
        return;
    }

    int do_def_rel = 0;
    s5_mutex_lock(&s_wifi_lock);
    if (w->deferred_release) {
        w->deferred_release = 0u;
        do_def_rel = 1;
    }
    s5_mutex_unlock(&s_wifi_lock);
    if (do_def_rel)
        wifi_release_net_if_unused_ctx(w);

    /* 1. Deferred boot auto-connect (zero impact on boot critical path) */
    int do_boot_scan = 0;
    s5_mutex_lock(&s_wifi_lock);
    if (w->boot_auto_pending) {
        w->boot_elapsed_ms += elapsed_ms;
        if (w->boot_elapsed_ms >= S5_WIFI_AUTO_DELAY_MS) {
            w->boot_auto_pending = 0u;
            if (w->auto_connect && !w->sta_want && wifi_saved_count_ctx(w) > 0u)
                do_boot_scan = 1;
        }
    }
    s5_mutex_unlock(&s_wifi_lock);
    if (do_boot_scan)
        wifi_begin_scan(1, 0);

    s5_mutex_lock(&s_wifi_lock);
    int held = (w->net_held != 0u) ? 1 : 0;
    s5_mutex_unlock(&s_wifi_lock);
    if (!held) {
        wctx_release();
        __sync_lock_release(&s_wifi_poll_busy);
        return;
    }

    /* 1b. Re-sync local state if s5_net auto-tripped no_daemon fuse on non-NET base FW */
    if (!s5_net_is_enabled()) {
        s5_mutex_lock(&s_wifi_lock);
        w->net_held             = 0u;
        w->wifi_en              = 0u;
        w->sta_want             = 0u;
        w->scan_active          = 0u;
        w->auto_scan_connecting = 0u;
        w->pending_op           = WIFI_PEND_NONE;
        w->deferred_release     = 0u;
        w->bench_en             = 0u;
        w->bench_lid            = -1;
        w->bench_phys_inflight  = 0u;
        w->sta_wait_transition  = 0u;
        w->sta_wait_need_leave  = 0u;
        w_zero_secure(w->target_psk, (uint32_t)sizeof(w->target_psk));
        bench_reset_conn_locked(w);
        s5_mutex_unlock(&s_wifi_lock);
        w_invalidate_if_open();
        wctx_release();
        __sync_lock_release(&s_wifi_poll_busy);
        return;
    }

    /* 2. Dispatch queued STA/Scan request once CPU3 s5netd is ready */
    uint8_t pend_op;
    s5_mutex_lock(&s_wifi_lock);
    pend_op = w->pending_op;
    s5_mutex_unlock(&s_wifi_lock);
    if (pend_op != WIFI_PEND_NONE) {
        S5NetStatus st;
        if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
            uint8_t op = WIFI_PEND_NONE;
            s5_mutex_lock(&s_wifi_lock);
            op = w->pending_op;
            w->pending_op = WIFI_PEND_NONE;
            s5_mutex_unlock(&s_wifi_lock);
            if (op == WIFI_PEND_SCAN) {
                int rc = wifi_dispatch_scan_ctx(w);
                if (rc != S5_NET_OK) {
                    s5_mutex_lock(&s_wifi_lock);
                    w->scan_active = 0u;
                    w->auto_scan_connecting = 0u;
                    if (!w->sta_want) w->wifi_en = 0u;
                    s5_mutex_unlock(&s_wifi_lock);
                    wifi_release_net_if_unused_ctx(w);
                    w_invalidate_if_open();
                }
            } else if (op == WIFI_PEND_CONNECT) {
                int rc = wifi_dispatch_sta_connect_ctx(w);
                if (rc != S5_NET_OK) {
                    s5_mutex_lock(&s_wifi_lock);
                    w->sta_want            = 0u;
                    w->wifi_en             = 0u;
                    w->sta_wait_transition = 0u;
                    w->sta_wait_need_leave = 0u;
                    w->last_sta_state      = S5_NET_STA_IDLE;
                    w_zero_secure(w->target_psk, (uint32_t)sizeof(w->target_psk));
                    s5_mutex_unlock(&s_wifi_lock);
                    wifi_release_net_if_unused_ctx(w);
                    s5_ui_toast(rc == S5_NET_ERR_BUSY ? "CORE.net.busy" : "CORE.net.err_fail", 1800u);
                    w_invalidate_if_open();
                } else {
                    s5_mutex_lock(&s_wifi_lock);
                    w->sta_wait_deadline_ms = s5_sys_tick_ms() + 2000u;
                    s5_mutex_unlock(&s_wifi_lock);
                }
            }
        }
    }

    /* 3. Observe STA state transitions for toasts & profile recency update */
    if (w->sta_want) {
        S5NetStaInfo si;
        if (s5_net_get_sta_info(&si) == S5_NET_OK) {
            if (w->sta_wait_transition) {
                /* Wait until CPU3 acknowledges the new connect command (enters CONNECTING/DHCP)
                 * or reports CONNECTED on a newly targeted SSID & band (not stale prior CONNECTED).
                 * Bounded by a 2s deadline so fast <50ms immediate failures still emit their toast. */
                int same_target = (si.sta_ssid[0] && w_streq(si.sta_ssid, w->target_ssid) &&
                                   (w->target_band == 0u || si.sta_band == w->target_band));
                int timed_out   = ((int32_t)(s5_sys_tick_ms() - w->sta_wait_deadline_ms) >= 0) ? 1 : 0;
                if (si.sta_state == S5_NET_STA_CONNECTING || si.sta_state == S5_NET_STA_DHCP ||
                    (!w->sta_wait_need_leave && si.sta_state == S5_NET_STA_CONNECTED && same_target) ||
                    (timed_out && si.sta_state == S5_NET_STA_FAILED)) {
                    w->sta_wait_transition = 0u;
                    w->sta_wait_need_leave = 0u;
                } else {
                    wctx_release();
                    __sync_lock_release(&s_wifi_poll_busy);
                    return;
                }
            }
            if (si.sta_state != w->last_sta_state) {
                uint8_t prev = w->last_sta_state;
                w->last_sta_state = si.sta_state;
                if (si.sta_state == S5_NET_STA_CONNECTED && prev != S5_NET_STA_CONNECTED) {
                    int pidx = wifi_find_profile_ctx(w, si.sta_ssid[0] ? si.sta_ssid : w->target_ssid);
                    if (pidx >= 0) {
                        w->store.items[pidx].last_ok_seq = ++w->store.seq;
                        wifi_kv_save_profiles_ctx(w, 0);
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
    wctx_release();
    __sync_lock_release(&s_wifi_poll_busy);
}

void s5_wifi_ui_shutdown(void) {
    __atomic_store_n(&s_wifi_shutting_down, 1u, __ATOMIC_RELEASE);
    wifi_dmb();
    s5_ssh_core_shutdown();
    s5_net_set_wifi_scan_cb(0, 0);
    s_l2_wifi_pg  = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg = S5_UI_INVALID_HANDLE;

    s5_mutex_lock(&s_wifi_lock);
    S5WifiUiCtx *p = __atomic_exchange_n(&s_wctx, (S5WifiUiCtx *)0, __ATOMIC_ACQ_REL);
    s5_mutex_unlock(&s_wifi_lock);
    wifi_dmb();
    if (!p) return;

    /* Drain any in-flight poll_tick / scan / bench callbacks on other cores BEFORE wiping or freeing p */
    for (uint32_t waited = 0u; waited < 500u; waited += 2u) {
        if (__atomic_load_n(&s_wctx_users, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&s_wifi_poll_busy, __ATOMIC_ACQUIRE) == 0u)
            break;
        s5_yield_ms(2u);
    }

    /* Detach dynamic UI items pointing into p->scan_labels / saved_labels BEFORE freeing */
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) {
        if (p->scan_handles[i] >= 0) {
            (void)s5_ui_unregister_item(p->scan_handles[i]);
            p->scan_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (p->saved_handles[i] >= 0) {
            (void)s5_ui_unregister_item(p->saved_handles[i]);
            p->saved_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
    if (p->bench_lid >= 0) { (void)s5_net_tcp_unlisten(p->bench_lid); p->bench_lid = -1; }
    if (p->bench_cid >= 0) { (void)s5_net_tcp_close(p->bench_cid);    p->bench_cid = -1; }
    p->bench_en = 0u;
    if (p->wifi_en || p->sta_want || p->net_held) wifi_stop_sta_ctx(p);

    /* Final drain in case bench_on_event ran during unlisten/close above */
    for (uint32_t waited = 0u; waited < 200u; waited += 2u) {
        if (__atomic_load_n(&s_wctx_users, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&s_wifi_poll_busy, __ATOMIC_ACQUIRE) == 0u)
            break;
        s5_yield_ms(2u);
    }
    if (__atomic_load_n(&s_wctx_users, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&s_wifi_poll_busy, __ATOMIC_ACQUIRE) != 0u) {
        /* Still referenced by a stuck task: refuse to free/wipe to avoid UAF Data Abort */
        return;
    }

    /* Only force-free in-flight SEND_PHYS buffers once CPU3 s5netd is stopped (!s5_net_is_enabled);
     * if another plugin still holds s5_net active, leave them pinned until s5_heap_shutdown(). */
    if (!s5_net_is_enabled())
        p->bench_phys_inflight = 0u;
    bench_free_phys_if_idle_locked(p);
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
    __atomic_store_n(&s_wifi_shutting_down, 1u, __ATOMIC_RELEASE);
    wifi_dmb();
    s5_ssh_core_shutdown_poweroff();
    s5_net_set_wifi_scan_cb(0, 0);
    s_l2_wifi_pg  = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg = S5_UI_INVALID_HANDLE;
    S5WifiUiCtx *p = __atomic_exchange_n(&s_wctx, (S5WifiUiCtx *)0, __ATOMIC_ACQ_REL);
    if (p) {
        volatile uint8_t *zp = (volatile uint8_t *)p->target_psk;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(p->target_psk); ++i) zp[i] = 0u;
        volatile uint8_t *zs = (volatile uint8_t *)&p->store;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(p->store); ++i) zs[i] = 0u;
    }
#ifdef S5_HOST_TEST
    s_wctx_on_heap = 0u;
#endif
}
