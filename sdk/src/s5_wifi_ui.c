/* Luminol Core SDK — Built-in Network Menu & Wi-Fi STA Manager
 *
 * Design invariants:
 *   - Core .bss footprint: minimal pointers (runtime context allocated lazily on s5_heap).
 *   - Strict zero overhead when Wi-Fi is OFF.
 *   - Persists saved Wi-Fi profiles (up to 8) & auto-connect preference in Core KV
 *     ("__core__" namespace: "wifi.profiles" blob + "wifi.auto" i32).
 *   - Uses shared Core Virtual Keyboard (s5_ui_show_osk) for in-camera SSID & password entry.
 */
#include "s5_wifi_ui.h"
#include "s5_ui_abi.h"
#include "s5_kv_abi.h"
#include "s5_heap_abi.h"
#include "s5_net_abi.h"
#include "s5_sched_abi.h"
#include "s5_sdk.h"
#include "s5_sync.h"
#include "common/s5_bits.h"

#define S5_WIFI_FOURCC       0x57494649u /* "WIFI" */
#define S5_UI_FOURCC_SYS_NET 0x53595335u /* "5SYS": built-in Core L1 tab ordering */
#define S5_WIFI_PROF_MAGIC   0x57463153u /* "S1FW" */
#define S5_WIFI_KV_PROFILES  "wifi.profiles"
#define S5_WIFI_KV_AUTO      "wifi.auto"
#define S5_WIFI_AUTO_DELAY_MS 1500u
#define S5_WIFI_SCAN_TIMEOUT_MS 15000u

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
    uint8_t  kv_flush_pend;

    uint32_t boot_elapsed_ms;
    uint32_t last_tick_hw_ms;
    uint32_t scan_elapsed_ms;
    uint32_t sta_takeover_rem_ms;
    char     target_ssid[32];
    char     target_psk[64];
} S5WifiUiCtx;

static S5WifiUiCtx *s_wctx            = 0;
static S5UiHandle   s_l2_wifi_pg      = S5_UI_INVALID_HANDLE;
static S5UiHandle   s_l2_nearby_pg    = S5_UI_INVALID_HANDLE;
static S5UiHandle   s_l2_saved_pg     = S5_UI_INVALID_HANDLE;
static S5TryLock    s_wifi_tick_lock  = S5_TRYLOCK_INIT;
static S5TaskMutex  s_wifi_ctx_lock   = S5_TASK_MUTEX_INIT;
static volatile uint8_t s_wifi_shutting_down = 0u;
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

static void w_invalidate_if_open(void) {
    if (s5_ui_is_open()) s5_ui_invalidate();
}

/* ========================= KV PROFILE STORAGE ========================= */

static void wifi_refresh_saved_labels_ctx(S5WifiUiCtx *w) {
    if (!w) return;
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (w->store.items[i].used && w->store.items[i].ssid[0]) {
            w_strcpy(w->saved_labels[cnt], w->store.items[i].ssid,
                     sizeof(w->saved_labels[cnt]));
            cnt++;
        }
    }
    for (; cnt < S5_WIFI_MAX_SAVED; ++cnt)
        w->saved_labels[cnt][0] = '\0';
}

static void wifi_refresh_saved_labels(void) {
    wifi_refresh_saved_labels_ctx(s_wctx);
}

static void wifi_kv_load_ctx(S5WifiUiCtx *w) {
    if (!w) return;
    w->kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    w_zero(&w->store, (uint32_t)sizeof(w->store));
    w->store.magic = S5_WIFI_PROF_MAGIC;
    w->auto_connect = 0u;

    if (w->kv != S5_KV_INVALID_HANDLE) {
        uint32_t got = 0u;
        if (s5_kv_get_blob(w->kv, S5_WIFI_KV_PROFILES, &w->store,
                           (uint32_t)sizeof(w->store), &got) == S5_KV_OK &&
            got == (uint32_t)sizeof(w->store) &&
            w->store.magic == S5_WIFI_PROF_MAGIC) {
            /* Force NUL termination and compact sparse slots so items[i] aligns 1:1 with saved_labels[i] */
            uint32_t dst = 0u;
            for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
                w->store.items[i].ssid[31] = '\0';
                w->store.items[i].psk[63]  = '\0';
                if (w->store.items[i].used && w->store.items[i].ssid[0]) {
                    if (dst != i) w->store.items[dst] = w->store.items[i];
                    dst++;
                }
            }
            for (; dst < S5_WIFI_MAX_SAVED; ++dst)
                w_zero(&w->store.items[dst], (uint32_t)sizeof(S5WifiProfile));
        } else {
            w_zero(&w->store, (uint32_t)sizeof(w->store));
            w->store.magic = S5_WIFI_PROF_MAGIC;
        }
        int32_t ac = 0;
        if (s5_kv_get_i32(w->kv, S5_WIFI_KV_AUTO, &ac) == S5_KV_OK)
            w->auto_connect = ac ? 1u : 0u;
    }
    wifi_refresh_saved_labels_ctx(w);
}

