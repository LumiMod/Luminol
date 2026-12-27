/* ============================================================================
 * Luminol Core BLE Router & Dispatch Service (sdk/src/s5_ble_bus.c)
 *
 * Hosts the single fixed Luminol BLE GATT peripheral (7C4E0001) inside Core
 * (`S5_DK.BIN`, service `S5_SVC_BLEBUS` v1) so `galios.s5p`, `geotag.s5p`, and
 * future plugins share one MT6630 BLE connection without fighting over
 * `/dev/stpbt`, advertising slots, or ATT handles.
 *
 * Concurrency & Lock Hierarchy (strictly acyclic):
 *   s_bus_ctrl_lock (outermost: start/stop/retry/release_owner/shutdown)
 *     -> s_bus_tx_lock (serializes outbox FIFO flush & ADV_RAW outside s_bus_lock)
 *     -> s_bus_lock (inner: S5BleBusCtx fields, GATT server, queues; may call
 *                    acyclic leaf helpers s5_service_query / s5_sched_post_deferred)
 *   - ZERO plugin callbacks invoked while holding s_bus_ctrl_lock or s_bus_lock.
 *   - ZERO s5_bt_* / s5_net_* / galios / KV calls invoked while holding s_bus_lock.
 *   - Core .bss footprint <= 48 B (`S5BleBusCtx` allocated lazily on `s5_heap`).
 *   - `s5_ble_bus_shutdown_poweroff()` is strictly pure-RAM (0 ms, 0 locks/IO).
 * ============================================================================ */

#include "s5_ble_bus_abi.h"
#include "s5_bt_abi.h"
#include "s5_net_abi.h"
#include "s5_sched_abi.h"
#include "s5_kv_abi.h"
#include "s5_heap_abi.h"
#include "s5_service_abi.h"
#include "s5_plugin_abi.h"
#include "s5_sync.h"
#include "s5_sdk.h"
#include "common/s5_galios_svc.h"

/* Compact ATT/GATT table for Core (4 fixed Luminol chars, << 48/160 for lumixlab) */
#define S5_GATT_MAX_CHARS          8u
#define S5_GATT_MAX_ATTRS          32u
#include "common/s5_ble_gatt.h"

/* Fixed GATT Characteristic IDs (7C4E0001 service) */
#define BUS_CH_GPS_FIX             1u
#define BUS_CH_TIME_SYNC           2u
#define BUS_CH_STATUS              3u
#define BUS_CH_WIFI_CTRL           4u

/* BLE Remote Wi-Fi Control Protocol (7C4E0005, v1 — 100% wire-compatible with iOS) */
#define BUS_WIFI_PROTO_VER         1u
#define BUS_WIFI_TUNNEL_M0         0x57u /* 'W' */
#define BUS_WIFI_TUNNEL_M1         0x46u /* 'F' */
#define BUS_WIFI_CMD_QUERY         0x00u
#define BUS_WIFI_CMD_START_AP_5G   0x01u
#define BUS_WIFI_CMD_START_AP_2G   0x02u
#define BUS_WIFI_CMD_STOP          0x03u

#define BUS_WIFI_CF_HIGH_SPEED     (1u << 0)
#define BUS_WIFI_CF_STOP_GAL       (1u << 1)

#define BUS_WIFI_ST_OFF            0u
#define BUS_WIFI_ST_STARTING       1u
#define BUS_WIFI_ST_AP_READY       2u
#define BUS_WIFI_ST_STA_READY      3u
#define BUS_WIFI_ST_ERROR          4u

#define BUS_WIFI_SF_GALIOS_LOADED  (1u << 0)
#define BUS_WIFI_SF_GALIOS_RUN     (1u << 1)
#define BUS_WIFI_SF_HIGH_SPEED     (1u << 2)
#define BUS_WIFI_SF_AP_OWNED       (1u << 3)

#define BUS_WIFI_ERR_NONE          0u
#define BUS_WIFI_ERR_NO_NET        1u
#define BUS_WIFI_ERR_BUSY          2u
#define BUS_WIFI_ERR_FAILED        3u

#define BUS_WIFI_START_TIMEOUT_MS  22000u
#define BUS_WIFI_SWITCH_SETTLE_MS  3500u

/* Advertising & L2CAP Low-Power Timings */
#define BUS_ADV_FAST_MS            120u
#define BUS_ADV_SLOW_MS            640u
#define BUS_ADV_SLOW_DELAY_MS      30000u
#define BUS_CP_REQ_DELAY_MS        2000u
#define BUS_BT_RETRY_MS            3000u
#define BUS_BT_INIT_GRACE_MS       6000u
#define BUS_BT_RETRY_MAX           6u
#define BUS_TIMER_PERIOD_MS        500u

/* Apple Accessory Design Guidelines Sec 41.6 compliant */
#define BUS_LP_INTV_MIN            240u
#define BUS_LP_INTV_MAX            320u
#define BUS_LP_LATENCY             3u
#define BUS_LP_TIMEOUT             600u

#define BUS_FAST_INTV_MIN          80u
#define BUS_FAST_INTV_MAX          120u
#define BUS_FAST_LATENCY           2u
#define BUS_FAST_TIMEOUT           400u

#define BUS_RX_Q_CAP               8u
#define BUS_LINK_Q_CAP             4u
#define BUS_TX_Q_CAP               24u /* Covers 185B ATT PDU @ 27B LE ACL MTU + concurrent RSP/notify */

/* Luminol Primary Service UUID: 7C4E0001-5A3B-4D9E-9F1A-6C8D2B4E0001 (LE wire order) */
static const uint8_t k_bus_svc_le[16] = {
    0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
    0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x01u, 0x00u, 0x4Eu, 0x7Cu
};

static const S5GattCharDef k_bus_chars[4] = {
    { BUS_CH_GPS_FIX, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x02u, 0x00u, 0x4Eu, 0x7Cu } },
    { BUS_CH_TIME_SYNC, S5_GATT_PROP_WRITE | S5_GATT_PROP_WRITE_NR, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x03u, 0x00u, 0x4Eu, 0x7Cu } },
    { BUS_CH_STATUS, S5_GATT_PROP_READ | S5_GATT_PROP_NOTIFY, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x04u, 0x00u, 0x4Eu, 0x7Cu } },
    { BUS_CH_WIFI_CTRL,
      S5_GATT_PROP_READ | S5_GATT_PROP_WRITE | S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_NOTIFY, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x05u, 0x00u, 0x4Eu, 0x7Cu } },
};

typedef struct {
    uint8_t     used;
    uint8_t     ep_id;
    uint8_t     active;
    int8_t      owner_slot;
    uint32_t    inflight; /* Active out-of-lock callbacks; never cleared until 0! */
    S5BleEpOps  ops;
    void       *ctx;
} S5BleEpSlot;

typedef struct {
    uint8_t  ep_id;
    uint8_t  seq;
    uint8_t  flags;
    uint8_t  pad;
    uint16_t len;
    uint8_t  data[S5_BLE_BUS_MAX_PAYLOAD];
} S5BleRxItem;

typedef struct {
    uint16_t len;
    uint8_t  pkt[S5_BT_MAX_HCI_PKT];
} S5BleTxItem;

typedef struct {
    uint32_t ev;
    uint32_t arg;
} S5BleLinkEv;

typedef struct {
    S5GattServer  gatt;
    S5BleEpSlot   eps[S5_BLE_BUS_MAX_EPS];
    S5BleRxItem   rx_q[BUS_RX_Q_CAP];
    uint8_t       rx_head;
    uint8_t       rx_tail;
    uint32_t      rx_drops;
    S5BleLinkEv   link_q[BUS_LINK_Q_CAP];
    uint8_t       link_head;
    uint8_t       link_tail;
    S5BleTxItem   tx_q[BUS_TX_Q_CAP];
    uint8_t       tx_head;
    uint8_t       tx_tail;
    uint8_t       adv_pend;
    uint8_t       adv_pend_slow;

    int32_t       bt_cb_id;
    S5SchedHandle timer;
    uint8_t       bus_active;
    uint8_t       net_held;
    uint8_t       bt_held;
    uint8_t       lease_held;
    uint8_t       adv_slow;
    uint8_t       lp_ble;
    uint8_t       cp_armed;
    uint8_t       bt_retries;
    uint8_t       bt_seen_ready;
    uint8_t       dev_name_ok;
    uint8_t       cam_status_valid;
    uint8_t       cam_status_cache[8];

    uint8_t       wifi_job_pend;
    uint8_t       wifi_cmd_pend;
    uint8_t       wifi_cmd_op;
    uint8_t       wifi_cmd_flags;
    uint8_t       wifi_cmd_seq;
    uint8_t       wifi_last_seq;
    uint8_t       wifi_starting;
    uint8_t       wifi_want_ch;
    uint8_t       wifi_snap_dirty;
    uint8_t       wifi_use_tunnel;
    uint8_t       wifi_err_code;
    uint8_t       wifi_fb_ap_owned;
    uint8_t       wifi_fb_ch;
    uint8_t       wifi_fb_perf;
    uint8_t       wifi_fb_creds_ok;
    uint8_t       wifi_poll_div;
    uint8_t       wifi_fb_seen_up;
    uint8_t       wifi_pad[2];

    uint32_t      adv_start_ms;
    uint32_t      conn_ms;
    uint32_t      bt_retry_ms;
    uint32_t      wifi_start_ms;
    uint32_t      wifi_min_ready_ms;
    uint32_t      wifi_fb_start_ms;
    uint32_t      wifi_pkt_len;
    uint8_t       wifi_pkt_buf[80];
    char          wifi_fb_ssid[24];
    char          wifi_fb_psk[16];
    char          dev_name[20];
} S5BleBusCtx;

/* Minimal Core .bss (<= 48 B) */
static S5BleBusCtx        *s_bus               = 0;
static S5TaskMutex         s_bus_lock          = S5_TASK_MUTEX_INIT;
static S5TaskMutex         s_bus_tx_lock       = S5_TASK_MUTEX_INIT;
static S5TaskMutex         s_bus_ctrl_lock     = S5_TASK_MUTEX_INIT;
static volatile uint32_t   s_bus_users         = 0u;
static volatile uint32_t   s_bus_shutting_down = 0u;
#ifdef S5_HOST_TEST
static int32_t             s_bus_test_owner    = -1;
void s5_ble_bus_test_set_caller_owner(int32_t owner) {
    s_bus_test_owner = owner;
}
#define BUS_CORE_BT_ENTER(saved_) int32_t saved_ = s_bus_test_owner; (void)saved_; s5_bt_test_set_caller_owner(-1)
#define BUS_CORE_BT_LEAVE(saved_) s5_bt_test_set_caller_owner(saved_)
#else
#define BUS_CORE_BT_ENTER(saved_) do {} while (0)
#define BUS_CORE_BT_LEAVE(saved_) do {} while (0)
#endif

