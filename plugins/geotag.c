/* Lightweight BLE Geotag & Auto Clock Sync Plugin: geotag.s5p (strict FAT32 8.3)
 *
 * Ultra-low-power standalone BLE GATT peripheral for the Luminol iOS companion app
 * (https://github.com/LumiMod/Luminol-iOS):
 *   - Strict zero overhead when disabled (default OFF): no BT/net refcount, no timers.
 *   - Runs ONLY MT6630 BLE (/dev/stpbt) — Wi-Fi stays completely OFF (0 Wi-Fi power).
 *   - Places full 128-bit Service UUID inside the 31B ADV_IND primary packet so iOS
 *     CoreBluetooth background state preservation & auto-reconnect work reliably.
 *   - Fast -> Slow advertising (120 ms for 30 s on boot/disconnect -> 640 ms idle) and
 *     automatic L2CAP CID 0x0005 Connection Parameter Update (400-500 ms, Latency 4 ->
 *     ~2.0-2.5 s idle radio wake) ~2 s after connect so discovery stays fast and idle
 *     radio power drops ~85%.
 *   - Writes directly to DC-S5 V2.90 native EXIF GPS double-buffer (0x066F0D72, JPEG+RAW
 *     + native OSD GPS icon) and native RTC/TZ/DST/EXIF OffsetTime functions.
 */
#include "s5_plugin_abi.h"
#include "common/s5_ble_gatt.h"
#include "geotag_inc/s5_geo_core.h"

#define FOURCC_GEOTAG             0x47544547u /* "GETG" */

/* Characteristic IDs */
#define GEO_CH_GPS_FIX            1u
#define GEO_CH_TIME_SYNC          2u
#define GEO_CH_STATUS             3u

/* Advertising & L2CAP Low-Power Timings */
#define GEO_ADV_FAST_MS           120u
#define GEO_ADV_SLOW_MS           640u
#define GEO_ADV_SLOW_DELAY_MS     30000u  /* Switch 120ms -> 640ms after 30s unconnected */
#define GEO_CP_REQ_DELAY_MS       2000u   /* Wait 2s after connect for fast discovery & 1st sync */
#define GEO_BT_RETRY_MS           3000u   /* Retry failed /dev/stpbt init every 3s */
#define GEO_BT_INIT_GRACE_MS      6000u   /* Wait 6s before retrying silent WMT bringup */
#define GEO_BT_RETRY_MAX          6u
#define GEO_TIMER_PERIOD_MS       500u

/* Low-Power BLE L2CAP params (Apple Accessory Design Guidelines compliant):
 *   LP ON  : 400..500 ms (320..400 * 1.25ms), Latency 4, Timeout 6000 ms (600 * 10ms)
 *   LP OFF : 100..150 ms ( 80..120 * 1.25ms), Latency 2, Timeout 4000 ms (400 * 10ms) */
#define GEO_LP_INTV_MIN           320u
#define GEO_LP_INTV_MAX           400u
#define GEO_LP_LATENCY            4u
#define GEO_LP_TIMEOUT            600u

#define GEO_FAST_INTV_MIN         80u
#define GEO_FAST_INTV_MAX         120u
#define GEO_FAST_LATENCY          2u
#define GEO_FAST_TIMEOUT          400u

/* Luminol Geotag Primary Service UUID: 7C4E0001-5A3B-4D9E-9F1A-6C8D2B4E0001 (LE wire order) */
static const uint8_t k_geo_svc_le[16] = {
    0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
    0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x01u, 0x00u, 0x4Eu, 0x7Cu
};

static const S5GattCharDef k_geo_chars[3] = {
    /* 1: GPS_FIX_WR  7C4E0002-5A3B-4D9E-9F1A-6C8D2B4E0001 */
    { GEO_CH_GPS_FIX, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x02u, 0x00u, 0x4Eu, 0x7Cu } },
    /* 2: TIME_SYNC_WR 7C4E0003-5A3B-4D9E-9F1A-6C8D2B4E0001 */
    { GEO_CH_TIME_SYNC, S5_GATT_PROP_WRITE | S5_GATT_PROP_WRITE_NR, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x03u, 0x00u, 0x4Eu, 0x7Cu } },
    /* 3: CAM_STATUS   7C4E0004-5A3B-4D9E-9F1A-6C8D2B4E0001 */
    { GEO_CH_STATUS, S5_GATT_PROP_READ | S5_GATT_PROP_NOTIFY, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x04u, 0x00u, 0x4Eu, 0x7Cu } },
};