#ifndef S5_HOST_TEST
static void wifi_deferred_kv_flush_job(void *ctx) {
    (void)ctx;
    if (!s_wctx || s_wifi_shutting_down) return;
    s_wctx->kv_flush_pend = 0u;
    if (s5_kv_flush() != S5_KV_OK) {
        s5_ui_mark_cfg_dirty();
    } else if (g_kv_state.dirty == 0u && g_ui_state.cfg_status == S5_UI_CFG_DIRTY) {
        g_ui_state.cfg_status = S5_UI_CFG_SAVED;
        w_invalidate_if_open();
    }
}
#endif

static int wifi_kv_save_profiles(int flush_now) {
    if (!s_wctx || s_wctx->kv == S5_KV_INVALID_HANDLE) return -1;
    s_wctx->store.magic = S5_WIFI_PROF_MAGIC;
    int rc = s5_kv_set_blob(s_wctx->kv, S5_WIFI_KV_PROFILES, &s_wctx->store,
                            (uint32_t)sizeof(s_wctx->store));
    if (rc != S5_KV_OK) {
        s5_ui_mark_cfg_dirty();
        return -1;
    }
    if (flush_now) {
#ifdef S5_HOST_TEST
        if (s5_kv_flush() != S5_KV_OK) {
            s5_ui_mark_cfg_dirty();
            return -1;
        }
        return 0;
#else
        /* Defer 48 KiB KV SD write onto uiTSK cooperative scheduler so key/OSK callbacks
         * return in <1 ms; mark dirty as fallback so menu-close / pre-power-off always flushes. */
        s5_ui_mark_cfg_dirty();
        if (!s_wctx->kv_flush_pend) {
            s_wctx->kv_flush_pend = 1u;
            if (s5_sched_post_deferred(0u, S5_SCHED_PRIO_LOW, wifi_deferred_kv_flush_job, 0) != S5_OK)
                s_wctx->kv_flush_pend = 0u;
        }
        return 0;
#endif
    }
    s5_ui_mark_cfg_dirty();
    return 0;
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
    w_zero(pr, (uint32_t)sizeof(*pr));
    pr->used = 1u;
    pr->sec  = sec;
    pr->last_ok_seq = ++s_wctx->store.seq;
    w_strcpy(pr->ssid, ssid, sizeof(pr->ssid));
    w_strcpy(pr->psk, psk ? psk : "", sizeof(pr->psk));
    wifi_refresh_saved_labels();
    wifi_sync_saved_ui_items();
    if (wifi_kv_save_profiles(1) != 0)
        return -1;
    return idx;
}