static int32_t bus_resolve_owner(uintptr_t ret_pc) {
#ifdef S5_HOST_TEST
    (void)ret_pc;
    return s_bus_test_owner;
#else
    return s5_plugin_find_owner_by_pc(ret_pc & ~(uintptr_t)1u);
#endif
}

static int bus_cb_owned_by(const void *cb_ptr, int32_t owner_slot) {
#ifdef S5_HOST_TEST
    (void)cb_ptr; (void)owner_slot;
    return 0;
#else
    if (!cb_ptr || owner_slot < 0) return 0;
    return (s5_plugin_find_owner_by_pc((uintptr_t)cb_ptr & ~(uintptr_t)1u) == owner_slot) ? 1 : 0;
#endif
}

static S5BleBusCtx *bus_acquire_ctx(int create) {
    if (__atomic_load_n(&s_bus_shutting_down, __ATOMIC_ACQUIRE))
        return 0;
    __sync_fetch_and_add(&s_bus_users, 1u);
    s5_mutex_lock(&s_bus_lock);
    if (__atomic_load_n(&s_bus_shutting_down, __ATOMIC_ACQUIRE)) {
        s5_mutex_unlock(&s_bus_lock);
        __sync_fetch_and_sub(&s_bus_users, 1u);
        return 0;
    }
    if (!s_bus && create) {
        S5BleBusCtx *c = (S5BleBusCtx *)s5_heap_alloc((uint32_t)sizeof(S5BleBusCtx), 8u);
        if (c) {
            s5_gatt_memset(c, 0u, (uint32_t)sizeof(*c));
            c->bt_cb_id = -1;
            c->timer    = S5_SCHED_INVALID_HANDLE;
            c->lp_ble   = 1u;
            for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i)
                c->eps[i].owner_slot = -1;
            s_bus = c;
        }
    }
    S5BleBusCtx *ret = s_bus;
    s5_mutex_unlock(&s_bus_lock);
    if (!ret)
        __sync_fetch_and_sub(&s_bus_users, 1u);
    return ret;
}

static void bus_release_ctx(void) {
    __sync_fetch_and_sub(&s_bus_users, 1u);
}

static void bus_derive_dev_name_locked(S5BleBusCtx *b) {
    if (b->dev_name_ok) return;
    static const char k_hex[] = "0123456789ABCDEF";
    uint8_t digest[32];
    s5_gatt_memset(digest, 0u, sizeof(digest));
#ifndef S5_HOST_TEST
    s5_fw_sha256((const void *)(uintptr_t)0x062E0000u, 128u, digest);
#else
    for (uint32_t i = 0u; i < 32u; ++i) digest[i] = (uint8_t)(0x47u + i * 19u);
#endif
    s5_gatt_memcpy(b->dev_name, "Luminol-S5-", 11u);
    b->dev_name[11] = k_hex[(digest[10] >> 4) & 0xFu];
    b->dev_name[12] = k_hex[digest[10] & 0xFu];
    b->dev_name[13] = k_hex[(digest[11] >> 4) & 0xFu];
    b->dev_name[14] = k_hex[digest[11] & 0xFu];
    b->dev_name[15] = '\0';
    b->dev_name_ok  = 1u;
}

/* Queue HCI TX packet into heap-resident outbox (MUST hold s_bus_lock).
 * Never calls s5_bt_hci_send() directly under s_bus_lock! */
static int bus_hci_tx_queued(void *io_ctx, const uint8_t *pkt, uint32_t len) {
    S5BleBusCtx *b = (S5BleBusCtx *)io_ctx;
    if (!b || !pkt || len == 0u || len > S5_BT_MAX_HCI_PKT) return -1;
    uint8_t next = (uint8_t)((b->tx_head + 1u) % BUS_TX_Q_CAP);
    if (next == b->tx_tail) return -1;
    b->tx_q[b->tx_head].len = (uint16_t)len;
    s5_gatt_memcpy(b->tx_q[b->tx_head].pkt, pkt, len);
    b->tx_head = next;
    return 0;
}

/* Flush queued HCI TX packets & deferred ADV_RAW strictly OUTSIDE s_bus_lock.
 * Serialized by s_bus_tx_lock so L2CAP ACL fragments and ADV updates stay strictly FIFO. */
static __attribute__((noinline)) void bus_flush_outbox(S5BleBusCtx *b) {
    s5_mutex_lock(&s_bus_tx_lock);
    BUS_CORE_BT_ENTER(sv);
    for (;;) {
        S5BleTxItem item;
        int has_tx = 0;
        s5_mutex_lock(&s_bus_lock);
        if (b->bus_active && b->tx_tail != b->tx_head) {
            item = b->tx_q[b->tx_tail];
            b->tx_tail = (uint8_t)((b->tx_tail + 1u) % BUS_TX_Q_CAP);
            has_tx = 1;
        }
        s5_mutex_unlock(&s_bus_lock);
        if (!has_tx) break;
        (void)s5_bt_hci_send(item.pkt, (uint32_t)item.len);
    }

    int do_adv = 0, slow_mode = 0;
    char dev_name[20];
    s5_mutex_lock(&s_bus_lock);
    if (b->bus_active && b->adv_pend && !b->gatt.connected) {
        bus_derive_dev_name_locked(b);
        s5_gatt_memcpy(dev_name, b->dev_name, (uint32_t)sizeof(dev_name));
        dev_name[sizeof(dev_name) - 1u] = '\0';
        slow_mode   = b->adv_pend_slow ? 1 : 0;
        b->adv_pend = 0u;
        do_adv      = 1;
    } else {
        b->adv_pend = 0u;
    }
    s5_mutex_unlock(&s_bus_lock);

    if (do_adv) {
        uint8_t adv[21];
        adv[0] = 0x02u; adv[1] = 0x01u; adv[2] = 0x06u;
        adv[3] = 0x11u; adv[4] = 0x07u;
        s5_gatt_memcpy(adv + 5u, k_bus_svc_le, 16u);
        uint8_t sr[24];
        uint32_t nlen = 0u;
        while (dev_name[nlen] && nlen + 1u < (uint32_t)sizeof(dev_name)) nlen++;
        sr[0] = (uint8_t)(nlen + 1u);
        sr[1] = 0x09u;
        s5_gatt_memcpy(sr + 2u, dev_name, nlen);
        uint16_t intv = slow_mode ? BUS_ADV_SLOW_MS : BUS_ADV_FAST_MS;
        int rc = s5_bt_adv_raw(1u, intv, adv, (uint8_t)sizeof(adv), sr, (uint8_t)(nlen + 2u));
        if (rc == 0) {
            s5_mutex_lock(&s_bus_lock);
            b->adv_slow = slow_mode ? 1u : 0u;
            if (!slow_mode) b->adv_start_ms = s5_sys_tick_ms();
            s5_mutex_unlock(&s_bus_lock);
        }
    }
    BUS_CORE_BT_LEAVE(sv);
    s5_mutex_unlock(&s_bus_tx_lock);
}

static void bus_request_adv_locked(S5BleBusCtx *b, int slow_mode) {
    if (!b->bus_active || b->gatt.connected) return;
    b->adv_pend      = 1u;
    b->adv_pend_slow = slow_mode ? 1u : 0u;
}

static void bus_queue_link_ev_locked(S5BleBusCtx *b, uint32_t ev, uint32_t arg) {
    uint8_t next = (uint8_t)((b->link_head + 1u) % BUS_LINK_Q_CAP);
    if (next == b->link_tail) return;
    b->link_q[b->link_head].ev  = ev;
    b->link_q[b->link_head].arg = arg;
    b->link_head = next;
}

static void bus_queue_rx_locked(S5BleBusCtx *b, uint8_t ep_id, uint8_t seq, uint8_t flags,
                                const uint8_t *data, uint32_t len) {
    uint8_t next = (uint8_t)((b->rx_head + 1u) % BUS_RX_Q_CAP);
    if (next == b->rx_tail) {
        b->rx_drops++;
        return;
    }
    S5BleRxItem *it = &b->rx_q[b->rx_head];
    it->ep_id = ep_id;
    it->seq   = seq;
    it->flags = flags;
    if (len > S5_BLE_BUS_MAX_PAYLOAD) len = S5_BLE_BUS_MAX_PAYLOAD;
    it->len = (uint16_t)len;
    if (len > 0u && data) s5_gatt_memcpy(it->data, data, len);
    b->rx_head = next;
}

static int bus_ep_find_locked(const S5BleBusCtx *b, uint8_t ep_id) {
    for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
        if (b->eps[i].used && b->eps[i].ep_id == ep_id)
            return (int)i;
    }
    return -1;
}

static uint32_t bus_active_ep_count_locked(const S5BleBusCtx *b) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
        if (b->eps[i].used && b->eps[i].active) n++;
    }
    return n;
}

static void bus_calc_caps_locked(const S5BleBusCtx *b, uint32_t *out_reg, uint32_t *out_act, uint8_t *out_cnt) {
    uint32_t reg = (1u << S5_BLE_EP_SYS) | (1u << S5_BLE_EP_WIFI);
    uint32_t act = (1u << S5_BLE_EP_SYS) | (b->bus_active ? (1u << S5_BLE_EP_WIFI) : 0u);
    uint8_t  cnt = 2u;
    for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
        if (!b->eps[i].used) continue;
        cnt++;
        if (b->eps[i].ep_id < 32u) {
            reg |= (1u << b->eps[i].ep_id);
            if (b->eps[i].active) act |= (1u << b->eps[i].ep_id);
        }
    }
    if (out_reg) *out_reg = reg;
    if (out_act) *out_act = act;
    if (out_cnt) *out_cnt = cnt;
}

static int bus_send_mux_locked(S5BleBusCtx *b, uint8_t ep_id, uint8_t seq, uint8_t flags,
                               const uint8_t *data, uint16_t len) {
    if (!b->gatt.connected) return S5_NET_ERR_DISABLED;
    if (len > S5_BLE_BUS_MAX_PAYLOAD) len = S5_BLE_BUS_MAX_PAYLOAD;
    uint8_t pkt[6u + S5_BLE_BUS_MAX_PAYLOAD];
    pkt[0] = S5_BLE_MUX_M0;
    pkt[1] = S5_BLE_MUX_M1;
    pkt[2] = S5_BLE_MUX_VER;
    pkt[3] = ep_id;
    pkt[4] = seq;
    pkt[5] = flags;
    if (len > 0u && data) s5_gatt_memcpy(pkt + 6u, data, len);
    return s5_gatt_notify(&b->gatt, BUS_CH_STATUS, pkt, 6u + (uint32_t)len);
}