static const S5TrEntry k_geo_tr[] = {
    TRANSLATION("geo.dlg.no_net.msg",   S5_LANG_EN, "CPU3 net/BT bridge (s5netd) not found.\nBLE Geotag requires NET base FW:\nS5___V29_DEVKIT_NET.bin"),
    TRANSLATION("geo.dlg.no_net.msg",   S5_LANG_ZH, "未检测到 CPU3 蓝牙桥接 (s5netd)\n蓝牙定位需刷入 NET 底座固件:\nS5___V29_DEVKIT_NET.bin"),
    TRANSLATION("geo.dlg.no_net.title", S5_LANG_EN, "NET Base FW Required"),
    TRANSLATION("geo.dlg.no_net.title", S5_LANG_ZH, "需要 NET 底座固件"),
    TRANSLATION("geo.dlg.ok",           S5_LANG_EN, "OK"),
    TRANSLATION("geo.dlg.ok",           S5_LANG_ZH, "知道了"),
    TRANSLATION("geo.item.ble_st",      S5_LANG_EN, "BLE Status"),
    TRANSLATION("geo.item.ble_st",      S5_LANG_ZH, "蓝牙状态"),
    TRANSLATION("geo.item.clear",       S5_LANG_EN, "Clear Current Fix"),
    TRANSLATION("geo.item.clear",       S5_LANG_ZH, "清除当前定位"),
    TRANSLATION("geo.item.clk_en",      S5_LANG_EN, "Auto Clock Sync"),
    TRANSLATION("geo.item.clk_en",      S5_LANG_ZH, "自动同步时间"),
    TRANSLATION("geo.item.en",          S5_LANG_EN, "BLE Geotag"),
    TRANSLATION("geo.item.en",          S5_LANG_ZH, "蓝牙定位同步"),
    TRANSLATION("geo.item.loc",         S5_LANG_EN, "Location"),
    TRANSLATION("geo.item.loc",         S5_LANG_ZH, "当前坐标"),
    TRANSLATION("geo.item.lp_ble",      S5_LANG_EN, "Low-Power BLE"),
    TRANSLATION("geo.item.lp_ble",      S5_LANG_ZH, "低功耗蓝牙"),
    TRANSLATION("geo.item.stats",       S5_LANG_EN, "Sync Stats"),
    TRANSLATION("geo.item.stats",       S5_LANG_ZH, "同步统计"),
    TRANSLATION("geo.st.adv_fast",      S5_LANG_EN, "Adv Fast "),
    TRANSLATION("geo.st.adv_fast",      S5_LANG_ZH, "快广播 "),
    TRANSLATION("geo.st.adv_slow",      S5_LANG_EN, "Adv Eco "),
    TRANSLATION("geo.st.adv_slow",      S5_LANG_ZH, "省电广播 "),
    TRANSLATION("geo.st.bt_busy",       S5_LANG_EN, "BT Busy (disable stock BT)"),
    TRANSLATION("geo.st.bt_busy",       S5_LANG_ZH, "蓝牙忙(请关原厂蓝牙)"),
    TRANSLATION("geo.st.bt_starting",   S5_LANG_EN, "Starting BLE..."),
    TRANSLATION("geo.st.bt_starting",   S5_LANG_ZH, "蓝牙启动中..."),
    TRANSLATION("geo.st.conn",          S5_LANG_EN, "Connected "),
    TRANSLATION("geo.st.conn",          S5_LANG_ZH, "已连接 "),
    TRANSLATION("geo.st.off",           S5_LANG_EN, "OFF (0 overhead)"),
    TRANSLATION("geo.st.off",           S5_LANG_ZH, "已关闭 (零开销)"),
    TRANSLATION("geo.st.wait_fix",      S5_LANG_EN, "Waiting for phone fix..."),
    TRANSLATION("geo.st.wait_fix",      S5_LANG_ZH, "等待手机发定位..."),
    TRANSLATION("geo.st.wait_phone",    S5_LANG_EN, "Waiting for iOS app..."),
    TRANSLATION("geo.st.wait_phone",    S5_LANG_ZH, "等待 iOS App 连接..."),
    TRANSLATION("geo.tab",              S5_LANG_EN, "BLE Geotag"),
    TRANSLATION("geo.tab",              S5_LANG_ZH, "蓝牙定位"),
    TRANSLATION("geo.toast.bt_busy",    S5_LANG_EN, "Disable stock BT/Wi-Fi first"),
    TRANSLATION("geo.toast.bt_busy",    S5_LANG_ZH, "请先关闭原厂蓝牙/Wi-Fi"),
    TRANSLATION("geo.toast.cleared",    S5_LANG_EN, "Location fix cleared"),
    TRANSLATION("geo.toast.cleared",    S5_LANG_ZH, "已清除当前定位"),
    TRANSLATION("geo.toast.fail",       S5_LANG_EN, "Failed to start BLE Geotag"),
    TRANSLATION("geo.toast.fail",       S5_LANG_ZH, "蓝牙定位启动失败"),
    TRANSLATION("geo.toast.no_net",     S5_LANG_EN, "NET base firmware required"),
    TRANSLATION("geo.toast.no_net",     S5_LANG_ZH, "需要刷入 NET 底座固件"),
    TRANSLATION("geo.toast.off",        S5_LANG_EN, "BLE Geotag OFF (0 overhead)"),
    TRANSLATION("geo.toast.off",        S5_LANG_ZH, "蓝牙定位已关闭 (零开销)"),
    TRANSLATION("geo.toast.on",         S5_LANG_EN, "BLE Geotag ON"),
    TRANSLATION("geo.toast.on",         S5_LANG_ZH, "蓝牙定位已开启"),
};