int s5_wifi_ui_delete_profile(const char *ssid) {
    int idx = s5_wifi_ui_find_profile(ssid);
    if (idx < 0) return -1;
    /* Compact remaining entries so saved_labels indices match store indices */
    for (uint32_t i = (uint32_t)idx; i + 1u < S5_WIFI_MAX_SAVED; ++i)
        s_wctx->store.items[i] = s_wctx->store.items[i + 1u];
    w_zero(&s_wctx->store.items[S5_WIFI_MAX_SAVED - 1u], (uint32_t)sizeof(S5WifiProfile));
    wifi_refresh_saved_labels();
    wifi_sync_saved_ui_items();
    return wifi_kv_save_profiles(1);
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

/* ========================= NET BRIDGE & STA ACTIONS ========================= */

static int wifi_is_ap_active(void) {
    S5NetApInfo ai;
    if (s5_net_get_ap_info(&ai) == S5_NET_OK && (ai.ap_state == 1u || ai.ap_state == 2u))
        return 1;
    S5NetStatus st;
    if (s5_net_get_status(&st) == S5_NET_OK && st.wifi_up && w_streq(st.if_name, "ap0"))
        return 1;
    return 0;
}

static int wifi_ensure_net_held(int interactive) {
    if (!s_wctx) return S5_NET_ERR_INVAL;
    if (__sync_lock_test_and_set(&s_wctx->net_held, 1u) != 0u)
        return S5_NET_OK;
    int rc = s5_net_set_enabled(1);
    if (rc != S5_NET_OK) {
        s_wctx->net_held = 0u;
        s5_dmb_sy();
        if (interactive) {
            if (rc == S5_NET_ERR_NO_DAEMON)
                s5_ui_toast("CORE.net.need_base", 2200u);
            else if (rc == S5_NET_ERR_BUSY)
                s5_ui_toast("CORE.net.net_busy", 1800u);
            else
                s5_ui_toast("CORE.net.err_fail", 1600u);
        }
        return rc;
    }
    return S5_NET_OK;
}

static void wifi_release_net_if_unused(void) {
    S5WifiUiCtx *w = s_wctx;
    if (!w) return;
    if (!w->wifi_en && !w->sta_want && !w->scan_active) {
        if (__sync_lock_test_and_set(&w->net_held, 0u) != 0u)
            (void)s5_net_set_enabled(0);
    }
}

static int wifi_dispatch_sta_connect(void) {
    if (!s_wctx || !s_wctx->target_ssid[0]) return S5_NET_ERR_INVAL;
    S5NetWifiCtrlReq req;
    w_zero(&req, (uint32_t)sizeof(req));
    req.mode    = S5_NET_WIFI_MODE_STA;
    req.channel = s_wctx->target_band; /* 0=auto(prefer 5G), 2=2.4G, 5=5G */
    w_strcpy(req.ssid, s_wctx->target_ssid, sizeof(req.ssid));
    w_strcpy(req.psk,  s_wctx->target_psk,  sizeof(req.psk));
    return s5_net_wifi_ctrl(&req);
}

static int wifi_dispatch_scan(void) {
    S5NetWifiCtrlReq req;
    w_zero(&req, (uint32_t)sizeof(req));
    req.mode = S5_NET_WIFI_MODE_SCAN;
    return s5_net_wifi_ctrl(&req);
}

static void wifi_begin_connect(const char *ssid, const char *psk, uint8_t band, int interactive) {
    if (!s_wctx || s_wifi_shutting_down || !ssid || !ssid[0]) return;
    if (wifi_ensure_net_held(interactive) != S5_NET_OK) return;

    w_strcpy(s_wctx->target_ssid, ssid, sizeof(s_wctx->target_ssid));
    w_strcpy(s_wctx->target_psk,  psk ? psk : "", sizeof(s_wctx->target_psk));
    s_wctx->target_band          = (band == 5u || band == 2u) ? band : 0u;
    s_wctx->wifi_en              = 1u;
    s_wctx->sta_want             = 1u;
    s_wctx->scan_active          = 0u;
    s_wctx->scan_elapsed_ms      = 0u;
    s_wctx->auto_scan_connecting = 0u;
    s_wctx->last_sta_state       = S5_NET_STA_CONNECTING;
    /* If SoftAP currently owns Wi-Fi, allow up to 6 s for s5netd to tear down ap0
     * and clear hdr->ap_state without step 1c prematurely self-yielding STA! */
    s_wctx->sta_takeover_rem_ms  = wifi_is_ap_active() ? 6000u : 0u;

    S5NetStatus st;
    if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
        s_wctx->pending_op = WIFI_PEND_NONE;
        int rc = wifi_dispatch_sta_connect();
        if (rc != S5_NET_OK) {
            s_wctx->sta_want       = 0u;
            s_wctx->wifi_en        = 0u;
            s_wctx->last_sta_state = S5_NET_STA_IDLE;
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
    if (!s_wctx || s_wifi_shutting_down) return;
    /* Refuse scan up front when a plugin SoftAP (e.g. lumixlab ap0) owns Wi-Fi so we
     * never disrupt ap0, touch wifi_en/net_held, or race step 1c yield. */
    if (wifi_is_ap_active()) {
        if (interactive) s5_ui_toast("CORE.net.ap_busy", 1800u);
        if (!s_wctx->sta_want) s_wctx->wifi_en = 0u;
        wifi_release_net_if_unused();
        s5_ui_invalidate();
        return;
    }
    if (wifi_ensure_net_held(interactive) != S5_NET_OK) return;

    s_wctx->wifi_en              = 1u;
    s_wctx->scan_active          = 1u;
    s_wctx->scan_elapsed_ms      = 0u;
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
    s_wctx->scan.count           = 0u;
    s_wctx->auto_scan_connecting = 0u;
    s_wctx->pending_op           = WIFI_PEND_NONE;
    s_wctx->last_sta_state       = S5_NET_STA_IDLE;
    if (!s_wifi_shutting_down)
        wifi_sync_scan_ui_items();
    if (s_wctx->net_held && s5_net_is_enabled() && !wifi_is_ap_active()) {
        S5NetWifiCtrlReq req;
        w_zero(&req, (uint32_t)sizeof(req));
        req.mode = S5_NET_WIFI_MODE_STOP;
        (void)s5_net_wifi_ctrl(&req);
    }
    wifi_release_net_if_unused();
    s5_ui_invalidate();
}

/* Pick best saved profile matching scanned APs (prefer 5 GHz + strongest RSSI) */
static int wifi_pick_best_saved_from_scan(void) {
    if (!s_wctx) return -1;
    int best_pidx = -1;
    int32_t best_score = -10000;

    uint32_t sc = s_wctx->scan.count;
    if (sc > S5_NET_WIFI_SCAN_MAX) sc = S5_NET_WIFI_SCAN_MAX;
    for (uint32_t i = 0u; i < sc; ++i) {
        int pidx = s5_wifi_ui_find_profile(s_wctx->scan.entries[i].ssid);
        if (pidx >= 0) {
            int32_t score = (int32_t)s_wctx->scan.entries[i].rssi +
                            ((s_wctx->scan.entries[i].band == 5u) ? 15 : 0);
            if (score > best_score) {
                best_score = score;
                best_pidx  = pidx;
            }
        }
    }
    if (best_pidx >= 0) return best_pidx;

    /* Fallback: most recently connected saved profile (e.g. hidden SSID) */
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
    s_wctx->scan_active     = 0u;
    s_wctx->scan_elapsed_ms = 0u;

    /* Respect scan failure / busy (e.g. status=1 when lumixlab SoftAP owns ap0!):
     * NEVER fall back to MODE_STA and kill an active SoftAP! */
    if (res->status != 0u) {
        int was_auto = s_wctx->auto_scan_connecting ? 1 : 0;
        s_wctx->auto_scan_connecting = 0u;
        if (was_auto || !s_wctx->sta_want) {
            if (!s_wctx->sta_want) s_wctx->wifi_en = 0u;
            s_wctx->deferred_release = 1u;
        }
        if (!was_auto) {
            const char *tkey = "CORE.net.err_fail";
            if (res->status == 1u)
                tkey = wifi_is_ap_active() ? "CORE.net.ap_busy" : "CORE.net.busy";
            s5_ui_toast(tkey, 1800u);
        }
        w_invalidate_if_open();
        return;
    }

    s_wctx->scan = *res;
    if (s_wctx->scan.count > S5_NET_WIFI_SCAN_MAX)
        s_wctx->scan.count = S5_NET_WIFI_SCAN_MAX;
    for (uint32_t i = 0u; i < s_wctx->scan.count; ++i)
        s_wctx->scan.entries[i].ssid[32] = '\0';

    uint32_t vis = s_wctx->scan.count;
    if (vis > S5_WIFI_SCAN_UI_MAX) vis = S5_WIFI_SCAN_UI_MAX;
    for (uint32_t i = 0u; i < vis; ++i)
        w_strcpy(s_wctx->scan_labels[i], s_wctx->scan.entries[i].ssid, sizeof(s_wctx->scan_labels[i]));
    for (uint32_t i = vis; i < S5_WIFI_SCAN_UI_MAX; ++i)
        s_wctx->scan_labels[i][0] = '\0';
    wifi_sync_scan_ui_items();

    if (s_wctx->auto_scan_connecting) {
        s_wctx->auto_scan_connecting = 0u;
        int pidx = wifi_pick_best_saved_from_scan();
        if (pidx >= 0) {
            S5WifiProfile *pr = &s_wctx->store.items[pidx];
            wifi_begin_connect(pr->ssid, pr->psk, 0u, 0);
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
        wifi_begin_connect(s_wctx->target_ssid, text, 0u, 1);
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
        wifi_begin_connect(s_wctx->target_ssid, text, 0u, 1);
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
        (void)s5_wifi_ui_delete_profile(ssid_copy);
        s5_ui_toast("CORE.net.forgotten", 1400u);
        s5_ui_invalidate();
    } else if (btn == 1) {
        /* Edit password (do not pre-fill plaintext PSK on LCD) */
        w_strcpy(s_wctx->target_ssid, pr->ssid, sizeof(s_wctx->target_ssid));
        s_wctx->target_sec = pr->sec;
        s_wctx->osk_mode   = 4u;
        S5UiOskSpec osk;
        w_zero(&osk, (uint32_t)sizeof(osk));
        osk.title        = "CORE.net.enter_pass_opt";
        osk.initial_text = 0;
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
        /* Connect now (auto: prefer 5G, fallback 2.4G) */
        wifi_begin_connect(pr->ssid, pr->psk, 0u, 1);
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
        if (wifi_is_ap_active()) {
            s5_ui_toast("CORE.net.ap_busy", 1800u);
            s5_ui_invalidate();
            return S5_NET_ERR_BUSY;
        }
        int rc = wifi_ensure_net_held(1);
        if (rc != S5_NET_OK) return rc;
        s_wctx->wifi_en = 1u;
        if (s5_wifi_ui_saved_count() > 0u)
            wifi_begin_scan(1, 1);
        else
            wifi_begin_scan(0, 1);
        s5_ui_invalidate();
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
        if (wifi_is_ap_active()) {
            w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_ap", lang));
        } else if (st.wifi_up && st.ipv4_be != 0u) {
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
        if (si.sta_band == 5u || si.sta_band == 2u || si.sta_rssi < 0) {
            w_append_str(buf, &pos, cap, " (");
            if (si.sta_band == 5u) w_append_str(buf, &pos, cap, "5G");
            else if (si.sta_band == 2u) w_append_str(buf, &pos, cap, "2.4G");
            if (si.sta_rssi < 0) {
                if (si.sta_band) w_append_str(buf, &pos, cap, " ");
                w_append_i32(buf, &pos, cap, (int32_t)si.sta_rssi);
                w_append_str(buf, &pos, cap, "dBm");
            }
            w_append_str(buf, &pos, cap, ")");
        }
    }
}

static void ui_fmt_scan_btn(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    uint8_t lang = s5_ui_get_lang();
    if (wifi_is_ap_active()) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_ap", lang));
        return;
    }
    if (s_wctx && s_wctx->scan_active) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.scanning", lang));
        return;
    }
    if (s_wctx && s_wctx->scan.count > 0u) {
        w_append_u32(buf, &pos, cap, s_wctx->scan.count);
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.scan_cnt_suf", lang));
        return;
    }
    w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.press_scan", lang));
}

static int ui_no_nearby_visible(void *ctx) {
    (void)ctx;
    return (!s_wctx || s_wctx->scan.count == 0u) ? 1 : 0;
}

static void ui_fmt_no_nearby(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    uint8_t lang = s5_ui_get_lang();
    if (s_wctx && s_wctx->scan_active) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.scanning", lang));
        return;
    }
    buf[0] = '\0';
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
    return (s_wctx && idx < s_wctx->scan.count && idx < S5_WIFI_SCAN_UI_MAX &&
            s_wctx->scan_labels[idx][0] != '\0') ? 1 : 0;
}

static int32_t ui_scan_slot_is_conn(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    if (!s_wctx || idx >= s_wctx->scan.count) return 0;
    const S5NetWifiScanEntry *e = &s_wctx->scan.entries[idx];
    S5NetStaInfo si;
    if (s5_net_get_sta_info(&si) == S5_NET_OK &&
        si.sta_state == S5_NET_STA_CONNECTED &&
        w_streq(si.sta_ssid, e->ssid) &&
        (si.sta_band == 0u || si.sta_band == e->band))
        return 1;
    return 0;
}

static void ui_scan_slot_fmt_val(void *ctx, char *buf, uint32_t cap) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    uint32_t pos = 0u;
    uint8_t lang = s5_ui_get_lang();
    if (!s_wctx || idx >= s_wctx->scan.count) { buf[0] = '\0'; return; }
    const S5NetWifiScanEntry *e = &s_wctx->scan.entries[idx];
    const char *band_s = (e->band == 5u) ? "5G" : "2.4G";

    if (ui_scan_slot_is_conn(ctx)) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.st_conn", lang));
        w_append_str(buf, &pos, cap, " \xC2\xB7 ");
        w_append_str(buf, &pos, cap, band_s);
        return;
    }

    if (s5_wifi_ui_find_profile(e->ssid) >= 0) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.saved_tag", lang));
        w_append_str(buf, &pos, cap, " \xC2\xB7 ");
    } else if (e->sec == S5_NET_WIFI_SEC_OPEN) {
        w_append_str(buf, &pos, cap, s5_ui_tr_lang("CORE.net.sec_open", lang));
        w_append_str(buf, &pos, cap, " \xC2\xB7 ");
    }

    w_append_str(buf, &pos, cap, band_s);
    w_append_str(buf, &pos, cap, " \xC2\xB7 ");
    const char *sig_key = (e->rssi >= -60) ? "CORE.net.sig_strong"
                        : (e->rssi >= -75) ? "CORE.net.sig_good"
                                           : "CORE.net.sig_weak";
    w_append_str(buf, &pos, cap, s5_ui_tr_lang(sig_key, lang));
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