static void bus_put_le32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static __attribute__((noinline)) void bus_handle_sys_frame_locked(S5BleBusCtx *b, uint8_t seq,
                                                                  const uint8_t *pay, uint32_t plen) {
    if (plen >= 1u && pay[0] == S5_BLE_SYS_OP_GET_CAPS) {
        uint32_t reg = 0u, act = 0u;
        uint8_t  cnt = 0u;
        bus_calc_caps_locked(b, &reg, &act, &cnt);
        const S5GaliosSvc *gal = (const S5GaliosSvc *)s5_service_query(S5_SVC_GALIOS, S5_GALIOS_SVC_VER);
        uint8_t pflags = 0x01u;
        if (gal && gal->struct_size >= (uint32_t)sizeof(S5GaliosSvc)) pflags |= 0x02u;
        uint8_t rsp[12];
        rsp[0] = S5_BLE_MUX_VER;
        rsp[1] = cnt;
        bus_put_le32(rsp + 2u, reg);
        bus_put_le32(rsp + 6u, act);
        rsp[10] = pflags;
        rsp[11] = 0u;
        bus_send_mux_locked(b, S5_BLE_EP_SYS, seq, 0u, rsp, (uint16_t)sizeof(rsp));
    }
}

static void bus_req_conn_params_locked(S5BleBusCtx *b) {
    if (!b->gatt.connected) return;
    if (b->lp_ble) {
        (void)s5_gatt_request_conn_params(&b->gatt, BUS_LP_INTV_MIN, BUS_LP_INTV_MAX,
                                          BUS_LP_LATENCY, BUS_LP_TIMEOUT);
    } else {
        (void)s5_gatt_request_conn_params(&b->gatt, BUS_FAST_INTV_MIN, BUS_FAST_INTV_MAX,
                                          BUS_FAST_LATENCY, BUS_FAST_TIMEOUT);
    }
}

static void bus_reset_gatt_link_locked(S5BleBusCtx *b) {
    b->gatt.connected        = 0u;
    b->gatt.conn_handle      = 0xFFFFu;
    b->gatt.att_mtu          = 23u;
    b->gatt.conn_interval    = 0u;
    b->gatt.conn_latency     = 0u;
    b->gatt.conn_timeout     = 0u;
    b->gatt.conn_param_state = S5_GATT_CP_IDLE;
    b->gatt.rx_expected      = 0u;
    b->gatt.rx_got           = 0u;
    s5_gatt_memset(b->gatt.char_cccd, 0u, (uint32_t)sizeof(b->gatt.char_cccd));
}

static void bus_wifi_clear_locked(S5BleBusCtx *b) {
    b->wifi_job_pend     = 0u;
    b->wifi_cmd_pend     = 0u;
    b->wifi_starting     = 0u;
    b->wifi_want_ch      = 0u;
    b->wifi_snap_dirty   = 0u;
    b->wifi_use_tunnel   = 0u;
    b->wifi_err_code     = BUS_WIFI_ERR_NONE;
    b->wifi_min_ready_ms = 0u;
    b->wifi_poll_div     = 0u;
    b->wifi_fb_seen_up   = 0u;
    b->wifi_fb_start_ms  = 0u;
    b->wifi_pkt_len      = 0u;
    s5_gatt_memset(b->wifi_pkt_buf, 0u, (uint32_t)sizeof(b->wifi_pkt_buf));
}

/* ============================================================================
 * Built-in EP_WIFI Coordinator (delegates to S5_SVC_GALIOS or s5_net AP)
 * All mutations to b->wifi_* / b->dev_name happen under s_bus_lock;
 * all external IPC (galios / s5_net / KV) executes strictly outside s_bus_lock.
 * ============================================================================ */

static const S5GaliosSvc *bus_query_galios_svc(void) {
    const S5GaliosSvc *svc = (const S5GaliosSvc *)s5_service_query(S5_SVC_GALIOS, S5_GALIOS_SVC_VER);
    if (!svc || svc->struct_size < (uint32_t)sizeof(S5GaliosSvc))
        return 0;
    return svc;
}

static __attribute__((noinline)) void bus_wifi_ensure_fb_creds(S5BleBusCtx *b, char out_ssid[24], char out_psk[16]) {
    s5_mutex_lock(&s_bus_lock);
    int ready = b->wifi_fb_creds_ok ? 1 : 0;
    char dev_name[20];
    bus_derive_dev_name_locked(b);
    s5_gatt_memcpy(dev_name, b->dev_name, (uint32_t)sizeof(dev_name));
    if (ready) {
        s5_gatt_memcpy(out_ssid, b->wifi_fb_ssid, 24u);
        s5_gatt_memcpy(out_psk, b->wifi_fb_psk, 16u);
    }
    s5_mutex_unlock(&s_bus_lock);
    if (ready) return;

    uint32_t seed = 0u;
    int32_t  seed_i32 = 0;
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    if (kv != S5_KV_INVALID_HANDLE &&
        s5_kv_get_i32(kv, "ble.ap_seed", &seed_i32) == S5_KV_OK && seed_i32 != 0) {
        seed = (uint32_t)seed_i32;
    } else {
        seed = s5_sys_tick_ms() ^ ((uint32_t)(uintptr_t)b * 2654435761u) ^ 0xA51F7C3Du;
        if (seed == 0u) seed = 0x5EED1234u;
        if (kv != S5_KV_INVALID_HANDLE)
            (void)s5_kv_set_i32(kv, "ble.ap_seed", (int32_t)seed);
    }
    s5_gatt_memset(out_ssid, 0u, 24u);
    s5_gatt_memset(out_psk, 0u, 16u);
    uint32_t n = 0u;
    while (dev_name[n] && n + 1u < 24u) { out_ssid[n] = dev_name[n]; n++; }
    static const char k_psk[33] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    uint32_t x = seed;
    for (uint32_t i = 0u; i < 10u; ++i) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        out_psk[i] = k_psk[x & 31u];
    }

    s5_mutex_lock(&s_bus_lock);
    s5_gatt_memcpy(b->wifi_fb_ssid, out_ssid, 24u);
    s5_gatt_memcpy(b->wifi_fb_psk, out_psk, 16u);
    b->wifi_fb_creds_ok = 1u;
    s5_mutex_unlock(&s_bus_lock);
}

static int bus_is_ap_iface(const S5NetStatus *ns) {
    if (!ns) return 0;
    if (ns->if_name[0] != '\0') {
        return (ns->if_name[0] == 'a' && ns->if_name[1] == 'p' &&
                ns->if_name[2] == '0' && ns->if_name[3] == '\0') ? 1 : 0;
    }
    return (ns->ipv4_be == 0x0136A8C0u) ? 1 : 0;
}

static __attribute__((noinline)) uint32_t bus_wifi_build_pkt_locked(S5BleBusCtx *b, uint8_t out_buf[80],
                                                                    const S5GaliosSvc *gal,
                                                                    int has_gi, const S5GaliosWifiInfo *gi,
                                                                    int has_ns, const S5NetStatus *ns,
                                                                    const char fb_ssid[24], const char fb_psk[16]) {
    uint8_t  flags    = 0u;
    uint32_t ipv4_be  = 0u;
    uint16_t tcp_port = 0u;
    uint8_t  band     = 0u;
    uint8_t  channel  = 0u;
    const char *ssid  = 0;
    const char *psk   = 0;

    if (gal) flags |= BUS_WIFI_SF_GALIOS_LOADED;
    if (has_gi && gi) {
        if (gi->flags & S5_GAL_WIFI_F_RUNNING)    flags |= BUS_WIFI_SF_GALIOS_RUN;
        if (gi->flags & S5_GAL_WIFI_F_HIGH_SPEED) flags |= BUS_WIFI_SF_HIGH_SPEED;
        if (gi->flags & S5_GAL_WIFI_F_AP_ACTIVE)  flags |= BUS_WIFI_SF_AP_OWNED;
        if (gi->flags & S5_GAL_WIFI_F_WIFI_UP)    ipv4_be = gi->ipv4_be;
        tcp_port = gi->tcp_port;
        band     = gi->band;
        channel  = gi->channel;
        if (gi->ssid[0]) ssid = gi->ssid;
        if ((gi->flags & S5_GAL_WIFI_F_AP_ACTIVE) || b->wifi_starting) {
            if (gi->psk[0]) psk = gi->psk;
        }
    } else {
        if (has_ns && ns && ns->wifi_up && ns->ipv4_be != 0u) ipv4_be = ns->ipv4_be;
        if (b->wifi_fb_perf) flags |= BUS_WIFI_SF_HIGH_SPEED;
    }

    if ((flags & BUS_WIFI_SF_AP_OWNED) == 0u && b->wifi_fb_ap_owned) {
        flags  |= BUS_WIFI_SF_AP_OWNED;
        channel = b->wifi_fb_ch;
        band    = (b->wifi_fb_ch == 6u) ? 2u : 5u;
        ssid    = fb_ssid;
        psk     = fb_psk;
    }

    uint8_t wifi_up = (ipv4_be != 0u) ? 1u : 0u;
    uint8_t state   = BUS_WIFI_ST_OFF;
    if (b->wifi_err_code != BUS_WIFI_ERR_NONE) {
        state = BUS_WIFI_ST_ERROR;
    } else if (b->wifi_starting) {
        state = BUS_WIFI_ST_STARTING;
        /* Never expose stale wlan0 IPv4 while transitioning to camera AP */
        if (!(has_ns && bus_is_ap_iface(ns))) ipv4_be = 0u;
    } else if (wifi_up) {
        state = (flags & BUS_WIFI_SF_AP_OWNED) ? BUS_WIFI_ST_AP_READY : BUS_WIFI_ST_STA_READY;
        if (state == BUS_WIFI_ST_STA_READY) psk = 0; /* NEVER leak external STA PSK! */
    }

    uint32_t slen = 0u;
    if (ssid) { while (ssid[slen] && slen < 31u) slen++; }
    uint32_t plen = 0u;
    if (psk && (state == BUS_WIFI_ST_AP_READY || state == BUS_WIFI_ST_STARTING)) {
        while (psk[plen] && plen < 31u) plen++;
    }

    s5_gatt_memset(out_buf, 0u, 16u);
    out_buf[0]  = BUS_WIFI_PROTO_VER;
    out_buf[1]  = state;
    out_buf[2]  = flags;
    out_buf[3]  = band;
    out_buf[4]  = channel;
    out_buf[5]  = b->wifi_err_code;
    out_buf[6]  = b->wifi_last_seq;
    out_buf[7]  = (uint8_t)slen;
    s5_gatt_memcpy(out_buf + 8u, &ipv4_be, 4u);
    out_buf[12] = (uint8_t)(tcp_port & 0xFFu);
    out_buf[13] = (uint8_t)((tcp_port >> 8) & 0xFFu);
    out_buf[14] = (uint8_t)plen;
    out_buf[15] = 0u;
    if (slen > 0u) s5_gatt_memcpy(out_buf + 16u, ssid, slen);
    if (plen > 0u) s5_gatt_memcpy(out_buf + 16u + slen, psk, plen);
    return 16u + slen + plen;
}