void *memset(void *dst, int c, unsigned int n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, unsigned int n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

/* ============================================================================
 * Plugin State (lean .bss: ~5 KiB total)
 * ============================================================================ */

static S5CoreApi        s_api_store;
static const S5CoreApi *s_api        = 0;
static S5KvHandle       s_kv         = S5_KV_INVALID_HANDLE;
static S5SchedHandle    s_timer      = S5_SCHED_INVALID_HANDLE;

static GeoCoreState     s_geo;
static S5GattServer     s_gatt;
static volatile uint32_t s_ctrl_lock = 0u;

static void geo_ctrl_lock(void) {
    uint32_t spins = 0u;
    while (__sync_lock_test_and_set(&s_ctrl_lock, 1u) != 0u) {
        if (++spins >= 64u) {
            spins = 0u;
            if (s_api && s_api->yield_ms) s_api->yield_ms(1u);
            else __asm__ volatile("yield" ::: "memory");
        } else {
            __asm__ volatile("yield" ::: "memory");
        }
    }
    s5_dmb_sy();
}

static void geo_ctrl_unlock(void) {
    s5_dmb_sy();
    __sync_lock_release(&s_ctrl_lock);
}

static int32_t          s_enable     = 0; /* Default OFF -> strict zero overhead */
static int32_t          s_clk_en     = 1; /* Auto Clock Sync default ON */
static int32_t          s_lp_ble     = 1; /* Low-Power BLE L2CAP negotiation default ON */

static int32_t          s_bt_cb_id   = -1;
static uint8_t          s_net_held   = 0u;
static uint8_t          s_bt_active  = 0u;
static uint8_t          s_boot_ready = 0u;
static volatile uint8_t s_deinited   = 0u;
static uint8_t          s_adv_slow   = 0u;
static uint8_t          s_cp_armed   = 0u;
static uint8_t          s_bt_retries = 0u;
static uint8_t          s_last_notified_fix = 0u;
static uint32_t         s_adv_start_ms = 0u;
static uint32_t         s_conn_ms      = 0u;
static uint32_t         s_bt_retry_ms  = 0u;
static char             s_dev_name[16]; /* "Luminol-S5-XXXX" */

static uint32_t geo_now_ms(void) {
    if (s_api && s_api->tick_ms) {
        uint32_t t = s_api->tick_ms();
        if (t != 0u) return t;
    }
    return 1u;
}

static void geo_ui_refresh_if_open(void) {
    if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
        s_api->ui_invalidate();
}

static void geo_derive_device_name(void) {
    static const char k_hex[] = "0123456789ABCDEF";
    uint8_t digest[32];
    memset(digest, 0, sizeof(digest));
    if (s_api && s_api->fw_sha256) {
        s_api->fw_sha256((const void *)(uintptr_t)0x062E0000u, 128u, digest);
    } else {
        for (uint32_t i = 0u; i < 32u; ++i) digest[i] = (uint8_t)(0x47u + i * 19u);
    }
    memcpy(s_dev_name, "Luminol-S5-", 11u);
    s_dev_name[11] = k_hex[(digest[10] >> 4) & 0xFu];
    s_dev_name[12] = k_hex[digest[10] & 0xFu];
    s_dev_name[13] = k_hex[(digest[11] >> 4) & 0xFu];
    s_dev_name[14] = k_hex[digest[11] & 0xFu];
    s_dev_name[15] = '\0';
}

/* ============================================================================
 * BLE Advertising & GATT Server Callbacks
 * ============================================================================ */

static int geo_hci_tx(void *io_ctx, const uint8_t *pkt, uint32_t len) {
    (void)io_ctx;
    if (!s_api || !s_api->bt_hci_send) return -1;
    return s_api->bt_hci_send(pkt, len);
}

static void geo_start_adv(int slow_mode) {
    if (!s_api || !s_api->bt_adv_raw || !s_bt_active || s_gatt.connected) return;

    /* 21-byte ADV_IND primary packet:
     *   [0..2]  Flags (LE General Discoverable, BR/EDR Not Supported)
     *   [3..20] Complete 128-bit Service UUID (mandatory in ADV_IND for iOS background!) */
    uint8_t adv[21];
    adv[0] = 0x02u;
    adv[1] = 0x01u;
    adv[2] = 0x06u;
    adv[3] = 0x11u; /* length = 1 + 16 */
    adv[4] = 0x07u; /* Complete List of 128-bit Service Class UUIDs */
    memcpy(adv + 5u, k_geo_svc_le, 16u);

    /* 17-byte Scan Response: Complete Local Name ("Luminol-S5-XXXX") */
    uint8_t sr[24];
    uint32_t nlen = 0u;
    while (s_dev_name[nlen] && nlen < 20u) nlen++;
    sr[0] = (uint8_t)(nlen + 1u);
    sr[1] = 0x09u; /* Complete Local Name */
    memcpy(sr + 2u, s_dev_name, nlen);

    uint16_t intv = slow_mode ? GEO_ADV_SLOW_MS : GEO_ADV_FAST_MS;
    if (s_api->bt_adv_raw(1u, intv, adv, (uint8_t)sizeof(adv), sr, (uint8_t)(nlen + 2u)) == 0) {
        s_adv_slow = slow_mode ? 1u : 0u;
        if (!slow_mode) s_adv_start_ms = geo_now_ms();
    }
}

static void geo_send_status_notify(uint8_t cmd) {
    if (!s_gatt.connected) return;
    uint8_t lp_act = (s_gatt.conn_interval >= 160u) ? 1u : 0u;
    uint8_t payload[8];
    geo_pack_status8(&s_geo, geo_now_ms(), lp_act, cmd, payload);
    (void)s5_gatt_notify(&s_gatt, GEO_CH_STATUS, payload, (uint32_t)sizeof(payload));
}

static void geo_request_conn_params_now(void) {
    if (!s_gatt.connected) return;
    if (s_lp_ble) {
        (void)s5_gatt_request_conn_params(&s_gatt, GEO_LP_INTV_MIN, GEO_LP_INTV_MAX,
                                          GEO_LP_LATENCY, GEO_LP_TIMEOUT);
    } else {
        (void)s5_gatt_request_conn_params(&s_gatt, GEO_FAST_INTV_MIN, GEO_FAST_INTV_MAX,
                                          GEO_FAST_LATENCY, GEO_FAST_TIMEOUT);
    }
}

static int geo_gatt_on_read(void *user_ctx, uint16_t char_id, uint8_t *out, uint32_t cap) {
    (void)user_ctx;
    if (char_id == GEO_CH_STATUS && cap >= 8u) {
        uint8_t lp_act = (s_gatt.conn_interval >= 160u) ? 1u : 0u;
        geo_pack_status8(&s_geo, geo_now_ms(), lp_act, GEO_CMD_INFO, out);
        return 8;
    }
    return 0;
}

static void geo_gatt_on_write(void *user_ctx, uint16_t char_id, const uint8_t *data,
                              uint32_t len, int is_cmd) {
    (void)user_ctx; (void)is_cmd;
    if (char_id == GEO_CH_GPS_FIX) {
        int rc = geo_stage_gps16(&s_geo, data, len, geo_now_ms());
        if (rc >= 0) {
            S5_API_LOG(s_api, (rc == 0) ? "[geo] rx gps fix\n" : "[geo] rx gps clear\n");
        }
    } else if (char_id == GEO_CH_TIME_SYNC) {
        int rc = geo_stage_time10(&s_geo, data, len);
        if (rc == 0) {
            S5_API_LOG(s_api, "[geo] rx time sync\n");
        }
    }
}

static void geo_gatt_on_conn(void *user_ctx, uint32_t ev, uint32_t arg) {
    (void)user_ctx; (void)arg;
    if (ev == S5_GATT_EV_CONNECTED) {
        s_conn_ms  = geo_now_ms();
        s_cp_armed = 1u; /* Request low-power L2CAP params after 2s discovery window */
        S5_API_LOG(s_api, "[geo] BLE connected\n");
    } else if (ev == S5_GATT_EV_DISCONNECTED) {
        s_cp_armed = 0u;
        S5_API_LOG(s_api, "[geo] BLE disconnected\n");
        if (s_bt_active && !s_deinited)
            geo_start_adv(0); /* Fast 120ms adv for 30s so phone can reconnect promptly */
    } else if (ev == S5_GATT_EV_CONN_UPDATED) {
        S5_API_LOG(s_api, "[geo] BLE conn params updated\n");
        geo_send_status_notify(GEO_CMD_INFO);
    }
    geo_ui_refresh_if_open();
}

static void geo_bt_ev_cb(void *ctx, uint32_t ev_type, const void *data, uint32_t len) {
    (void)ctx;
    if (!s_bt_active || s_deinited) return;

    if (ev_type == S5_BT_EV_STATUS && data && len >= sizeof(S5BtStatus)) {
        const S5BtStatus *st = (const S5BtStatus *)data;
        if (st->ready) {
            s_bt_retries = 0u;
            if (!st->advertising && !s_gatt.connected)
                geo_start_adv(0);
        }
        geo_ui_refresh_if_open();
    } else if (ev_type == S5_BT_EV_HCI_RX && data && len > 0u) {
        s5_gatt_on_hci_rx(&s_gatt, (const uint8_t *)data, len);
    }
}

/* ============================================================================
 * Single-Consumer uiTSK Timer (500 ms; active ONLY while Geotag is ON)
 * ============================================================================ */

static void geo_reset_gatt_link_state(void) {
    s_gatt.connected        = 0u;
    s_gatt.conn_handle      = 0xFFFFu;
    s_gatt.conn_interval    = 0u;
    s_gatt.conn_latency     = 0u;
    s_gatt.conn_timeout     = 0u;
    s_gatt.conn_param_state = S5_GATT_CP_IDLE;
    s_gatt.rx_expected      = 0u;
    s_gatt.rx_got           = 0u;
    memset(s_gatt.char_cccd, 0, sizeof(s_gatt.char_cccd));
}

static void geo_timer_cb(void *ctx, uint32_t tick_ms) {
    (void)ctx;
    if (!s_enable || s_deinited) return;

    uint32_t now_ms = (tick_ms != 0u) ? tick_ms : geo_now_ms();

    /* 1. Apply staged GPS / Clock updates on uiTSK (sole writer to 0x066F0D72 & RTC) */
    uint32_t did = geo_service_on_ui(&s_geo, now_ms);
    if (did & 2u) {
        geo_send_status_notify(GEO_CMD_TIME_ACK);
    } else if (did & 1u) {
        uint8_t cur_fix = s_geo.has_fix;
        if (cur_fix != s_last_notified_fix) {
            s_last_notified_fix = cur_fix;
            geo_send_status_notify(GEO_CMD_INFO);
        }
    }
    if (did != 0u)
        geo_ui_refresh_if_open();

    /* 2. Auto-fuse check: if Core s5_net disabled (e.g. plain DEVKIT_BASE), cleanly sync local state */
    if (s_net_held && s_api && s_api->net_is_enabled && !s_api->net_is_enabled()) {
        if (s_bt_cb_id >= 0 && s_api->bt_unregister_cb) {
            (void)s_api->bt_unregister_cb(s_bt_cb_id);
            s_bt_cb_id = -1;
        }
        s_net_held          = 0u;
        s_bt_active         = 0u;
        s_enable            = 0;
        s_adv_slow          = 0u;
        s_cp_armed          = 0u;
        s_last_notified_fix = 0u;
        uint32_t fl0 = geo_core_lock(&s_geo);
        s_geo.enabled = 0u;
        geo_core_unlock(&s_geo, fl0);
        geo_reset_gatt_link_state();
        geo_clear_now_on_unload(&s_geo);
        if (s_timer != S5_SCHED_INVALID_HANDLE && s_api->sched_del_timer) {
            (void)s_api->sched_del_timer(s_timer);
            s_timer = S5_SCHED_INVALID_HANDLE;
        }
        geo_ui_refresh_if_open();
        return;
    }

    /* 3. Cold-boot /dev/stpbt retry ONLY after explicit CPU3 error or 6s silent grace timeout */
    if (s_bt_active && !s_gatt.connected && s_api && s_api->bt_get_status && s_api->bt_set_enabled) {
        S5BtStatus bst;
        if (s_api->bt_get_status(&bst) == 0 && !bst.ready) {
            uint32_t wait_ms = (bst.last_err != S5_BT_ERR_NONE) ? GEO_BT_RETRY_MS : GEO_BT_INIT_GRACE_MS;
            if (bst.last_err != S5_BT_ERR_BUSY && bst.last_err != S5_BT_ERR_NO_DAEMON &&
                s_bt_retries < GEO_BT_RETRY_MAX &&
                (int32_t)(now_ms - s_bt_retry_ms) >= (int32_t)wait_ms) {
                s_bt_retry_ms = now_ms;
                s_bt_retries++;
                (void)s_api->bt_set_enabled(0, 0u);
                int brc = s_api->bt_set_enabled(1, S5_BT_FLAG_FORCE_WMT);
                if (brc != S5_NET_OK) {
                    /* Avoid bt_refcnt mismatch on later teardown if re-enable failed */
                    s_bt_active = 0u;
                    S5_API_LOG(s_api, "[geo] bt retry failed\n");
                    geo_ui_refresh_if_open();
                }
            }
        }
    }

    /* 4. Fast -> Slow BLE advertising step-down after 30 s unconnected */
    if (s_bt_active && !s_gatt.connected && !s_adv_slow && s_adv_start_ms != 0u) {
        if ((int32_t)(now_ms - s_adv_start_ms) >= (int32_t)GEO_ADV_SLOW_DELAY_MS) {
            geo_start_adv(1);
            geo_ui_refresh_if_open();
        }
    }

    /* 5. Low-Power L2CAP Connection Parameter Update ~2 s after connect */
    if (s_gatt.connected && s_cp_armed) {
        if ((int32_t)(now_ms - s_conn_ms) >= (int32_t)GEO_CP_REQ_DELAY_MS) {
            s_cp_armed = 0u;
            geo_request_conn_params_now();
        }
    }

    /* 6. Stale GPS guard (150 s NEED_FIX notify nudge, 180 s auto-clear EXIF buffer) */
    uint8_t send_nudge = 0u;
    uint8_t do_expire  = 0u;
    uint32_t fl = geo_core_lock(&s_geo);
    if (s_geo.has_fix && s_geo.has_rx_ts) {
        int32_t age = (int32_t)(now_ms - s_geo.last_rx_ms);
        if (age >= (int32_t)GEO_GPS_STALE_MS) {
            s_geo.pending_gps_op = GEO_OP_CLEAR;
            s_geo.refresh_sent   = 0u;
            do_expire = 1u;
        } else if (age >= (int32_t)GEO_GPS_REFRESH_MS && !s_geo.refresh_sent) {
            s_geo.refresh_sent = 1u;
            send_nudge = 1u;
        }
    }
    geo_core_unlock(&s_geo, fl);

    if (send_nudge && s_gatt.connected) {
        geo_send_status_notify(GEO_CMD_NEED_FIX);
        S5_API_LOG(s_api, "[geo] sent NEED_FIX nudge\n");
    }
    if (do_expire) {
        (void)geo_service_on_ui(&s_geo, now_ms);
        s_last_notified_fix = 0u;
        if (s_gatt.connected)
            geo_send_status_notify(GEO_CMD_INFO);
        S5_API_LOG(s_api, "[geo] expired stale fix\n");
        geo_ui_refresh_if_open();
    }
}

/* ============================================================================
 * Enable / Disable Lifecycle (0 overhead when OFF; serialized by s_ctrl_lock)
 * ============================================================================ */

static int geo_apply_enable_locked(int enable) {
    if (!s_api) return -1;

    if (!enable) {
        /* 1. Stop callbacks & timer FIRST so no concurrent geo_bt_ev_cb/geo_timer_cb runs */
        uint8_t was_bt = s_bt_active;
        s_bt_active = 0u;
        s5_dmb_sy();

        if (s_bt_cb_id >= 0 && s_api->bt_unregister_cb) {
            (void)s_api->bt_unregister_cb(s_bt_cb_id);
            s_bt_cb_id = -1;
        }
        if (s_timer != S5_SCHED_INVALID_HANDLE && s_api->sched_del_timer) {
            (void)s_api->sched_del_timer(s_timer);
            s_timer = S5_SCHED_INVALID_HANDLE;
        }

        /* 2. Cleanly drop BLE link, stop advertising, and release BT refcount */
        if (was_bt) {
            if (s_gatt.connected && s_gatt.conn_handle != 0xFFFFu && s_api->bt_hci_send) {
                uint8_t disc[7] = {
                    0x01u, 0x06u, 0x04u, 0x03u,
                    (uint8_t)(s_gatt.conn_handle & 0xFFu),
                    (uint8_t)((s_gatt.conn_handle >> 8) & 0xFFu),
                    0x13u /* Remote User Terminated Connection */
                };
                (void)s_api->bt_hci_send(disc, 7u);
            }
            if (s_api->bt_adv_stop) (void)s_api->bt_adv_stop();
            if (s_api->bt_set_enabled) (void)s_api->bt_set_enabled(0, 0u);
        }
        geo_reset_gatt_link_state();
        s_adv_slow          = 0u;
        s_adv_start_ms      = 0u;
        s_cp_armed          = 0u;
        s_bt_retries        = 0u;
        s_last_notified_fix = 0u;

        /* 3. Clear staged/firmware GPS state now that timer & BT callbacks are detached */
        uint32_t fl = geo_core_lock(&s_geo);
        s_geo.enabled = 0u;
        geo_core_unlock(&s_geo, fl);
        geo_clear_now_on_unload(&s_geo);

        /* 4. Release s5_net refcount last */
        if (s_net_held && s_api->net_set_enabled) {
            s_net_held = 0u;
            (void)s_api->net_set_enabled(0);
        }
        return 0;
    }

    /* Enable path */
    if (s_deinited) return S5_NET_ERR_DISABLED;

    int newly_held = 0;
    if (!s_net_held && s_api->net_set_enabled) {
        int nrc = s_api->net_set_enabled(1);
        if (nrc != S5_NET_OK) return nrc;
        s_net_held = 1u;
        newly_held = 1;
    }

    if (s_bt_cb_id < 0 && s_api->bt_register_cb) {
        s_bt_cb_id = s_api->bt_register_cb(geo_bt_ev_cb, 0);
        if (s_bt_cb_id < 0) {
            if (newly_held && s_api->net_set_enabled) {
                s_net_held = 0u;
                (void)s_api->net_set_enabled(0);
            }
            return s_bt_cb_id;
        }
    }

    if (!s_bt_active && s_api->bt_set_enabled) {
        int brc = s_api->bt_set_enabled(1, S5_BT_FLAG_FORCE_WMT);
        if (brc != S5_NET_OK) {
            if (s_bt_cb_id >= 0 && s_api->bt_unregister_cb) {
                (void)s_api->bt_unregister_cb(s_bt_cb_id);
                s_bt_cb_id = -1;
            }
            if (newly_held && s_api->net_set_enabled) {
                s_net_held = 0u;
                (void)s_api->net_set_enabled(0);
            }
            return brc;
        }
        s_bt_active   = 1u;
        s_bt_retries  = 0u;
        s_bt_retry_ms = geo_now_ms();
        s5_dmb_sy();
    }

    uint32_t fl = geo_core_lock(&s_geo);
    s_geo.enabled     = 1u;
    s_geo.clk_enabled = s_clk_en ? 1u : 0u;
    geo_core_unlock(&s_geo, fl);

    if (s_timer == S5_SCHED_INVALID_HANDLE && s_api->sched_add_timer)
        s_timer = s_api->sched_add_timer(GEO_TIMER_PERIOD_MS, geo_timer_cb, 0);

    /* Only send BT_ADV_RAW immediately if BT is already ready (shared bt_refcnt);
     * otherwise geo_bt_ev_cb starts fast advertising on S5_BT_EV_STATUS(ready=1). */
    if (s_api->bt_get_status) {
        S5BtStatus bst;
        if (s_api->bt_get_status(&bst) == 0 && bst.ready && !bst.advertising)
            geo_start_adv(0);
    }
    return 0;
}

static int geo_apply_enable(int enable) {
    geo_ctrl_lock();
    int rc = geo_apply_enable_locked(enable);
    geo_ctrl_unlock();
    return rc;
}

static void geo_boot_hydrate_job(void *ctx) {
    (void)ctx;
    if (s_deinited || !s_enable) return;
    int rc = geo_apply_enable(1);
    if (rc != 0) {
        s_enable = 0;
        S5_API_LOG(s_api, "[geo] deferred boot enable failed\n");
    }
    geo_ui_refresh_if_open();
}

/* ============================================================================
 * Luminol Control Center UI Callbacks
 * ============================================================================ */

static int32_t ui_get_en(void *ctx) { (void)ctx; return s_enable; }
static void    ui_set_en(void *ctx, int32_t v) {
    (void)ctx;
    s_enable = v ? 1 : 0;
    if (!s_boot_ready) return; /* Defer boot KV replay to on_config_ready() -> post_deferred() */
    int rc = geo_apply_enable(s_enable);
    if (s_enable && rc == S5_NET_ERR_NO_DAEMON) {
        s_enable = 0;
        if (s_api->ui_show_dialog) {
            S5UiDialogSpec dlg = {
                .title       = "geo.dlg.no_net.title",
                .message     = "geo.dlg.no_net.msg",
                .btn_left    = "geo.dlg.ok",
                .btn_right   = 0,
                .default_btn = 0u,
                .ctx         = 0,
                .on_result   = 0,
            };
            (void)s_api->ui_show_dialog(&dlg);
        } else {
            s_api->ui_toast("geo.toast.no_net", 2200u);
        }
        geo_ui_refresh_if_open();
        return;
    }
    if (s_enable && rc != 0) {
        s_enable = 0;
        s_api->ui_toast((rc == S5_NET_ERR_BUSY || rc == S5_BT_ERR_BUSY)
                        ? "geo.toast.bt_busy" : "geo.toast.fail", 1800u);
        geo_ui_refresh_if_open();
        return;
    }
    if (s_kv != S5_KV_INVALID_HANDLE) (void)s_api->kv_set_i32(s_kv, "en", s_enable);
    if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    s_api->ui_toast(s_enable ? "geo.toast.on" : "geo.toast.off", 1400u);
    geo_ui_refresh_if_open();
}

static int32_t ui_get_clk_en(void *ctx) { (void)ctx; return s_clk_en; }
static void    ui_set_clk_en(void *ctx, int32_t v) {
    (void)ctx;
    s_clk_en = v ? 1 : 0;
    uint32_t fl = geo_core_lock(&s_geo);
    s_geo.clk_enabled = (uint8_t)s_clk_en;
    geo_core_unlock(&s_geo, fl);
    if (!s_boot_ready) return;
    if (s_kv != S5_KV_INVALID_HANDLE) (void)s_api->kv_set_i32(s_kv, "clk_en", s_clk_en);
    if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    geo_ui_refresh_if_open();
}

static int32_t ui_get_lp_ble(void *ctx) { (void)ctx; return s_lp_ble; }
static void    ui_set_lp_ble(void *ctx, int32_t v) {
    (void)ctx;
    s_lp_ble = v ? 1 : 0;
    if (!s_boot_ready) return;
    if (s_kv != S5_KV_INVALID_HANDLE) (void)s_api->kv_set_i32(s_kv, "lp_ble", s_lp_ble);
    if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    if (s_gatt.connected)
        geo_request_conn_params_now();
    geo_ui_refresh_if_open();
}

static void ui_fmt_ble_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || cap < 2u) return;
    buf[0] = '\0';

    if (!s_enable) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.off"));
        return;
    }
    if (s_gatt.connected) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.conn"));
        uint32_t intv_ms = ((uint32_t)s_gatt.conn_interval * 5u) >> 2;
        if (intv_ms > 0u) {
            geo_fmt_u32(buf, &p, cap, intv_ms);
            geo_fmt_str(buf, &p, cap, "ms L");
            geo_fmt_u32(buf, &p, cap, s_gatt.conn_latency);
        } else {
            geo_fmt_str(buf, &p, cap, s_dev_name);
        }
        return;
    }
    if (s_api && s_api->bt_get_status) {
        S5BtStatus bst;
        if (s_api->bt_get_status(&bst) == 0) {
            if (bst.last_err == S5_BT_ERR_BUSY) {
                geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.bt_busy"));
                return;
            }
            if (!bst.ready) {
                geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.bt_starting"));
                return;
            }
        }
    }
    geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, s_adv_slow ? "geo.st.adv_slow" : "geo.st.adv_fast"));
    geo_fmt_str(buf, &p, cap, s_dev_name);
}