static int32_t ui_saved_slot_is_conn(void *ctx) {
    uint32_t idx = (uint32_t)(uintptr_t)ctx;
    if (!s_wctx || idx >= S5_WIFI_MAX_SAVED || !s_wctx->store.items[idx].used) return 0;
    S5NetStaInfo si;
    if (s5_net_get_sta_info(&si) == S5_NET_OK &&
        si.sta_state == S5_NET_STA_CONNECTED &&
        w_streq(si.sta_ssid, s_wctx->store.items[idx].ssid))
        return 1;
    return 0;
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
    const char *sec_lbl = s5_ui_tr_lang("CORE.net.sec_open", lang);
    if (pr->psk[0]) {
        if (pr->sec == S5_NET_WIFI_SEC_WPA3) sec_lbl = "WPA3";
        else if (pr->sec == S5_NET_WIFI_SEC_WEP) sec_lbl = "WEP";
        else sec_lbl = "WPA2";
    }
    w_append_str(buf, &pos, cap, sec_lbl);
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
    if (s_wifi_shutting_down) return 0;
    s5_mutex_lock(&s_wifi_ctx_lock);
    if (s_wctx || s_wifi_shutting_down) {
        S5WifiUiCtx *cur = s_wctx;
        s5_mutex_unlock(&s_wifi_ctx_lock);
        return cur;
    }
    S5WifiUiCtx *p = (S5WifiUiCtx *)s5_heap_alloc((uint32_t)sizeof(S5WifiUiCtx), 64u);
#ifdef S5_HOST_TEST
    uint8_t on_heap = 1u;
    if (!p) {
        p = &s_wctx_host_fallback;
        on_heap = 0u;
    }
#else
    if (!p) {
        s5_mutex_unlock(&s_wifi_ctx_lock);
        return 0;
    }
#endif
    /* Fully initialize local ctx BEFORE publishing s_wctx with a release barrier */
    w_zero(p, (uint32_t)sizeof(*p));
    p->kv        = S5_KV_INVALID_HANDLE;
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) p->scan_handles[i]  = S5_UI_INVALID_HANDLE;
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i)   p->saved_handles[i] = S5_UI_INVALID_HANDLE;
    wifi_kv_load_ctx(p);
    p->inited    = 1u;
    s5_dmb_sy();