static __attribute__((noinline)) void bus_wifi_process_ui(S5BleBusCtx *b, uint32_t now_ms,
                                                          int has_cmd, uint8_t op,
                                                          uint8_t cmd_flags, uint8_t seq,
                                                          int refresh_snap, int check_change) {
    int should_notify = 0;
    const S5GaliosSvc *gal = bus_query_galios_svc();
    char fb_ssid[24];
    char fb_psk[16];
    fb_ssid[0] = '\0';
    fb_psk[0]  = '\0';

    if (has_cmd) {
        int silent_poll = (op == BUS_WIFI_CMD_QUERY && seq == 0u) ? 1 : 0;
        uint8_t fb_ap_owned = 0u, fb_ch = 0u, fb_perf = 0u;
        s5_mutex_lock(&s_bus_lock);
        if (!b->bus_active) { s5_mutex_unlock(&s_bus_lock); return; }
        if (!silent_poll) {
            b->wifi_last_seq = seq;
            b->wifi_err_code = BUS_WIFI_ERR_NONE;
        }
        fb_ap_owned = b->wifi_fb_ap_owned;
        fb_ch       = b->wifi_fb_ch;
        fb_perf     = b->wifi_fb_perf;
        s5_mutex_unlock(&s_bus_lock);

        uint8_t want_hs = (cmd_flags & BUS_WIFI_CF_HIGH_SPEED) ? 1u : 0u;

        if (op == BUS_WIFI_CMD_QUERY) {
            should_notify = 1;
        } else if (op == BUS_WIFI_CMD_START_AP_5G || op == BUS_WIFI_CMD_START_AP_2G) {
            uint8_t band    = (op == BUS_WIFI_CMD_START_AP_2G) ? 2u : 5u;
            uint8_t want_ch = (band == 2u) ? 6u : 36u;
            int net_up = s5_net_is_enabled() ? 1 : 0;

            uint8_t prev_ap_ch   = 0u;
            int     was_wifi_up  = 0;
            int     was_ap_iface = 0;
            if (net_up) {
                S5NetStatus pns;
                s5_gatt_memset(&pns, 0u, (uint32_t)sizeof(pns));
                if (s5_net_get_status(&pns) == 0 && pns.wifi_up && pns.ipv4_be != 0u) {
                    was_wifi_up  = 1;
                    was_ap_iface = bus_is_ap_iface(&pns);
                }
                if (gal && gal->get_wifi_info) {
                    S5GaliosWifiInfo pgi;
                    s5_gatt_memset(&pgi, 0u, (uint32_t)sizeof(pgi));
                    if (gal->get_wifi_info(&pgi) == 0 && (pgi.flags & S5_GAL_WIFI_F_AP_ACTIVE))
                        prev_ap_ch = pgi.channel;
                } else if (fb_ap_owned) {
                    prev_ap_ch = fb_ch;
                }
            }
            int need_settle = (was_wifi_up && (!was_ap_iface || prev_ap_ch == 0u || prev_ap_ch != want_ch)) ? 1 : 0;

            if (!net_up) {
                s5_mutex_lock(&s_bus_lock);
                b->wifi_starting = 0u;
                b->wifi_want_ch  = 0u;
                b->wifi_err_code = BUS_WIFI_ERR_NO_NET;
                s5_mutex_unlock(&s_bus_lock);
            } else if (gal && gal->remote_start) {
                int rc = gal->remote_start(band, want_hs);
                int stopped = 0;
                s5_mutex_lock(&s_bus_lock);
                if (!b->bus_active) {
                    stopped = 1;
                } else if (rc == 0) {
                    b->wifi_fb_ap_owned  = 0u;
                    b->wifi_fb_ch        = 0u;
                    b->wifi_fb_perf      = 0u;
                    b->wifi_starting     = 1u;
                    b->wifi_want_ch      = want_ch;
                    b->wifi_start_ms     = now_ms;
                    b->wifi_min_ready_ms = need_settle ? (now_ms + BUS_WIFI_SWITCH_SETTLE_MS) : now_ms;
                } else {
                    b->wifi_starting = 0u;
                    b->wifi_want_ch  = 0u;
                    b->wifi_err_code = (rc == S5_NET_ERR_BUSY) ? BUS_WIFI_ERR_BUSY : BUS_WIFI_ERR_FAILED;
                }
                s5_mutex_unlock(&s_bus_lock);
                if (stopped) {
                    if (rc == 0 && gal->remote_stop) (void)gal->remote_stop(0u);
                    return;
                }
            } else {
                int rc = S5_NET_OK;
                uint8_t new_fb_owned = fb_ap_owned, new_fb_ch = fb_ch, new_fb_perf = fb_perf;
                int started_fb = 0;
                if (!fb_ap_owned || fb_ch != want_ch) {
                    bus_wifi_ensure_fb_creds(b, fb_ssid, fb_psk);
                    S5NetWifiCtrlReq req;
                    s5_gatt_memset(&req, 0u, (uint32_t)sizeof(req));
                    req.mode    = S5_NET_WIFI_MODE_AP;
                    req.channel = want_ch;
                    req.flags   = want_hs ? S5_NET_WIFI_F_HIGH_SPEED : 0u;
                    for (uint32_t i = 0u; fb_ssid[i] && i < 31u; ++i) req.ssid[i] = fb_ssid[i];
                    for (uint32_t i = 0u; fb_psk[i]  && i < 63u; ++i) req.psk[i]  = fb_psk[i];
                    rc = s5_net_wifi_ctrl(&req);
                    if (rc == S5_NET_OK) {
                        new_fb_owned = 1u; new_fb_ch = want_ch; new_fb_perf = want_hs;
                        started_fb = 1;
                    }
                } else if (want_hs != fb_perf) {
                    S5NetWifiCtrlReq preq;
                    s5_gatt_memset(&preq, 0u, (uint32_t)sizeof(preq));
                    preq.mode  = S5_NET_WIFI_MODE_PERF;
                    preq.flags = want_hs ? S5_NET_WIFI_F_HIGH_SPEED : 0u;
                    if (s5_net_wifi_ctrl(&preq) == S5_NET_OK) new_fb_perf = want_hs;
                }
                int stopped = 0;
                s5_mutex_lock(&s_bus_lock);
                if (!b->bus_active) {
                    stopped = 1;
                } else if (rc == S5_NET_OK) {
                    b->wifi_fb_ap_owned  = new_fb_owned;
                    b->wifi_fb_ch        = new_fb_ch;
                    b->wifi_fb_perf      = new_fb_perf;
                    if (started_fb) {
                        b->wifi_fb_start_ms = now_ms;
                        b->wifi_fb_seen_up  = 0u;
                    }
                    b->wifi_starting     = 1u;
                    b->wifi_want_ch      = want_ch;
                    b->wifi_start_ms     = now_ms;
                    b->wifi_min_ready_ms = need_settle ? (now_ms + BUS_WIFI_SWITCH_SETTLE_MS) : now_ms;
                } else {
                    b->wifi_starting = 0u;
                    b->wifi_want_ch  = 0u;
                    b->wifi_err_code = (rc == S5_NET_ERR_BUSY) ? BUS_WIFI_ERR_BUSY : BUS_WIFI_ERR_FAILED;
                }
                s5_mutex_unlock(&s_bus_lock);
                if (stopped) {
                    if (started_fb) {
                        S5NetWifiCtrlReq sreq;
                        s5_gatt_memset(&sreq, 0u, (uint32_t)sizeof(sreq));
                        sreq.mode = S5_NET_WIFI_MODE_STOP;
                        (void)s5_net_wifi_ctrl(&sreq);
                    }
                    return;
                }
            }
            should_notify = 1;
        } else if (op == BUS_WIFI_CMD_STOP) {
            s5_mutex_lock(&s_bus_lock);
            b->wifi_starting    = 0u;
            b->wifi_want_ch     = 0u;
            uint8_t was_fb      = b->wifi_fb_ap_owned;
            b->wifi_fb_ap_owned = 0u;
            b->wifi_fb_ch       = 0u;
            b->wifi_fb_perf     = 0u;
            b->wifi_fb_seen_up  = 0u;
            b->wifi_fb_start_ms = 0u;
            s5_mutex_unlock(&s_bus_lock);

            uint8_t stop_gal = (cmd_flags & BUS_WIFI_CF_STOP_GAL) ? 1u : 0u;
            if (gal && gal->remote_stop) (void)gal->remote_stop(stop_gal);
            if (was_fb) {
                S5NetWifiCtrlReq req;
                s5_gatt_memset(&req, 0u, (uint32_t)sizeof(req));
                req.mode = S5_NET_WIFI_MODE_STOP;
                (void)s5_net_wifi_ctrl(&req);
            }
            should_notify = 1;
        }
    }

    int need_fb_creds = 0;
    s5_mutex_lock(&s_bus_lock);
    if (!b->bus_active) { s5_mutex_unlock(&s_bus_lock); return; }
    int do_work = (b->wifi_starting || should_notify || refresh_snap || check_change || b->wifi_err_code == BUS_WIFI_ERR_FAILED);
    need_fb_creds = b->wifi_fb_ap_owned ? 1 : 0;
    s5_mutex_unlock(&s_bus_lock);
    if (!do_work) return;

    if (need_fb_creds && fb_ssid[0] == '\0')
        bus_wifi_ensure_fb_creds(b, fb_ssid, fb_psk);

    S5GaliosWifiInfo gi;
    s5_gatt_memset(&gi, 0u, (uint32_t)sizeof(gi));
    int has_gi = (gal && gal->get_wifi_info && gal->get_wifi_info(&gi) == 0) ? 1 : 0;

    S5NetStatus ns;
    s5_gatt_memset(&ns, 0u, (uint32_t)sizeof(ns));
    int has_ns  = (s5_net_get_status(&ns) == 0) ? 1 : 0;
    int wifi_up = (has_ns && ns.wifi_up && ns.ipv4_be != 0u) ? 1 : 0;

    s5_mutex_lock(&s_bus_lock);
    if (!b->bus_active) { s5_mutex_unlock(&s_bus_lock); return; }
    if (!b->wifi_starting && b->wifi_err_code != BUS_WIFI_ERR_NONE && wifi_up) {
        b->wifi_err_code = BUS_WIFI_ERR_NONE;
        should_notify    = 1;
    }
    if (b->wifi_starting) {
        int ready = 0;
        if (wifi_up && (int32_t)(now_ms - b->wifi_min_ready_ms) >= 0) {
            uint8_t ap_active = has_gi ? ((gi.flags & S5_GAL_WIFI_F_AP_ACTIVE) ? 1u : 0u)
                                       : b->wifi_fb_ap_owned;
            uint8_t cur_ch    = has_gi ? gi.channel : b->wifi_fb_ch;
            if (ap_active && bus_is_ap_iface(&ns) && (b->wifi_want_ch == 0u || cur_ch == b->wifi_want_ch))
                ready = 1;
        }
        if (ready) {
            b->wifi_starting = 0u;
            b->wifi_want_ch  = 0u;
            should_notify    = 1;
        } else if ((int32_t)(now_ms - b->wifi_start_ms) >= (int32_t)BUS_WIFI_START_TIMEOUT_MS) {
            b->wifi_starting    = 0u;
            b->wifi_want_ch     = 0u;
            b->wifi_fb_ap_owned = 0u;
            b->wifi_fb_ch       = 0u;
            b->wifi_fb_perf     = 0u;
            b->wifi_fb_seen_up  = 0u;
            b->wifi_fb_start_ms = 0u;
            b->wifi_err_code    = BUS_WIFI_ERR_FAILED;
            should_notify       = 1;
        }
    }
    if (!b->wifi_starting && b->wifi_fb_ap_owned) {
        if (wifi_up && bus_is_ap_iface(&ns)) {
            b->wifi_fb_seen_up = 1u;
        } else if (wifi_up && !bus_is_ap_iface(&ns) &&
                   (b->wifi_fb_seen_up || (int32_t)(now_ms - b->wifi_fb_start_ms) >= 4000)) {
            b->wifi_fb_ap_owned = 0u;
            b->wifi_fb_ch       = 0u;
            b->wifi_fb_perf     = 0u;
            b->wifi_fb_seen_up  = 0u;
            b->wifi_fb_start_ms = 0u;
        } else if (b->wifi_fb_seen_up && !wifi_up) {
            b->wifi_fb_ap_owned = 0u;
            b->wifi_fb_ch       = 0u;
            b->wifi_fb_perf     = 0u;
            b->wifi_fb_seen_up  = 0u;
            b->wifi_fb_start_ms = 0u;
        }
    }
    if (should_notify || refresh_snap || check_change) {
        uint8_t tmp[80];
        uint32_t n = bus_wifi_build_pkt_locked(b, tmp, gal, has_gi, &gi, has_ns, &ns, fb_ssid, fb_psk);
        if (n > (uint32_t)sizeof(b->wifi_pkt_buf)) n = (uint32_t)sizeof(b->wifi_pkt_buf);
        int changed = (b->wifi_pkt_len != n) ? 1 : 0;
        if (!changed) {
            for (uint32_t ci = 0u; ci < n; ++ci) {
                if (b->wifi_pkt_buf[ci] != tmp[ci]) { changed = 1; break; }
            }
        }
        if (should_notify || refresh_snap || (check_change && changed)) {
            s5_gatt_memcpy(b->wifi_pkt_buf, tmp, n);
            b->wifi_pkt_len = n;
        }
        if ((should_notify || (check_change && changed)) && b->gatt.connected) {
            if (b->wifi_use_tunnel) {
                uint8_t tun[82];
                tun[0] = BUS_WIFI_TUNNEL_M0;
                tun[1] = BUS_WIFI_TUNNEL_M1;
                s5_gatt_memcpy(tun + 2u, b->wifi_pkt_buf, b->wifi_pkt_len);
                (void)s5_gatt_notify(&b->gatt, BUS_CH_STATUS, tun, 2u + b->wifi_pkt_len);
            } else {
                (void)s5_gatt_notify(&b->gatt, BUS_CH_WIFI_CTRL, b->wifi_pkt_buf, b->wifi_pkt_len);
            }
        }
    }
    s5_mutex_unlock(&s_bus_lock);
    bus_flush_outbox(b);
}