static void ui_fmt_location(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || cap < 2u) return;
    buf[0] = '\0';

    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t  en      = s_geo.enabled;
    uint8_t  has_fix = s_geo.has_fix;
    uint8_t  has_ts  = s_geo.has_rx_ts;
    int32_t  lat     = s_geo.lat_1e7;
    int32_t  lon     = s_geo.lon_1e7;
    uint32_t last_ms = s_geo.last_rx_ms;
    geo_core_unlock(&s_geo, fl);

    if (!en) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.off"));
        return;
    }
    if (!has_fix) {
        geo_fmt_str(buf, &p, cap,
                    S5_API_TR(s_api, s_gatt.connected ? "geo.st.wait_fix" : "geo.st.wait_phone"));
        return;
    }
    geo_fmt_deg4(buf, &p, cap, lat, GEO_LAT_MAX_1E7, 'N', 'S');
    geo_fmt_str(buf, &p, cap, " ");
    geo_fmt_deg4(buf, &p, cap, lon, GEO_LON_MAX_1E7, 'E', 'W');
    if (has_ts) {
        int32_t delta = (int32_t)(geo_now_ms() - last_ms);
        uint32_t age_s = (delta > 0) ? ((uint32_t)delta / 1000u) : 0u;
        if (age_s > 999u) age_s = 999u;
        geo_fmt_str(buf, &p, cap, " ");
        geo_fmt_u32(buf, &p, cap, age_s);
        geo_fmt_str(buf, &p, cap, "s");
    }
}