#ifdef S5_HOST_TEST
    s_wctx_on_heap = on_heap;
#endif
    s_wctx = p;
    s5_dmb_sy();
    s5_net_set_wifi_scan_cb(on_wifi_scan_res, 0);
    s5_mutex_unlock(&s_wifi_ctx_lock);
    return p;
}

static void wifi_sync_scan_ui_items(void) {
    if (!s_wctx || s_l2_nearby_pg < 0) return;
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
                it.flags         = S5_UI_FLAG_LIVE | S5_UI_FLAG_HIGHLIGHT_ON;
                it.refresh_ms    = 500u;
                it.label         = s_wctx->scan_labels[i];
                it.ctx           = (void *)(uintptr_t)i;
                it.is_visible    = ui_scan_slot_visible;
                it.get_val       = ui_scan_slot_is_conn;
                it.format_val    = ui_scan_slot_fmt_val;
                it.on_action     = ui_scan_slot_action;
                s_wctx->scan_handles[i] = s5_ui_register_item(s_l2_nearby_pg, &it);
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
                it.flags         = S5_UI_FLAG_LIVE | S5_UI_FLAG_HIGHLIGHT_ON;
                it.refresh_ms    = 500u;
                it.label         = s_wctx->saved_labels[i];
                it.ctx           = (void *)(uintptr_t)i;
                it.is_visible    = ui_saved_slot_visible;
                it.get_val       = ui_saved_slot_is_conn;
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
    s_wifi_shutting_down  = 0u;
    s_wifi_tick_lock.busy = 0u;
    s5_mutex_init(&s_wifi_ctx_lock);
    /* Zero-heap-when-unused: only allocate S5WifiUiCtx on boot if saved Wi-Fi KV entries exist */
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    int has_kv = 0;
    if (kv != S5_KV_INVALID_HANDLE) {
        if (s5_kv_exists(kv, S5_WIFI_KV_PROFILES, 0, 0) == S5_KV_OK ||
            s5_kv_exists(kv, S5_WIFI_KV_AUTO, 0, 0) == S5_KV_OK)
            has_kv = 1;
    }
    if (!has_kv) return;
    if (!wifi_ensure_ctx()) return;
    if (s_wctx->auto_connect && s5_wifi_ui_saved_count() > 0u)
        s_wctx->boot_auto_pending = 1u;
}