static void bus_wifi_deferred_job(void *ctx) {
    (void)ctx;
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return;
    int has_cmd = 0, active = 0;
    uint8_t op = 0u, fl = 0u, seq = 0u;
    s5_mutex_lock(&s_bus_lock);
    b->wifi_job_pend = 0u;
    active = b->bus_active ? 1 : 0;
    if (active && b->wifi_cmd_pend) {
        has_cmd = 1;
        op = b->wifi_cmd_op; fl = b->wifi_cmd_flags; seq = b->wifi_cmd_seq;
        b->wifi_cmd_pend = 0u;
    }
    s5_mutex_unlock(&s_bus_lock);
    if (active && has_cmd)
        bus_wifi_process_ui(b, s5_sys_tick_ms(), 1, op, fl, seq, 0, 0);
    bus_release_ctx();
}


static void bus_schedule_wifi_job_locked(S5BleBusCtx *b) {
    if (b->wifi_job_pend) return;
    b->wifi_job_pend = 1u;
    if (s5_sched_post_deferred(0u, S5_SCHED_PRIO_NORMAL, bus_wifi_deferred_job, 0) != S5_OK)
        b->wifi_job_pend = 0u;
}

/* ============================================================================
 * GATT Server Callbacks (invoked under s_bus_lock — NEVER unlock s_bus_lock!)
 * ============================================================================ */

static int bus_gatt_on_read(void *user_ctx, uint16_t char_id, uint8_t *out, uint32_t cap) {
    S5BleBusCtx *b = (S5BleBusCtx *)user_ctx;
    if (!b || !out) return 0;
    if (char_id == BUS_CH_WIFI_CTRL && cap >= 16u) {
        if (b->wifi_pkt_len >= 16u && b->wifi_pkt_len <= cap) {
            s5_gatt_memcpy(out, b->wifi_pkt_buf, b->wifi_pkt_len);
            return (int)b->wifi_pkt_len;
        }
        s5_gatt_memset(out, 0u, 16u);
        out[0] = BUS_WIFI_PROTO_VER;
        out[1] = BUS_WIFI_ST_OFF;
        b->wifi_snap_dirty = 1u;
        return 16;
    }
    if (char_id == BUS_CH_STATUS && cap >= 8u) {
        if (b->cam_status_valid) {
            s5_gatt_memcpy(out, b->cam_status_cache, 8u);
            return 8;
        }
        s5_gatt_memset(out, 0u, 8u);
        out[0] = 1u;
        out[2] = (b->gatt.conn_interval >= 160u) ? 1u : 0u;
        return 8;
    }
    return 0;
}

static void bus_gatt_on_write(void *user_ctx, uint16_t char_id, const uint8_t *data,
                              uint32_t len, int is_cmd) {
    S5BleBusCtx *b = (S5BleBusCtx *)user_ctx;
    (void)is_cmd;
    if (!b || !data || len == 0u) return;

    if (char_id == BUS_CH_GPS_FIX) {
        bus_queue_rx_locked(b, S5_BLE_EP_GPS, 0u, 0u, data, len);
    } else if (char_id == BUS_CH_TIME_SYNC) {
        if (len == 6u && data[0] == BUS_WIFI_TUNNEL_M0 && data[1] == BUS_WIFI_TUNNEL_M1 &&
            data[2] == BUS_WIFI_PROTO_VER) {
            b->wifi_use_tunnel = 1u;
            b->wifi_cmd_op     = data[3];
            b->wifi_cmd_flags  = data[4];
            b->wifi_cmd_seq    = data[5];
            b->wifi_cmd_pend   = 1u;
            bus_schedule_wifi_job_locked(b);
            return;
        }
        if (len >= 6u && data[0] == S5_BLE_MUX_M0 && data[1] == S5_BLE_MUX_M1 &&
            data[2] == S5_BLE_MUX_VER) {
            uint8_t ep = data[3], seq = data[4], fl = data[5];
            const uint8_t *pay = data + 6u;
            uint32_t plen = len - 6u;
            if (ep == S5_BLE_EP_SYS) {
                bus_handle_sys_frame_locked(b, seq, pay, plen);
            } else {
                int idx = bus_ep_find_locked(b, ep);
                if (idx >= 0 && b->eps[idx].ops.on_rx) {
                    bus_queue_rx_locked(b, ep, seq, fl, pay, plen);
                } else {
                    (void)bus_send_mux_locked(b, ep, seq, S5_BLE_F_ERR_NO_EP, 0, 0u);
                }
            }
            return;
        }
        bus_queue_rx_locked(b, S5_BLE_EP_TIME, 0u, 0u, data, len);
    } else if (char_id == BUS_CH_WIFI_CTRL) {
        if (len >= 4u && data[0] == BUS_WIFI_PROTO_VER) {
            b->wifi_use_tunnel = 0u;
            b->wifi_cmd_op     = data[1];
            b->wifi_cmd_flags  = data[2];
            b->wifi_cmd_seq    = data[3];
            b->wifi_cmd_pend   = 1u;
            bus_schedule_wifi_job_locked(b);
        }
    }
}

static void bus_gatt_on_conn(void *user_ctx, uint32_t ev, uint32_t arg) {
    S5BleBusCtx *b = (S5BleBusCtx *)user_ctx;
    if (!b) return;
    if (ev == S5_GATT_EV_CONNECTED) {
        b->conn_ms         = s5_sys_tick_ms();
        b->cp_armed        = 1u;
        b->wifi_use_tunnel = 0u;
        b->wifi_snap_dirty = 1u;
        b->wifi_poll_div   = 0u;
        bus_queue_link_ev_locked(b, S5_BLE_EV_CONNECTED, arg);
    } else if (ev == S5_GATT_EV_DISCONNECTED) {
        b->cp_armed        = 0u;
        b->wifi_use_tunnel = 0u;
        b->wifi_poll_div   = 0u;
        bus_queue_link_ev_locked(b, S5_BLE_EV_DISCONNECTED, arg);
        if (b->bus_active)
            bus_request_adv_locked(b, 0);
    } else if (ev == S5_GATT_EV_MTU_CHANGED) {
        bus_queue_link_ev_locked(b, S5_BLE_EV_MTU_CHANGED, arg);
    } else if (ev == S5_GATT_EV_CONN_UPDATED) {
        bus_queue_link_ev_locked(b, S5_BLE_EV_CONN_UPDATED, arg);
    } else if (ev == S5_GATT_EV_CP_RSP) {
        bus_queue_link_ev_locked(b, S5_BLE_EV_CP_RSP, arg);
    }
}

/* Refresh CAM_STATUS cache outside s_bus_lock (used once on connect if plugin provides on_read). */
static __attribute__((noinline)) void bus_refresh_status_cache(S5BleBusCtx *b) {
    int (*rd_cb)(void *, uint8_t, uint8_t *, uint32_t) = 0;
    void *rd_ctx = 0;
    int slot = -1;
    s5_mutex_lock(&s_bus_lock);
    slot = bus_ep_find_locked(b, S5_BLE_EP_CAM_STATUS);
    if (slot >= 0 && b->eps[slot].ops.on_read) {
        rd_cb  = b->eps[slot].ops.on_read;
        rd_ctx = b->eps[slot].ctx;
        b->eps[slot].inflight++;
    } else {
        slot = -1;
    }
    s5_mutex_unlock(&s_bus_lock);
    if (slot >= 0) {
        uint8_t tmp[8];
        int n = rd_cb(rd_ctx, S5_BLE_EP_CAM_STATUS, tmp, 8u);
        s5_mutex_lock(&s_bus_lock);
        if (n == 8 && b->eps[slot].used) {
            s5_gatt_memcpy(b->cam_status_cache, tmp, 8u);
            b->cam_status_valid = 1u;
        }
        b->eps[slot].inflight--;
        s5_mutex_unlock(&s_bus_lock);
    }
}