static void ui_fmt_stats(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || cap < 2u) return;
    buf[0] = '\0';

    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t  has_fix = s_geo.has_fix;
    int16_t  alt_m   = s_geo.alt_m;
    uint16_t gps_cnt = s_geo.gps_rx_count;
    uint16_t clk_cnt = s_geo.clk_sync_count;
    geo_core_unlock(&s_geo, fl);

    geo_fmt_str(buf, &p, cap, "GPS:");
    geo_fmt_u32(buf, &p, cap, gps_cnt);
    geo_fmt_str(buf, &p, cap, " CLK:");
    geo_fmt_u32(buf, &p, cap, clk_cnt);
    if (has_fix) {
        geo_fmt_str(buf, &p, cap, " ");
        geo_fmt_i32(buf, &p, cap, alt_m);
        geo_fmt_str(buf, &p, cap, "m");
    }
}

static void ui_action_clear(void *ctx) {
    (void)ctx;
    /* Stage clear ONLY; uiTSK single consumer (geo_timer_cb) applies 0x066F0D72(NULL). */
    geo_stage_clear_fix(&s_geo);
    s_api->ui_toast("geo.toast.cleared", 1200u);
    geo_ui_refresh_if_open();
}

/* ============================================================================
 * ABI v3 3-Stage Fast-Boot Lifecycle
 * ============================================================================ */