void s5_wifi_ui_on_page_entered(int32_t page) {
    if (s_wifi_shutting_down || s_l2_nearby_pg < 0 || page != (int32_t)s_l2_nearby_pg)
        return;
    if (wifi_is_ap_active())
        return;
    if (!wifi_ensure_ctx())
        return;
    if (s_wctx->scan.count == 0u && !s_wctx->scan_active)
        wifi_begin_scan(0, 0);
}

void s5_wifi_ui_register_ui(void) {
    s_l2_wifi_pg   = S5_UI_INVALID_HANDLE;
    s_l2_nearby_pg = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg  = S5_UI_INVALID_HANDLE;
    s5_wifi_ui_init();

    S5UiHandle l1_net = s5_ui_add_l1_tab("CORE.net.tab", S5_UI_FOURCC_SYS_NET);
    if (l1_net < 0) return;

    /* L2 Tab 1: Wi-Fi Connection & Status (5 clean items, zero scrolling on 7-row LCD) */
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
        it.item_id = 6u; it.kind = S5_UI_ACTION;
        it.label = "CORE.net.add_manual"; it.on_action = ui_action_add_manual;
        (void)s5_ui_register_item(l2_wifi, &it);
    }

    /* L2 Tab 2: Nearby Networks (dedicated scan results page; auto-scans on entry) */
    S5UiHandle l2_nearby = s5_ui_add_l2_tab(l1_net, "CORE.net.nearby_tab");
    s_l2_nearby_pg = l2_nearby;
    if (l2_nearby >= 0) {
        S5UiItemSpec it;
        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 5u; it.kind = S5_UI_ACTION; it.flags = S5_UI_FLAG_LIVE;
        it.refresh_ms = 500u;
        it.label = "CORE.net.scan"; it.format_val = ui_fmt_scan_btn; it.on_action = ui_action_scan;
        (void)s5_ui_register_item(l2_nearby, &it);

        w_zero(&it, (uint32_t)sizeof(it));
        it.plugin_fourcc = S5_WIFI_FOURCC;
        it.item_id = 0x180u; it.kind = S5_UI_INFO; it.flags = S5_UI_FLAG_LIVE;
        it.refresh_ms = 500u;
        it.label = "CORE.net.no_nearby"; it.is_visible = ui_no_nearby_visible; it.format_val = ui_fmt_no_nearby;
        (void)s5_ui_register_item(l2_nearby, &it);
    }

    /* L2 Tab 3: Saved Networks (persisted in KV; saved rows added dynamically!) */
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
}

static void wifi_boot_auto_job(void *ctx) {
    (void)ctx;
    if (!s_wctx || !s_wctx->inited || s_wifi_shutting_down) return;
    if (wifi_is_ap_active()) return;
    if (s_wctx->auto_connect && !s_wctx->sta_want && s5_wifi_ui_saved_count() > 0u)
        wifi_begin_scan(1, 0);
}