/* Drain RX & link events strictly OUTSIDE s_bus_lock and s_bus_ctrl_lock. */
static __attribute__((noinline)) void bus_drain_events(S5BleBusCtx *b) {
    for (;;) {
        S5BleRxItem rx;
        int has_rx = 0, slot = -1;
        void (*rx_cb)(void *, uint8_t, uint8_t, uint8_t, const uint8_t *, uint16_t) = 0;
        void *rx_ctx = 0;

        s5_mutex_lock(&s_bus_lock);
        if (b->rx_tail != b->rx_head) {
            has_rx = 1;
            rx = b->rx_q[b->rx_tail];
            b->rx_tail = (uint8_t)((b->rx_tail + 1u) % BUS_RX_Q_CAP);
            int idx = bus_ep_find_locked(b, rx.ep_id);
            if (idx >= 0 && b->eps[idx].ops.on_rx) {
                slot   = idx;
                rx_cb  = b->eps[idx].ops.on_rx;
                rx_ctx = b->eps[idx].ctx;
                b->eps[slot].inflight++;
            }
        }
        s5_mutex_unlock(&s_bus_lock);
        if (!has_rx) break;
        if (slot < 0) continue;
        rx_cb(rx_ctx, rx.ep_id, rx.seq, rx.flags, rx.data, rx.len);
        s5_mutex_lock(&s_bus_lock);
        b->eps[slot].inflight--;
        s5_mutex_unlock(&s_bus_lock);
    }

    int refresh_status = 0;
    for (;;) {
        S5BleLinkEv lev;
        int has_ev = 0;
        s5_mutex_lock(&s_bus_lock);
        if (b->link_tail != b->link_head) {
            lev = b->link_q[b->link_tail];
            b->link_tail = (uint8_t)((b->link_tail + 1u) % BUS_LINK_Q_CAP);
            has_ev = 1;
        }
        s5_mutex_unlock(&s_bus_lock);
        if (!has_ev) break;
        if (lev.ev == S5_BLE_EV_CONNECTED) refresh_status = 1;
        for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
            void (*lcb)(void *, uint32_t, uint32_t) = 0;
            void *lctx = 0;
            s5_mutex_lock(&s_bus_lock);
            if (b->eps[i].used && b->eps[i].ops.on_link) {
                lcb  = b->eps[i].ops.on_link;
                lctx = b->eps[i].ctx;
                b->eps[i].inflight++;
            }
            s5_mutex_unlock(&s_bus_lock);
            if (lcb) {
                lcb(lctx, lev.ev, lev.arg);
                s5_mutex_lock(&s_bus_lock);
                b->eps[i].inflight--;
                s5_mutex_unlock(&s_bus_lock);
            }
        }
    }
    if (refresh_status) bus_refresh_status_cache(b);
}

/* ============================================================================
 * BT Event Callback & 500 ms Cooperative Timer (only while bus_active == 1)
 * ============================================================================ */

static void bus_bt_ev_cb(void *ctx, uint32_t ev_type, const void *data, uint32_t len) {
    (void)ctx;
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return;
    s5_mutex_lock(&s_bus_lock);
    if (b->bus_active) {
        if (ev_type == S5_BT_EV_STATUS && data && len >= (uint32_t)sizeof(S5BtStatus)) {
            const S5BtStatus *st = (const S5BtStatus *)data;
            if (st->ready) {
                b->bt_seen_ready = 1u;
                b->bt_retries    = 0u;
                if (!st->advertising && !b->gatt.connected)
                    bus_request_adv_locked(b, 0);
            } else {
                if (b->gatt.connected) {
                    bus_reset_gatt_link_locked(b);
                    b->cp_armed        = 0u;
                    b->wifi_use_tunnel = 0u;
                    b->tx_head         = 0u;
                    b->tx_tail         = 0u;
                    b->adv_pend        = 0u;
                    b->wifi_poll_div   = 0u;
                    bus_queue_link_ev_locked(b, S5_BLE_EV_DISCONNECTED, 0x16u);
                }
                if (b->bt_seen_ready) {
                    b->bt_seen_ready = 0u;
                    b->bt_retry_ms   = s5_sys_tick_ms();
                    b->bt_retries    = 0u;
                }
            }
        } else if (ev_type == S5_BT_EV_HCI_RX && data && len > 0u) {
            s5_gatt_on_hci_rx(&b->gatt, (const uint8_t *)data, len);
        }
    }
    s5_mutex_unlock(&s_bus_lock);
    bus_flush_outbox(b);
    bus_drain_events(b);
    bus_release_ctx();
}


/* MUST be called while holding s_bus_ctrl_lock.
 * Does NOT call bus_drain_events() — caller drains strictly AFTER unlocking s_bus_ctrl_lock! */
static void bus_stop_hardware_ctrl_locked(S5BleBusCtx *b, int notify_stopped) {
    uint8_t was_bt = 0u, was_net = 0u, was_lease = 0u, was_fb_ap = 0u;
    int32_t cb_id = -1;
    S5SchedHandle tmr = S5_SCHED_INVALID_HANDLE;
    uint16_t conn_h = 0xFFFFu;
    uint8_t was_conn = 0u;

    s5_mutex_lock(&s_bus_lock);
    b->bus_active = 0u;
    was_bt    = b->bt_held;    b->bt_held    = 0u;
    was_net   = b->net_held;   b->net_held   = 0u;
    was_lease = b->lease_held; b->lease_held = 0u;
    was_fb_ap = b->wifi_fb_ap_owned;
    b->wifi_fb_ap_owned = 0u;
    b->wifi_fb_ch       = 0u;
    b->wifi_fb_perf     = 0u;
    cb_id     = b->bt_cb_id;   b->bt_cb_id   = -1;
    tmr       = b->timer;      b->timer      = S5_SCHED_INVALID_HANDLE;
    was_conn  = b->gatt.connected;
    conn_h    = b->gatt.conn_handle;
    b->adv_slow     = 0u;
    b->adv_start_ms = 0u;
    b->adv_pend     = 0u;
    b->tx_head      = 0u;
    b->tx_tail      = 0u;
    b->cp_armed     = 0u;
    b->bt_retries       = 0u;
    b->bt_seen_ready    = 0u;
    b->wifi_poll_div    = 0u;
    b->cam_status_valid = 0u;
    bus_reset_gatt_link_locked(b);
    bus_wifi_clear_locked(b);
    if (notify_stopped)
        bus_queue_link_ev_locked(b, S5_BLE_EV_BUS_STOPPED, 0u);
    s5_mutex_unlock(&s_bus_lock);

    if (cb_id >= 0) (void)s5_bt_unregister_cb(cb_id);
    if (tmr != S5_SCHED_INVALID_HANDLE) (void)s5_sched_del_timer(tmr);
    if (was_bt) {
        BUS_CORE_BT_ENTER(sv);
        if (was_conn && conn_h != 0xFFFFu) {
            uint8_t disc[7] = {
                0x01u, 0x06u, 0x04u, 0x03u,
                (uint8_t)(conn_h & 0xFFu),
                (uint8_t)((conn_h >> 8) & 0xFFu),
                0x13u
            };
            (void)s5_bt_hci_send(disc, 7u);
        }
        (void)s5_bt_adv_stop();
        (void)s5_bt_set_enabled(0, 0u);
        BUS_CORE_BT_LEAVE(sv);
    }
    if (was_lease) {
        BUS_CORE_BT_ENTER(sv);
        (void)s5_bt_lease_release();
        BUS_CORE_BT_LEAVE(sv);
    }
    if (was_fb_ap) {
        S5NetWifiCtrlReq req;
        s5_gatt_memset(&req, 0u, (uint32_t)sizeof(req));
        req.mode = S5_NET_WIFI_MODE_STOP;
        (void)s5_net_wifi_ctrl(&req);
    }
    if (was_net) (void)s5_net_set_enabled(0);
}

static void bus_timer_step(S5BleBusCtx *b, uint32_t now_ms) {
    int fused = 0, need_bt_retry = 0, retry_failed = 0;
    int wifi_has_cmd = 0, wifi_refresh = 0, wifi_starting = 0, wifi_err = 0, wifi_check_chg = 0;
    uint8_t wifi_op = 0u, wifi_fl = 0u, wifi_seq = 0u;
    uint8_t bt_held = 0u, connected = 0u, bt_retries = 0u;
    uint32_t bt_retry_ms = 0u;

    s5_mutex_lock(&s_bus_lock);
    if (!b->bus_active) {
        s5_mutex_unlock(&s_bus_lock);
        return;
    }
    if (b->net_held && !s5_net_is_enabled()) {
        fused = 1;
    } else {
        bt_held     = b->bt_held;
        connected   = b->gatt.connected;
        bt_retries  = b->bt_retries;
        bt_retry_ms = b->bt_retry_ms;
        if (bt_held && !connected && !b->adv_slow && b->adv_start_ms != 0u) {
            if ((int32_t)(now_ms - b->adv_start_ms) >= (int32_t)BUS_ADV_SLOW_DELAY_MS)
                bus_request_adv_locked(b, 1);
        }
        if (connected && b->cp_armed && (int32_t)(now_ms - b->conn_ms) >= (int32_t)BUS_CP_REQ_DELAY_MS) {
            b->cp_armed = 0u;
            bus_req_conn_params_locked(b);
        }
        if (b->wifi_cmd_pend) {
            wifi_has_cmd = 1;
            wifi_op  = b->wifi_cmd_op;
            wifi_fl  = b->wifi_cmd_flags;
            wifi_seq = b->wifi_cmd_seq;
            b->wifi_cmd_pend = 0u;
        }
        if (b->wifi_snap_dirty) {
            wifi_refresh = 1;
            b->wifi_snap_dirty = 0u;
        }
        wifi_starting = b->wifi_starting ? 1 : 0;
        wifi_err      = (b->wifi_err_code == BUS_WIFI_ERR_FAILED) ? 1 : 0;
        if (connected && !wifi_has_cmd && !wifi_starting && !wifi_refresh) {
            b->wifi_poll_div++;
            if (b->wifi_poll_div >= 2u) {
                b->wifi_poll_div = 0u;
                wifi_check_chg   = 1;
            }
        }
    }
    s5_mutex_unlock(&s_bus_lock);

    /* Cold-boot /dev/stpbt & BUSY-release retry strictly OUTSIDE s_bus_lock */
    if (!fused && !connected) {
        S5BtStatus bst;
        if (s5_bt_get_status(&bst) == 0 && !bst.ready && bst.last_err != S5_BT_ERR_NO_DAEMON) {
            uint32_t wait_ms;
            if (bt_retries >= BUS_BT_RETRY_MAX) {
                wait_ms = 10000u;
            } else if (bst.last_err != S5_BT_ERR_NONE || !bt_held) {
                wait_ms = BUS_BT_RETRY_MS;
            } else {
                wait_ms = BUS_BT_INIT_GRACE_MS;
            }
            if ((int32_t)(now_ms - bt_retry_ms) >= (int32_t)wait_ms) {
                need_bt_retry = 1;
            }
        }
    }
    if (need_bt_retry) {
        s5_mutex_lock(&s_bus_ctrl_lock);
        s5_mutex_lock(&s_bus_lock);
        int still_ok = (b->bus_active && !b->gatt.connected) ? 1 : 0;
        if (still_ok) {
            b->bt_retry_ms = now_ms;
            if (b->bt_retries < BUS_BT_RETRY_MAX) b->bt_retries++;
        }
        s5_mutex_unlock(&s_bus_lock);
        if (still_ok) {
            BUS_CORE_BT_ENTER(sv);
            s5_mutex_lock(&s_bus_lock);
            uint8_t cur_held = b->bt_held;
            s5_mutex_unlock(&s_bus_lock);
            if (cur_held) {
                if (s5_bt_set_enabled(0, 0u) == S5_NET_OK) {
                    s5_mutex_lock(&s_bus_lock);
                    b->bt_held = 0u;
                    cur_held   = 0u;
                    s5_mutex_unlock(&s_bus_lock);
                }
            }
            if (!cur_held) {
                int erc = s5_bt_set_enabled(1, S5_BT_FLAG_FORCE_WMT);
                if (erc == S5_NET_OK) {
                    s5_mutex_lock(&s_bus_lock);
                    b->bt_held = 1u;
                    s5_mutex_unlock(&s_bus_lock);
                } else if (erc != S5_NET_ERR_BUSY && erc != S5_NET_ERR_FULL) {
                    retry_failed = 1;
                }
                /* On S5_NET_ERR_BUSY / S5_NET_ERR_FULL, keep bus_active alive and retry automatically */
            }
            BUS_CORE_BT_LEAVE(sv);
        }
        if (retry_failed) {
            s5_mutex_lock(&s_bus_lock);
            for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) b->eps[i].active = 0u;
            s5_mutex_unlock(&s_bus_lock);
            bus_stop_hardware_ctrl_locked(b, 1);
        }
        s5_mutex_unlock(&s_bus_ctrl_lock);
        if (retry_failed) {
            bus_drain_events(b);
            return;
        }
    }

    if (fused) {
        int stopped = 0;
        s5_mutex_lock(&s_bus_ctrl_lock);
        if (!__atomic_load_n(&s_bus_shutting_down, __ATOMIC_ACQUIRE)) {
            s5_mutex_lock(&s_bus_lock);
            if (b->bus_active) {
                for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) b->eps[i].active = 0u;
                stopped = 1;
            }
            s5_mutex_unlock(&s_bus_lock);
            if (stopped)
                bus_stop_hardware_ctrl_locked(b, 1);
        }
        s5_mutex_unlock(&s_bus_ctrl_lock);
        if (stopped)
            bus_drain_events(b); /* strictly outside s_bus_ctrl_lock! */
        return;
    }

    bus_flush_outbox(b);
    if (wifi_has_cmd || wifi_starting || wifi_refresh || wifi_err || wifi_check_chg)
        bus_wifi_process_ui(b, now_ms, wifi_has_cmd, wifi_op, wifi_fl, wifi_seq, wifi_refresh, wifi_check_chg);
}