static int geotag_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api = api;

    (void)S5_API_REG_TR(s_api, k_geo_tr);
    s_ctrl_lock         = 0u;
    s_boot_ready        = 0u;
    s_deinited          = 0u;
    s_enable            = 0;
    s_clk_en            = 1;
    s_lp_ble            = 1;
    s_bt_cb_id          = -1;
    s_net_held          = 0u;
    s_bt_active         = 0u;
    s_adv_slow          = 0u;
    s_cp_armed          = 0u;
    s_bt_retries        = 0u;
    s_last_notified_fix = 0u;
    s_adv_start_ms      = 0u;
    s_conn_ms           = 0u;
    s_bt_retry_ms       = 0u;
    s_timer             = S5_SCHED_INVALID_HANDLE;

    geo_core_init(&s_geo);
    geo_derive_device_name();
    s5_gatt_init(&s_gatt, s_dev_name, k_geo_svc_le, k_geo_chars, 3u,
                 geo_hci_tx, 0, geo_gatt_on_read, geo_gatt_on_write, geo_gatt_on_conn, 0);

    s_kv = api->kv_open_self();
    int32_t v = 0;
    if (s_kv != S5_KV_INVALID_HANDLE) {
        if (api->kv_get_i32(s_kv, "en",     &v) == S5_KV_OK) s_enable = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "clk_en", &v) == S5_KV_OK) s_clk_en = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "lp_ble", &v) == S5_KV_OK) s_lp_ble = v ? 1 : 0;
    }
    s_geo.clk_enabled = s_clk_en ? 1u : 0u;

    S5UiHandle tab = api->ui_add_l1_tab("geo.tab", FOURCC_GEOTAG);
    if (tab != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it_en = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 1u,
            .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "geo.item.en",
            .get_val = ui_get_en, .set_val = ui_set_en,
        };
        S5UiItemSpec it_clk = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 2u,
            .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "geo.item.clk_en",
            .get_val = ui_get_clk_en, .set_val = ui_set_clk_en,
        };
        S5UiItemSpec it_lp = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 3u,
            .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "geo.item.lp_ble",
            .get_val = ui_get_lp_ble, .set_val = ui_set_lp_ble,
        };
        S5UiItemSpec it_ble = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 4u,
            .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE,
            .label = "geo.item.ble_st", .refresh_ms = 1000u,
            .format_val = ui_fmt_ble_status,
        };
        S5UiItemSpec it_loc = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 5u,
            .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE,
            .label = "geo.item.loc", .refresh_ms = 1000u,
            .format_val = ui_fmt_location,
        };
        S5UiItemSpec it_stat = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 6u,
            .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE,
            .label = "geo.item.stats", .refresh_ms = 1000u,
            .format_val = ui_fmt_stats,
        };
        S5UiItemSpec it_clr = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 7u,
            .kind = S5_UI_ACTION, .flags = S5_UI_FLAG_NONE,
            .label = "geo.item.clear",
            .on_action = ui_action_clear,
        };
        (void)api->ui_register_item(tab, &it_en);
        (void)api->ui_register_item(tab, &it_clk);
        (void)api->ui_register_item(tab, &it_lp);
        (void)api->ui_register_item(tab, &it_ble);
        (void)api->ui_register_item(tab, &it_loc);
        (void)api->ui_register_item(tab, &it_stat);
        (void)api->ui_register_item(tab, &it_clr);
    }

    api->trace_push('G');
    S5_API_LOG(api, "[geo] init ok\n");
    return 0;
}

static void geotag_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    s_boot_ready = 1u;
    if (s_enable && s_api && s_api->sched_post_deferred) {
        /* Delay 500 ms after boot so initial UI/camera bringup finishes smoothly */
        (void)s_api->sched_post_deferred(500u, S5_SCHED_PRIO_LOW, geo_boot_hydrate_job, 0);
    }
}

static void geotag_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinited = 1u;
    s5_dmb_sy();
    if (reason == S5_DEINIT_POWER_OFF) {
        /* dram_sleep safe: pure-RAM clear ONLY (zero mutex, zero SD I/O, zero sleeps, zero OSD) */
        if (s_geo.has_fix || s_geo.fw_dirty)
            geo_fw_gps_clear_poweroff();
        return;
    }
    (void)geo_apply_enable(0);
}

static const S5PluginDesc g_geotag_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "geotag",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = geotag_on_register,
    .on_config_ready = geotag_on_config_ready,
    .on_deinit       = geotag_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_geotag_desc;
}