void s5_wifi_ui_prepare_shutdown(void) {
    s_wifi_shutting_down = 1u;
    if (!s_wctx) return;
    s_wctx->boot_auto_pending    = 0u;
    s_wctx->auto_scan_connecting = 0u;
    s_wctx->pending_op           = WIFI_PEND_NONE;
    s_wctx->scan_active          = 0u;
    s_wctx->deferred_release     = 0u;
}

void s5_wifi_ui_on_poll_tick(uint32_t elapsed_ms) {
    if (!s_wctx || s_wifi_shutting_down) return;
    if (!s5_trylock_acquire(&s_wifi_tick_lock)) return;
    S5WifiUiCtx *w = s_wctx;
    if (!w || !w->inited || s_wifi_shutting_down) {
        s5_trylock_release(&s_wifi_tick_lock);
        return;
    }

    /* Compute single-source monotonic delta on real hardware so concurrent callers
     * (uiTSK heartbeat + phys-key poll) never double-count boot or scan timers. */
    uint32_t dt_ms = elapsed_ms;
    uint32_t hw_ms = s5_sys_tick_ms();
    if (hw_ms != 0u) {
        if (w->last_tick_hw_ms == 0u) {
            w->last_tick_hw_ms = hw_ms;
            dt_ms = (elapsed_ms > 0u) ? elapsed_ms : 1u;
        } else {
            uint32_t diff = hw_ms - w->last_tick_hw_ms;
            w->last_tick_hw_ms = hw_ms;
            dt_ms = (diff > 500u) ? 500u : diff;
        }
    }

    if (w->deferred_release) {
        w->deferred_release = 0u;
        wifi_release_net_if_unused();
    }

    /* 1. Deferred boot auto-connect (zero impact on boot critical path or key-poll stack) */
    if (w->boot_auto_pending) {
        w->boot_elapsed_ms += dt_ms;
        if (w->boot_elapsed_ms >= S5_WIFI_AUTO_DELAY_MS) {
            w->boot_auto_pending = 0u;
#ifdef S5_HOST_TEST
            wifi_boot_auto_job(0);
#else
            if (s5_sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, wifi_boot_auto_job, 0) != S5_OK)
                wifi_boot_auto_job(0);
#endif
        }
    }

    if (!w->net_held) {
        s5_trylock_release(&s_wifi_tick_lock);
        return;
    }

    /* 1a. Bounded scan timeout (prevents permanent "Scanning..." and net_held leak) */
    if (w->scan_active) {
        w->scan_elapsed_ms += dt_ms;
        if (w->scan_elapsed_ms >= S5_WIFI_SCAN_TIMEOUT_MS) {
            w->scan_active          = 0u;
            w->scan_elapsed_ms      = 0u;
            w->auto_scan_connecting = 0u;
            if (w->pending_op == WIFI_PEND_SCAN)
                w->pending_op = WIFI_PEND_NONE;
            if (!w->sta_want)
                w->wifi_en = 0u;
            wifi_release_net_if_unused();
            w_invalidate_if_open();
        }
    }

    /* 1b. Re-sync local state if s5_net auto-tripped no_daemon fuse on non-NET base FW */
    if (!s5_net_is_enabled()) {
        w->net_held             = 0u;
        w->wifi_en              = 0u;
        w->sta_want             = 0u;
        w->scan_active          = 0u;
        w->scan_elapsed_ms      = 0u;
        w->auto_scan_connecting = 0u;
        w->pending_op           = WIFI_PEND_NONE;
        w->deferred_release     = 0u;
        w_invalidate_if_open();
        s5_trylock_release(&s_wifi_tick_lock);
        return;
    }

    /* 1c. Yield STA cleanly if a plugin SoftAP (e.g. lumixlab ap0) took over Wi-Fi.
     * Respect sta_takeover_rem_ms grace window when Core STA is actively preempting AP. */
    if (w->sta_takeover_rem_ms > 0u) {
        if (!wifi_is_ap_active())
            w->sta_takeover_rem_ms = 0u;
        else if (dt_ms >= w->sta_takeover_rem_ms)
            w->sta_takeover_rem_ms = 0u;
        else
            w->sta_takeover_rem_ms -= dt_ms;
    }
    if (w->sta_takeover_rem_ms == 0u &&
        (w->wifi_en || w->sta_want || w->scan_active) && wifi_is_ap_active()) {
        w->wifi_en              = 0u;
        w->sta_want             = 0u;
        w->scan_active          = 0u;
        w->scan_elapsed_ms      = 0u;
        w->auto_scan_connecting = 0u;
        w->pending_op           = WIFI_PEND_NONE;
        w->last_sta_state       = S5_NET_STA_IDLE;
        wifi_release_net_if_unused();
        w_invalidate_if_open();
        s5_trylock_release(&s_wifi_tick_lock);
        return;
    }

    /* 2. Dispatch queued STA/Scan request once CPU3 s5netd is ready */
    if (w->pending_op != WIFI_PEND_NONE) {
        S5NetStatus st;
        if (s5_net_get_status(&st) == S5_NET_OK && st.linux_ready) {
            uint8_t op = w->pending_op;
            w->pending_op = WIFI_PEND_NONE;
            if (op == WIFI_PEND_SCAN) {
                int rc = wifi_dispatch_scan();
                if (rc != S5_NET_OK) {
                    w->scan_active          = 0u;
                    w->scan_elapsed_ms      = 0u;
                    w->auto_scan_connecting = 0u;
                    if (!w->sta_want) w->wifi_en = 0u;
                    wifi_release_net_if_unused();
                    w_invalidate_if_open();
                }
            } else if (op == WIFI_PEND_CONNECT) {
                int rc = wifi_dispatch_sta_connect();
                if (rc != S5_NET_OK) {
                    w->sta_want       = 0u;
                    w->wifi_en        = 0u;
                    w->last_sta_state = S5_NET_STA_IDLE;
                    wifi_release_net_if_unused();
                    s5_ui_toast(rc == S5_NET_ERR_BUSY ? "CORE.net.busy" : "CORE.net.err_fail", 1800u);
                    w_invalidate_if_open();
                }
            }
        }
    }

    /* 3. Observe STA state transitions for toasts & profile recency update */
    if (w->sta_want) {
        S5NetStaInfo si;
        if (s5_net_get_sta_info(&si) == S5_NET_OK && si.sta_state != w->last_sta_state) {
            uint8_t prev = w->last_sta_state;
            w->last_sta_state = si.sta_state;
            if (si.sta_state == S5_NET_STA_CONNECTED && prev != S5_NET_STA_CONNECTED) {
                int pidx = s5_wifi_ui_find_profile(si.sta_ssid[0] ? si.sta_ssid : w->target_ssid);
                if (pidx >= 0) {
                    w->store.items[pidx].last_ok_seq = ++w->store.seq;
                    (void)wifi_kv_save_profiles(0);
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
    s5_trylock_release(&s_wifi_tick_lock);
}

void s5_wifi_ui_shutdown(void) {
    s_wifi_shutting_down = 1u;
    s5_dmb_sy();
    s5_net_set_wifi_scan_cb(0, 0);
    s_l2_wifi_pg   = S5_UI_INVALID_HANDLE;
    s_l2_nearby_pg = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg  = S5_UI_INVALID_HANDLE;
    S5WifiUiCtx *p = s_wctx;
    if (!p) return;
    for (uint32_t i = 0u; i < S5_WIFI_SCAN_UI_MAX; ++i) {
        if (p->scan_handles[i] != S5_UI_INVALID_HANDLE) {
            (void)s5_ui_unregister_item(p->scan_handles[i]);
            p->scan_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
    for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i) {
        if (p->saved_handles[i] != S5_UI_INVALID_HANDLE) {
            (void)s5_ui_unregister_item(p->saved_handles[i]);
            p->saved_handles[i] = S5_UI_INVALID_HANDLE;
        }
    }
    if (p->wifi_en || p->sta_want || p->net_held) wifi_stop_sta();

    /* Drain any in-flight EGL frame, UI callback, or physical key-poll tick before
     * scrubbing and freeing S5WifiUiCtx; fail-closed (skip free) if quiesce times out. */
    int drained = 1;
#ifndef S5_HOST_TEST
    for (uint32_t wms = 0u;
         (s5_ui_is_rendering() || s5_ui_is_cb_active() || s_wifi_tick_lock.busy != 0u) && wms < 200u;
         wms += 2u) {
        s5_yield_ms(2u);
    }
    if (s5_ui_is_rendering() || s5_ui_is_cb_active() || s_wifi_tick_lock.busy != 0u)
        drained = 0;
#endif
    s_wctx = 0;
    s5_dmb_sy();
    if (!drained)
        return;

    /* Scrub saved PSKs from heap memory before freeing */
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
    /* Pure-RAM dram_sleep path: zero FS, zero mutex, zero heap_free; scrub PSKs in-place */
    s_wifi_shutting_down = 1u;
    s5_dmb_sy();
    s5_net_set_wifi_scan_cb(0, 0);
    s_l2_wifi_pg   = S5_UI_INVALID_HANDLE;
    s_l2_nearby_pg = S5_UI_INVALID_HANDLE;
    s_l2_saved_pg  = S5_UI_INVALID_HANDLE;
    S5WifiUiCtx *p = s_wctx;
    s_wctx = 0;
    s5_dmb_sy();
    if (p) {
        for (uint32_t i = 0u; i < S5_WIFI_MAX_SAVED; ++i)
            w_zero_secure(p->store.items[i].psk, (uint32_t)sizeof(p->store.items[i].psk));
        w_zero_secure(p->target_psk, (uint32_t)sizeof(p->target_psk));
    }
#ifdef S5_HOST_TEST
    s_wctx_on_heap = 0u;
#endif
}

#ifdef S5_HOST_TEST
int s5_wifi_ui_host_connect(const char *ssid, const char *psk) {
    if (!wifi_ensure_ctx()) return S5_NET_ERR_INVAL;
    wifi_begin_connect(ssid, psk, 0u, 0);
    return S5_NET_OK;
}
#endif