static void bus_timer_cb(void *ctx, uint32_t tick_ms) {
    (void)ctx;
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return;
    bus_timer_step(b, tick_ms ? tick_ms : s5_sys_tick_ms());
    bus_release_ctx();
}


static int bus_start_hardware(S5BleBusCtx *b) {
    int acquired_lease = 0, acquired_net = 0, acquired_bt = 0;
    int32_t cb_id = -1;
    S5SchedHandle tmr = S5_SCHED_INVALID_HANDLE;
    BUS_CORE_BT_ENTER(sv);

    int rc = s5_bt_lease_acquire(S5_BT_LEASE_SHARED, "blebus");
    if (rc != S5_NET_OK) { BUS_CORE_BT_LEAVE(sv); return rc; }
    acquired_lease = 1;

    rc = s5_net_set_enabled(1);
    if (rc != S5_NET_OK) goto fail;
    acquired_net = 1;

    cb_id = s5_bt_register_cb(bus_bt_ev_cb, 0);
    if (cb_id < 0) { rc = cb_id; goto fail; }

    rc = s5_bt_set_enabled(1, S5_BT_FLAG_FORCE_WMT);
    if (rc != S5_NET_OK) goto fail;
    acquired_bt = 1;

    tmr = s5_sched_add_timer(BUS_TIMER_PERIOD_MS, bus_timer_cb, 0);
    if (tmr == S5_SCHED_INVALID_HANDLE) { rc = S5_NET_ERR_FULL; goto fail; }

    S5BtStatus bst;
    s5_gatt_memset(&bst, 0u, (uint32_t)sizeof(bst));
    int bt_rdy = (s5_bt_get_status(&bst) == 0 && bst.ready && !bst.advertising) ? 1 : 0;

    s5_mutex_lock(&s_bus_lock);
    bus_derive_dev_name_locked(b);
    s5_gatt_init(&b->gatt, b->dev_name, k_bus_svc_le, k_bus_chars, 4u,
                 bus_hci_tx_queued, b, bus_gatt_on_read, bus_gatt_on_write, bus_gatt_on_conn, b);
    b->bt_cb_id    = cb_id;
    b->timer       = tmr;
    b->lease_held  = 1u;
    b->net_held    = 1u;
    b->bt_held     = 1u;
    b->bus_active  = 1u;
    b->bt_retries    = 0u;
    b->bt_seen_ready = bst.ready ? 1u : 0u;
    b->bt_retry_ms   = s5_sys_tick_ms();
    if (bt_rdy) bus_request_adv_locked(b, 0);
    s5_mutex_unlock(&s_bus_lock);

    BUS_CORE_BT_LEAVE(sv);
    bus_flush_outbox(b);
    return 0;

fail:
    if (tmr != S5_SCHED_INVALID_HANDLE) (void)s5_sched_del_timer(tmr);
    if (acquired_bt) (void)s5_bt_set_enabled(0, 0u);
    if (cb_id >= 0) (void)s5_bt_unregister_cb(cb_id);
    if (acquired_net) (void)s5_net_set_enabled(0);
    if (acquired_lease) (void)s5_bt_lease_release();
    BUS_CORE_BT_LEAVE(sv);
    return rc;
}

/* ============================================================================
 * Public Core & S5_SVC_BLEBUS v1 API
 * ============================================================================ */

void s5_ble_bus_init(void) {
    s_bus = 0;
    s5_mutex_init(&s_bus_lock);
    s5_mutex_init(&s_bus_tx_lock);
    s5_mutex_init(&s_bus_ctrl_lock);
    __atomic_store_n(&s_bus_users, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_bus_shutting_down, 0u, __ATOMIC_RELEASE);
}

void s5_ble_bus_shutdown(void) {
    __atomic_store_n(&s_bus_shutting_down, 1u, __ATOMIC_RELEASE);
    s5_mutex_lock(&s_bus_ctrl_lock);
    s5_mutex_lock(&s_bus_lock);
    S5BleBusCtx *b = s_bus;
    s_bus = 0; /* Detach immediately so no new caller can observe b */
    s5_mutex_unlock(&s_bus_lock);
    if (b)
        bus_stop_hardware_ctrl_locked(b, 0);
    s5_mutex_unlock(&s_bus_ctrl_lock); /* Unlock BEFORE waiting for s_bus_users to prevent deadlock! */

    if (b) {
        uint32_t w = 0u;
        while (__atomic_load_n(&s_bus_users, __ATOMIC_ACQUIRE) > 0u && w < 500u) {
            s5_yield_ms(2u);
            w += 2u;
        }
        /* NEVER free b if an in-flight user is still referencing it! */
        if (__atomic_load_n(&s_bus_users, __ATOMIC_ACQUIRE) == 0u)
            s5_heap_free(b);
    }
    /* Keep s_bus_shutting_down = 1 until next s5_ble_bus_init() */
}

/* Strictly pure-RAM 0 ms teardown for dram_sleep (0x0644F9BE) */
void s5_ble_bus_shutdown_poweroff(void) {
    __atomic_store_n(&s_bus_shutting_down, 1u, __ATOMIC_RELEASE);
    s_bus = 0;
}

void s5_ble_bus_release_owner(int32_t owner_slot) {
    if (owner_slot < 0) return;
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return;

    int removed_any = 0;
    s5_mutex_lock(&s_bus_ctrl_lock);
    s5_mutex_lock(&s_bus_lock);
    for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
        if (b->eps[i].used &&
            ((int32_t)b->eps[i].owner_slot == owner_slot ||
             bus_cb_owned_by((const void *)b->eps[i].ops.on_rx, owner_slot) ||
             bus_cb_owned_by((const void *)b->eps[i].ops.on_read, owner_slot) ||
             bus_cb_owned_by((const void *)b->eps[i].ops.on_link, owner_slot))) {
            b->eps[i].used        = 0u;
            b->eps[i].ep_id       = 0u;
            b->eps[i].active      = 0u;
            b->eps[i].ctx         = 0;
            b->eps[i].ops.on_rx   = 0;
            b->eps[i].ops.on_read = 0;
            b->eps[i].ops.on_link = 0;
            /* Keep owner_slot until inflight == 0 below so we wait accurately */
            removed_any = 1;
        }
    }
    int need_stop = (removed_any && b->bus_active && bus_active_ep_count_locked(b) == 0u) ? 1 : 0;
    s5_mutex_unlock(&s_bus_lock);

    if (need_stop)
        bus_stop_hardware_ctrl_locked(b, 0);
    s5_mutex_unlock(&s_bus_ctrl_lock);

    /* Wait bounded for ALL per-slot callbacks belonging to owner_slot to finish */
    for (uint32_t w = 0u; w < 500u; w += 2u) {
        uint32_t busy = 0u;
        s5_mutex_lock(&s_bus_lock);
        for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
            if (!b->eps[i].used && (int32_t)b->eps[i].owner_slot == owner_slot) {
                if (b->eps[i].inflight > 0u) busy = 1u;
                else b->eps[i].owner_slot = -1;
            }
        }
        s5_mutex_unlock(&s_bus_lock);
        if (!busy) break;
        s5_yield_ms(2u);
    }
    bus_release_ctx();
}

int s5_ble_bus_is_owner_busy(int32_t owner_slot) {
    if (owner_slot < 0) return 0;
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return 0;
    int busy = 0;
    s5_mutex_lock(&s_bus_lock);
    for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
        if ((int32_t)b->eps[i].owner_slot == owner_slot && b->eps[i].inflight > 0u) {
            busy = 1;
            break;
        }
    }
    s5_mutex_unlock(&s_bus_lock);
    bus_release_ctx();
    return busy;
}

int s5_ble_bus_register_ep(uint8_t ep_id, const S5BleEpOps *ops, void *ctx) {
    if (ep_id == S5_BLE_EP_SYS || ep_id == S5_BLE_EP_WIFI || ep_id >= 0x80u)
        return S5_NET_ERR_INVAL;
    int32_t owner = bus_resolve_owner((uintptr_t)__builtin_return_address(0));
    S5BleBusCtx *b = bus_acquire_ctx(1);
    if (!b) return S5_NET_ERR_FULL;

    int rc = S5_NET_ERR_FULL;
    s5_mutex_lock(&s_bus_lock);
    int idx = bus_ep_find_locked(b, ep_id);
    if (idx >= 0) {
        if ((int32_t)b->eps[idx].owner_slot != owner) {
            rc = S5_NET_ERR_BUSY;
        } else {
            if (ops) b->eps[idx].ops = *ops;
            else s5_gatt_memset(&b->eps[idx].ops, 0u, (uint32_t)sizeof(S5BleEpOps));
            b->eps[idx].ctx = ctx;
            rc = S5_NET_OK;
        }
    } else {
        for (uint32_t i = 0u; i < S5_BLE_BUS_MAX_EPS; ++i) {
            if (!b->eps[i].used && b->eps[i].inflight == 0u) {
                b->eps[i].used       = 1u;
                b->eps[i].ep_id      = ep_id;
                b->eps[i].active     = 0u;
                b->eps[i].owner_slot = (int8_t)owner;
                if (ops) b->eps[i].ops = *ops;
                else s5_gatt_memset(&b->eps[i].ops, 0u, (uint32_t)sizeof(S5BleEpOps));
                b->eps[i].ctx = ctx;
                rc = S5_NET_OK;
                break;
            }
        }
    }
    s5_mutex_unlock(&s_bus_lock);
    bus_release_ctx();
    return rc;
}

int s5_ble_bus_unregister_ep(uint8_t ep_id) {
    int32_t owner = bus_resolve_owner((uintptr_t)__builtin_return_address(0));
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return S5_NET_ERR_NOT_FOUND;

    int rc = S5_NET_ERR_NOT_FOUND;
    s5_mutex_lock(&s_bus_ctrl_lock);
    s5_mutex_lock(&s_bus_lock);
    int idx = bus_ep_find_locked(b, ep_id);
    int need_stop = 0;
    if (idx >= 0) {
        if ((int32_t)b->eps[idx].owner_slot != owner) {
            rc = S5_NET_ERR_BUSY;
        } else {
            b->eps[idx].used        = 0u;
            b->eps[idx].ep_id       = 0u;
            b->eps[idx].active      = 0u;
            b->eps[idx].ctx         = 0;
            b->eps[idx].ops.on_rx   = 0;
            b->eps[idx].ops.on_read = 0;
            b->eps[idx].ops.on_link = 0;
            if (b->eps[idx].inflight == 0u) b->eps[idx].owner_slot = -1;
            rc = S5_NET_OK;
            if (b->bus_active && bus_active_ep_count_locked(b) == 0u)
                need_stop = 1;
        }
    }
    s5_mutex_unlock(&s_bus_lock);
    if (need_stop) bus_stop_hardware_ctrl_locked(b, 0);
    s5_mutex_unlock(&s_bus_ctrl_lock);
    bus_release_ctx();
    return rc;
}

int s5_ble_bus_set_active(uint8_t ep_id, int active) {
    int32_t owner = bus_resolve_owner((uintptr_t)__builtin_return_address(0));
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return S5_NET_ERR_NOT_FOUND;

    int want = active ? 1 : 0;
    int need_start = 0, need_stop = 0;
    int rc = S5_NET_OK;

    s5_mutex_lock(&s_bus_ctrl_lock);
    if (__atomic_load_n(&s_bus_shutting_down, __ATOMIC_ACQUIRE)) {
        s5_mutex_unlock(&s_bus_ctrl_lock);
        bus_release_ctx();
        return S5_NET_ERR_DISABLED;
    }
    s5_mutex_lock(&s_bus_lock);
    int idx = bus_ep_find_locked(b, ep_id);
    if (idx < 0) {
        rc = S5_NET_ERR_NOT_FOUND;
    } else if ((int32_t)b->eps[idx].owner_slot != owner) {
        rc = S5_NET_ERR_BUSY;
    } else {
        uint8_t old_act = b->eps[idx].active;
        b->eps[idx].active = (uint8_t)want;
        uint32_t cnt = bus_active_ep_count_locked(b);
        if (want && !b->bus_active && cnt > 0u) need_start = 1;
        if (!want && old_act && b->bus_active && cnt == 0u) need_stop = 1;
    }
    s5_mutex_unlock(&s_bus_lock);

    if (rc == S5_NET_OK) {
        if (need_start) {
            rc = bus_start_hardware(b);
            if (rc != S5_NET_OK) {
                s5_mutex_lock(&s_bus_lock);
                int ri = bus_ep_find_locked(b, ep_id);
                if (ri >= 0 && (int32_t)b->eps[ri].owner_slot == owner)
                    b->eps[ri].active = 0u;
                s5_mutex_unlock(&s_bus_lock);
            }
        } else if (need_stop) {
            bus_stop_hardware_ctrl_locked(b, 0);
        }
    }
    s5_mutex_unlock(&s_bus_ctrl_lock);
    bus_release_ctx();
    return rc;
}

int s5_ble_bus_send(uint8_t ep_id, uint8_t seq, uint8_t flags,
                    const uint8_t *data, uint16_t len) {
    if (len > S5_BLE_BUS_MAX_PAYLOAD || (len > 0u && !data))
        return S5_NET_ERR_INVAL;
    int32_t owner = bus_resolve_owner((uintptr_t)__builtin_return_address(0));
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return S5_NET_ERR_DISABLED;

    int rc = S5_NET_ERR_DISABLED;
    s5_mutex_lock(&s_bus_lock);
    int idx = bus_ep_find_locked(b, ep_id);
    if (owner >= 0 && (idx < 0 || (int32_t)b->eps[idx].owner_slot != owner)) {
        rc = (idx < 0) ? S5_NET_ERR_NOT_FOUND : S5_NET_ERR_BUSY;
    } else {
        if ((flags & S5_BLE_SEND_RAW) != 0u && ep_id == S5_BLE_EP_CAM_STATUS && len == 8u) {
            s5_gatt_memcpy(b->cam_status_cache, data, 8u);
            b->cam_status_valid = 1u;
        }
        if (b->bus_active && b->gatt.connected) {
            if ((flags & S5_BLE_SEND_RAW) != 0u && ep_id == S5_BLE_EP_CAM_STATUS) {
                rc = s5_gatt_notify(&b->gatt, BUS_CH_STATUS, data, (uint32_t)len);
            } else {
                rc = (bus_send_mux_locked(b, ep_id, seq, flags, data, len) == 0) ? S5_NET_OK : S5_NET_ERR_FULL;
            }
        }
    }
    s5_mutex_unlock(&s_bus_lock);
    bus_flush_outbox(b);
    bus_release_ctx();
    return rc;
}

int s5_ble_bus_get_link_info(S5BleLinkInfo *out) {
    if (!out) return S5_NET_ERR_INVAL;
    s5_gatt_memset(out, 0u, (uint32_t)sizeof(*out));

    uint8_t lmode = S5_BT_LEASE_NONE;
    char ltag[S5_BT_LEASE_TAG_MAX];
    ltag[0] = '\0';
    (void)s5_bt_lease_get_owner(&lmode, ltag, (uint32_t)sizeof(ltag));

    S5BtStatus bst;
    s5_gatt_memset(&bst, 0u, (uint32_t)sizeof(bst));
    (void)s5_bt_get_status(&bst);

    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) {
        out->bt_ready    = bst.ready;
        out->bt_last_err = bst.last_err;
        if (lmode != S5_BT_LEASE_NONE) {
            out->lease_busy = 1u;
            s5_gatt_memcpy(out->lease_tag, ltag, 15u);
        }
        return S5_NET_OK;
    }
    s5_mutex_lock(&s_bus_lock);
    bus_derive_dev_name_locked(b);
    out->connected       = b->gatt.connected;
    out->advertising     = bst.advertising;
    out->adv_slow        = b->adv_slow;
    out->low_power       = b->lp_ble;
    out->bus_active      = b->bus_active;
    out->bt_ready        = bst.ready;
    out->cp_state        = b->gatt.conn_param_state;
    out->conn_interval   = b->gatt.conn_interval;
    out->conn_latency    = b->gatt.conn_latency;
    out->conn_timeout    = b->gatt.conn_timeout;
    out->att_mtu         = b->gatt.att_mtu;
    out->bt_last_err     = bst.last_err;
    out->active_ep_count = bus_active_ep_count_locked(b);
    out->conn_count      = b->gatt.conn_count;
    s5_gatt_memcpy(out->dev_name, b->dev_name, (uint32_t)sizeof(out->dev_name) - 1u);
    if (lmode == S5_BT_LEASE_EXCLUSIVE || (lmode == S5_BT_LEASE_SHARED && !b->lease_held)) {
        int is_self_blebus = (lmode == S5_BT_LEASE_SHARED &&
                              ltag[0] == 'b' && ltag[1] == 'l' && ltag[2] == 'e' &&
                              ltag[3] == 'b' && ltag[4] == 'u' && ltag[5] == 's' && ltag[6] == '\0');
        if (!is_self_blebus) {
            out->lease_busy = 1u;
            s5_gatt_memcpy(out->lease_tag, ltag, 15u);
        }
    }
    s5_mutex_unlock(&s_bus_lock);
    bus_release_ctx();
    return S5_NET_OK;
}

int s5_ble_bus_set_low_power(int low_power) {
    S5BleBusCtx *b = bus_acquire_ctx(1);
    if (!b) return S5_NET_ERR_FULL;
    s5_mutex_lock(&s_bus_lock);
    b->lp_ble = low_power ? 1u : 0u;
    if (b->bus_active && b->gatt.connected)
        bus_req_conn_params_locked(b);
    s5_mutex_unlock(&s_bus_lock);
    bus_flush_outbox(b);
    bus_release_ctx();
    return S5_NET_OK;
}

uint32_t s5_ble_bus_get_caps(uint32_t *out_active_mask) {
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) {
        if (out_active_mask) *out_active_mask = (1u << S5_BLE_EP_SYS);
        return (1u << S5_BLE_EP_SYS) | (1u << S5_BLE_EP_WIFI);
    }
    uint32_t reg = 0u, act = 0u;
    s5_mutex_lock(&s_bus_lock);
    bus_calc_caps_locked(b, &reg, &act, 0);
    s5_mutex_unlock(&s_bus_lock);
    bus_release_ctx();
    if (out_active_mask) *out_active_mask = act;
    return reg;
}

#ifdef S5_HOST_TEST
void s5_ble_bus_test_tick(uint32_t now_ms) {
    S5BleBusCtx *b = bus_acquire_ctx(0);
    if (!b) return;
    bus_timer_step(b, now_ms);
    bus_release_ctx();
}


void s5_ble_bus_test_inject_hci(const uint8_t *pkt, uint32_t len) {
    bus_bt_ev_cb(0, S5_BT_EV_HCI_RX, pkt, len);
}
#endif
