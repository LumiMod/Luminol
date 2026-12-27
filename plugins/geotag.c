/* Lightweight BLE Geotag & Auto Clock Sync Plugin: geotag.s5p (strict FAT32 8.3)
 *
 * Ultra-low-power standalone BLE GATT peripheral for the Luminol iOS companion app
 * (https://github.com/LumiMod/Luminol-iOS):
 *   - Strict zero overhead when disabled (default OFF): no BT/net refcount, no timers.
 *   - Runs ONLY MT6630 BLE (/dev/stpbt) — Wi-Fi stays completely OFF (0 Wi-Fi power).
 *   - Places full 128-bit Service UUID inside the 31B ADV_IND primary packet so iOS
 *     CoreBluetooth background state preservation & auto-reconnect work reliably.
 *   - Fast -> Slow advertising (120 ms for 30 s on boot/disconnect -> 640 ms idle) and
 *     automatic L2CAP CID 0x0005 Connection Parameter Update (300-400 ms, Latency 3,
 *     Timeout 6000 ms, Apple Accessory Design Guidelines Sec 41.6 compliant -> ~1.6 s
 *     idle radio wake) ~2 s after connect so discovery stays fast and idle radio power
 *     drops ~85%.
 *   - Writes directly to DC-S5 V2.90 native EXIF GPS double-buffer (0x066F0D72, JPEG+RAW
 *     + native OSD GPS icon) and native RTC/TZ/DST/EXIF OffsetTime functions.
 *   - Once a valid GPS fix is received after boot, EXIF retains the latest coordinates
 *     indefinitely until a newer fix arrives, explicit clear ('V'/UI), disable, or power-off.
 */
#include "s5_plugin_abi.h"
#include "common/s5_ble_gatt.h"
#include "common/s5_galios_svc.h"
#include "geotag_inc/s5_geo_core.h"

#define FOURCC_GEOTAG             0x47544547u /* "GETG" */

/* Characteristic IDs */
#define GEO_CH_GPS_FIX            1u
#define GEO_CH_TIME_SYNC          2u
#define GEO_CH_STATUS             3u
#define GEO_CH_WIFI_CTRL          4u

/* BLE Remote Wi-Fi Control Protocol (7C4E0005, v1)
 * Also accepts zero-cache 6B tunneled commands ['W','F', proto, op, flags, seq] on
 * GEO_CH_TIME_SYNC (7C4E0003) and replies ['W','F', <status>] on GEO_CH_STATUS (7C4E0004)
 * so iOS CoreBluetooth GATT caching can NEVER hide Wi-Fi control on previously-paired phones. */
#define GEO_WIFI_PROTO_VER          1u
#define GEO_WIFI_TUNNEL_M0          0x57u /* 'W' */
#define GEO_WIFI_TUNNEL_M1          0x46u /* 'F' */
#define GEO_WIFI_CMD_QUERY          0x00u
#define GEO_WIFI_CMD_START_AP_5G    0x01u
#define GEO_WIFI_CMD_START_AP_2G    0x02u
#define GEO_WIFI_CMD_STOP           0x03u

#define GEO_WIFI_CF_HIGH_SPEED      (1u << 0)
#define GEO_WIFI_CF_STOP_GAL        (1u << 1)

#define GEO_WIFI_ST_OFF             0u
#define GEO_WIFI_ST_STARTING        1u
#define GEO_WIFI_ST_AP_READY        2u
#define GEO_WIFI_ST_STA_READY       3u
#define GEO_WIFI_ST_ERROR           4u

#define GEO_WIFI_SF_GALIOS_LOADED   (1u << 0)
#define GEO_WIFI_SF_GALIOS_RUN      (1u << 1)
#define GEO_WIFI_SF_HIGH_SPEED      (1u << 2)
#define GEO_WIFI_SF_AP_OWNED        (1u << 3)

#define GEO_WIFI_ERR_NONE           0u
#define GEO_WIFI_ERR_NO_NET         1u
#define GEO_WIFI_ERR_BUSY           2u
#define GEO_WIFI_ERR_FAILED         3u

#define GEO_WIFI_START_TIMEOUT_MS   22000u /* Covers cold MT6630 WMT + 4-tier hostapd bringup (~18 s) */
#define GEO_WIFI_SWITCH_SETTLE_MS   3500u  /* Wait for CPU3 s5netd hostapd restart on 5G <-> 2.4G switch */

/* Advertising & L2CAP Low-Power Timings */
#define GEO_ADV_FAST_MS           120u
#define GEO_ADV_SLOW_MS           640u
#define GEO_ADV_SLOW_DELAY_MS     30000u  /* Switch 120ms -> 640ms after 30s unconnected */
#define GEO_CP_REQ_DELAY_MS       2000u   /* Wait 2s after connect for fast discovery & 1st sync */
#define GEO_BT_RETRY_MS           3000u   /* Retry failed /dev/stpbt init every 3s */
#define GEO_BT_INIT_GRACE_MS      6000u   /* Wait 6s before retrying silent WMT bringup */
#define GEO_BT_RETRY_MAX          6u
#define GEO_TIMER_PERIOD_MS       500u

/* HUD Top-Right Location Arrow thresholds & RGBA8 colors (0xRRGGBBAA) */
#define GEO_HUD_FRESH_SEC         300u    /* <= 5 min: Green */
#define GEO_HUD_STALE_SEC         1800u   /* > 30 min: Red (5..30 min: Amber) */
#define GEO_RGBA_HALO             0x00000078u
#define GEO_RGBA_GREEN            0x3CE07AFFu
#define GEO_RGBA_AMBER            0xF0AD14FFu
#define GEO_RGBA_RED              0xF53B3BFFu
#define GEO_RGBA_CYAN             0x38C6F4FFu
#define GEO_RGBA_WAIT             0xA8B4C0DDu

/* Verified MC801 V2.90 Live View context gating addresses (same as cinhud.c) */
#define GEO_VA_VA_MODE_U8         0x08AA0CA7u /* 1=Rec/LV, 2=Playback */
#define GEO_VA_OSD_STATE_BASE     0x0B392E90u
#define GEO_VA_OSD_SCREEN_ID      0x0B392E98u /* 0x1001=LiveView */

/* Low-Power BLE L2CAP params (Apple Accessory Design Guidelines Sec 41.6 compliant:
 *   IntervalMax * (Latency + 1) <= 2000 ms AND * 3 < SupervisionTimeout <= 6000 ms):
 *   LP ON  : 300..400 ms (240..320 * 1.25ms), Latency 3 (eff 1.6 s), Timeout 6000 ms (600 * 10ms)
 *   LP OFF : 100..150 ms ( 80..120 * 1.25ms), Latency 2 (eff 0.45 s), Timeout 4000 ms (400 * 10ms) */
#define GEO_LP_INTV_MIN           240u
#define GEO_LP_INTV_MAX           320u
#define GEO_LP_LATENCY            3u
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

static const S5GattCharDef k_geo_chars[4] = {
    /* 1: GPS_FIX_WR   7C4E0002-5A3B-4D9E-9F1A-6C8D2B4E0001 */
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
    /* 4: WIFI_CTRL    7C4E0005-5A3B-4D9E-9F1A-6C8D2B4E0001 */
    { GEO_CH_WIFI_CTRL,
      S5_GATT_PROP_READ | S5_GATT_PROP_WRITE | S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_NOTIFY, 0u,
      { 0x01u, 0x00u, 0x4Eu, 0x2Bu, 0x8Du, 0x6Cu, 0x1Au, 0x9Fu,
        0x9Eu, 0x4Du, 0x3Bu, 0x5Au, 0x05u, 0x00u, 0x4Eu, 0x7Cu } },
};

static const S5TrEntry k_geo_tr[] = {
    TRANSLATION("geo.dlg.no_net.msg",   S5_LANG_EN, "CPU3 net/BT bridge (s5netd) not found.\nGPS Sync requires NET base FW:\nS5___V29_DEVKIT_NET.bin"),
    TRANSLATION("geo.dlg.no_net.msg",   S5_LANG_ZH, "未检测到 CPU3 蓝牙桥接 (s5netd)\nGPS同步需刷入 NET 底座固件:\nS5___V29_DEVKIT_NET.bin"),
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
    TRANSLATION("geo.item.en",          S5_LANG_EN, "GPS Sync"),
    TRANSLATION("geo.item.en",          S5_LANG_ZH, "GPS同步"),
    TRANSLATION("geo.item.hud_en",      S5_LANG_EN, "Location Arrow"),
    TRANSLATION("geo.item.hud_en",      S5_LANG_ZH, "右上角定位箭头"),
    TRANSLATION("geo.item.last_sync",   S5_LANG_EN, "Last Sync"),
    TRANSLATION("geo.item.last_sync",   S5_LANG_ZH, "上次同步"),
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
    TRANSLATION("geo.st.never",         S5_LANG_EN, "Never"),
    TRANSLATION("geo.st.never",         S5_LANG_ZH, "未同步"),
    TRANSLATION("geo.st.off",           S5_LANG_EN, "OFF (0 overhead)"),
    TRANSLATION("geo.st.off",           S5_LANG_ZH, "已关闭 (零开销)"),
    TRANSLATION("geo.st.wait_fix",      S5_LANG_EN, "Waiting for phone fix..."),
    TRANSLATION("geo.st.wait_fix",      S5_LANG_ZH, "等待手机发定位..."),
    TRANSLATION("geo.st.wait_phone",    S5_LANG_EN, "Waiting for iOS app..."),
    TRANSLATION("geo.st.wait_phone",    S5_LANG_ZH, "等待 iOS App 连接..."),
    TRANSLATION("geo.tab",              S5_LANG_EN, "GPS Sync"),
    TRANSLATION("geo.tab",              S5_LANG_ZH, "GPS同步"),
    TRANSLATION("geo.toast.bt_busy",    S5_LANG_EN, "Disable stock BT/Wi-Fi first"),
    TRANSLATION("geo.toast.bt_busy",    S5_LANG_ZH, "请先关闭原厂蓝牙/Wi-Fi"),
    TRANSLATION("geo.toast.cleared",    S5_LANG_EN, "Location fix cleared"),
    TRANSLATION("geo.toast.cleared",    S5_LANG_ZH, "已清除当前定位"),
    TRANSLATION("geo.toast.fail",       S5_LANG_EN, "Failed to start GPS Sync"),
    TRANSLATION("geo.toast.fail",       S5_LANG_ZH, "GPS同步启动失败"),
    TRANSLATION("geo.toast.no_net",     S5_LANG_EN, "NET base firmware required"),
    TRANSLATION("geo.toast.no_net",     S5_LANG_ZH, "需要刷入 NET 底座固件"),
    TRANSLATION("geo.toast.off",        S5_LANG_EN, "GPS Sync OFF (0 overhead)"),
    TRANSLATION("geo.toast.off",        S5_LANG_ZH, "GPS同步已关闭 (零开销)"),
    TRANSLATION("geo.toast.on",         S5_LANG_EN, "GPS Sync ON"),
    TRANSLATION("geo.toast.on",         S5_LANG_ZH, "GPS同步已开启"),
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
static const S5CoreApi *s_api           = 0;
static const void     *(*s_query_svc)(uint32_t fourcc, uint32_t min_ver) = 0;
static S5KvHandle       s_kv            = S5_KV_INVALID_HANDLE;
static S5SchedHandle    s_timer         = S5_SCHED_INVALID_HANDLE;
static S5UiHandle       s_hud           = S5_UI_INVALID_HANDLE;

/* BLE Remote Wi-Fi Control state (staged in GATT write, executed solely on uiTSK) */
static uint8_t  s_wifi_cmd_pend    = 0u;
static uint8_t  s_wifi_cmd_op      = 0u;
static uint8_t  s_wifi_cmd_flags   = 0u;
static uint8_t  s_wifi_cmd_seq     = 0u;
static uint8_t  s_wifi_last_seq    = 0u;
static uint8_t  s_wifi_use_tunnel  = 0u; /* 1 when client sent 'WF' tunnel over 7C4E0003 -> notify via 7C4E0004 */
static uint8_t  s_wifi_err_code    = 0u;
static uint8_t  s_wifi_starting    = 0u;
static uint8_t  s_wifi_want_ch     = 0u;
static uint8_t  s_wifi_snap_dirty  = 0u;
static uint32_t s_wifi_start_ms    = 0u;
static uint32_t s_wifi_min_ready_ms = 0u;
static uint8_t  s_wifi_fb_ap_owned = 0u; /* Standalone fallback AP when galios.s5p is absent */
static uint8_t  s_wifi_fb_ch       = 0u;
static uint8_t  s_wifi_fb_perf     = 0u;
static uint8_t  s_wifi_fb_creds_ok = 0u;
static char     s_wifi_fb_ssid[32];
static char     s_wifi_fb_psk[16];
static uint8_t  s_wifi_pkt_buf[80];
static uint32_t s_wifi_pkt_len     = 0u;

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
static int32_t          s_hud_en     = 1; /* Top-right status dot default ON (0=Off, 1=On) */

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
static uint32_t          s_bt_retry_ms      = 0u;
static volatile uint32_t s_hud_rendered_col = 0u;
static volatile uint8_t  s_hud_rendered_con = 0xFFu;
static uint8_t           s_bt_ui_dirty      = 0u;
static char              s_dev_name[16]; /* "Luminol-S5-XXXX" */

static void geo_publish_link_snap(void) {
    uint32_t fl = geo_core_lock(&s_geo);
    s_geo.link_connected = s_gatt.connected ? 1u : 0u;
    s_geo.link_cp_state  = s_gatt.conn_param_state;
    s_geo.link_interval  = s_gatt.conn_interval;
    s_geo.link_latency   = s_gatt.conn_latency;
    geo_core_unlock(&s_geo, fl);
}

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

static void geo_sync_hud_vis(void) {
    if (s_deinited || !s_api || !s_api->ui_set_hud_visible || s_hud == S5_UI_INVALID_HANDLE)
        return;
    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t geo_en = s_geo.enabled;
    geo_core_unlock(&s_geo, fl);
    int want = (geo_en && s_hud_en) ? 1 : 0;
    (void)s_api->ui_set_hud_visible(s_hud, want);
}

static int geo_is_clean_live_view(void) {
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        return 0;
    if (*(const volatile uint8_t *)(uintptr_t)GEO_VA_VA_MODE_U8 == 2u)
        return 0;
    if (s5_mmio_rd16(GEO_VA_OSD_SCREEN_ID) != 0x1001u)
        return 0;
    if (*(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 0u) != 0u ||
        *(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 1u) != 0u ||
        *(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 2u) != 0u)
        return 0;
    if (s5_mmio_rd16(GEO_VA_OSD_STATE_BASE + 4u) != 0u)
        return 0;
    if (*(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 0x43u) != 0u ||
        *(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 0x44u) != 0u)
        return 0;
    return 1;
}

static uint32_t geo_hud_pick_color(uint8_t *out_con) {
    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t  has_fix  = s_geo.has_fix;
    uint8_t  has_any  = s_geo.has_any_gps_ts;
    uint32_t sync_ms  = s_geo.last_sync_ms;
    uint8_t  link_con = s_geo.link_connected;
    geo_core_unlock(&s_geo, fl);

    if (out_con) *out_con = link_con;

    /* Explicit BT fault / busy -> Red */
    if (!link_con && s_api && s_api->bt_get_status) {
        S5BtStatus bst;
        if (s_api->bt_get_status(&bst) == 0 && bst.last_err == S5_BT_ERR_BUSY)
            return GEO_RGBA_RED;
    }

    if (has_fix && has_any) {
        int32_t delta = (int32_t)(geo_now_ms() - sync_ms);
        uint32_t age_s = (delta > 0) ? ((uint32_t)delta / 1000u) : 0u;
        if (age_s <= GEO_HUD_FRESH_SEC)
            return GEO_RGBA_GREEN; /* <= 5 min */
        if (age_s <= GEO_HUD_STALE_SEC)
            return GEO_RGBA_AMBER; /* 5..30 min */
        return GEO_RGBA_RED;       /* > 30 min */
    }

    /* No active GPS fix (boot wait or cleared) */
    return link_con ? GEO_RGBA_CYAN : GEO_RGBA_WAIT;
}

/* Exact 24x24 iOS-style 45-deg NE location pointer (polygon: (23,0)->(0,10)->(11,12)->(13,23)) */
static const uint8_t k_geo_arrow[24][2] = {
    { 22u,  2u }, /* y=0  */
    { 21u,  3u }, /* y=1  */
    { 18u,  5u }, /* y=2  */
    { 16u,  7u }, /* y=3  */
    { 14u,  8u }, /* y=4  */
    { 12u, 10u }, /* y=5  */
    {  9u, 12u }, /* y=6  */
    {  7u, 14u }, /* y=7  */
    {  5u, 16u }, /* y=8  */
    {  2u, 18u }, /* y=9  */
    {  0u, 20u }, /* y=10 (left wing widest) */
    {  5u, 14u }, /* y=11 (wing-to-notch bevel) */
    { 11u,  8u }, /* y=12 (inner notch) */
    { 11u,  7u }, /* y=13 */
    { 11u,  7u }, /* y=14 */
    { 12u,  5u }, /* y=15 */
    { 12u,  5u }, /* y=16 */
    { 12u,  5u }, /* y=17 */
    { 12u,  4u }, /* y=18 */
    { 12u,  4u }, /* y=19 */
    { 12u,  3u }, /* y=20 */
    { 13u,  2u }, /* y=21 */
    { 13u,  2u }, /* y=22 */
    { 13u,  1u }, /* y=23 */
};

static __attribute__((noinline)) void geo_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinited || !s_enable || !s_hud_en)
        return;
    if (!s_api || !s_api->gfx_fill_rrect)
        return;
    if (vp_w < 120 || vp_h < 120)
        return;
    if (!geo_is_clean_live_view())
        return;

    uint8_t con_u8 = 0u;
    uint32_t col = geo_hud_pick_color(&con_u8);
    int connected = con_u8 ? 1 : 0;
    s_hud_rendered_col = col;
    s_hud_rendered_con = con_u8;

    /* Subtle 34x34 circular dark halo in top-right corner + crisp 24x24 45-deg location arrow.
     * Filled arrow = BLE connected; hollow outline arrow = BLE waiting/disconnected. */
    const int32_t halo_d = 34;
    const int32_t hx = vp_w - halo_d - 12;
    const int32_t hy = 10;
    const int32_t ax = hx + 5;
    const int32_t ay = hy + 5;

    s_api->gfx_fill_rrect(hx, hy, halo_d, halo_d, 17, GEO_RGBA_HALO);

    for (int32_t r = 0; r < 24; ++r) {
        int32_t x0 = (int32_t)k_geo_arrow[r][0];
        int32_t w  = (int32_t)k_geo_arrow[r][1];
        if (connected || r <= 2 || r >= 20 || w <= 4) {
            s_api->gfx_fill_rrect(ax + x0, ay + r, w, 1, 0, col);
        } else if (r == 10) {
            /* Bottom edge of left wing + right stroke */
            s_api->gfx_fill_rrect(ax + x0, ay + r, 13, 1, 0, col);
            s_api->gfx_fill_rrect(ax + x0 + w - 3, ay + r, 3, 1, 0, col);
        } else if (r == 11) {
            s_api->gfx_fill_rrect(ax + x0, ay + r, 9, 1, 0, col);
            s_api->gfx_fill_rrect(ax + x0 + w - 3, ay + r, 3, 1, 0, col);
        } else {
            int32_t st = (r < 10) ? 3 : 2;
            s_api->gfx_fill_rrect(ax + x0, ay + r, st, 1, 0, col);
            s_api->gfx_fill_rrect(ax + x0 + w - st, ay + r, st, 1, 0, col);
        }
    }
}

static void geo_hud_poke_if_changed(void) {
    if (s_deinited || !s_enable || !s_hud_en || s_hud == S5_UI_INVALID_HANDLE)
        return;
    if (!geo_is_clean_live_view())
        return;
    uint8_t con = 0u;
    uint32_t col = geo_hud_pick_color(&con);
    if (col != s_hud_rendered_col || con != s_hud_rendered_con) {
        if (s_api && s_api->ui_set_hud_visible)
            (void)s_api->ui_set_hud_visible(s_hud, 1);
    }
}

static __attribute__((noinline)) void geo_log_kv2(const char *tag, const char *k1, int32_t v1,
                                                   const char *k2, int32_t v2) {
    if (!S5_API_LOG_ENABLED(s_api)) return;
    char b[96];
    uint32_t p = 0u;
    b[0] = '\0';
    geo_fmt_str(b, &p, sizeof(b), "[geo] ");
    geo_fmt_str(b, &p, sizeof(b), tag);
    if (k1) {
        geo_fmt_str(b, &p, sizeof(b), " ");
        geo_fmt_str(b, &p, sizeof(b), k1);
        geo_fmt_str(b, &p, sizeof(b), "=");
        geo_fmt_i32(b, &p, sizeof(b), v1);
    }
    if (k2) {
        geo_fmt_str(b, &p, sizeof(b), " ");
        geo_fmt_str(b, &p, sizeof(b), k2);
        geo_fmt_str(b, &p, sizeof(b), "=");
        geo_fmt_i32(b, &p, sizeof(b), v2);
    }
    geo_fmt_str(b, &p, sizeof(b), "\n");
    S5_API_LOG(s_api, b);
}

static __attribute__((noinline)) void geo_log_conn_params(const char *tag, uint16_t intv,
                                                          uint16_t lat, uint16_t tout,
                                                          int32_t extra) {
    if (!S5_API_LOG_ENABLED(s_api)) return;
    char b[112];
    uint32_t p = 0u;
    b[0] = '\0';
    geo_fmt_str(b, &p, sizeof(b), "[geo] ");
    geo_fmt_str(b, &p, sizeof(b), tag);
    geo_fmt_str(b, &p, sizeof(b), " intv=");
    geo_fmt_u32(b, &p, sizeof(b), ((uint32_t)intv * 5u) >> 2);
    geo_fmt_str(b, &p, sizeof(b), "ms L=");
    geo_fmt_u32(b, &p, sizeof(b), lat);
    geo_fmt_str(b, &p, sizeof(b), " T=");
    geo_fmt_u32(b, &p, sizeof(b), (uint32_t)tout * 10u);
    geo_fmt_str(b, &p, sizeof(b), "ms x=");
    geo_fmt_i32(b, &p, sizeof(b), extra);
    geo_fmt_str(b, &p, sizeof(b), "\n");
    S5_API_LOG(s_api, b);
}

static __attribute__((noinline)) void geo_log_bt_status(const S5BtStatus *st) {
    if (!S5_API_LOG_ENABLED(s_api) || !st) return;
    char b[112];
    uint32_t p = 0u;
    b[0] = '\0';
    geo_fmt_str(b, &p, sizeof(b), "[geo] bt_st en=");
    geo_fmt_u32(b, &p, sizeof(b), st->enabled);
    geo_fmt_str(b, &p, sizeof(b), " rdy=");
    geo_fmt_u32(b, &p, sizeof(b), st->ready);
    geo_fmt_str(b, &p, sizeof(b), " adv=");
    geo_fmt_u32(b, &p, sizeof(b), st->advertising);
    geo_fmt_str(b, &p, sizeof(b), " err=");
    geo_fmt_i32(b, &p, sizeof(b), st->last_err);
    geo_fmt_str(b, &p, sizeof(b), " bd=");
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (i > 0u) geo_fmt_str(b, &p, sizeof(b), ":");
        geo_fmt_hex2(b, &p, sizeof(b), st->local_addr[i]);
    }
    geo_fmt_str(b, &p, sizeof(b), "\n");
    S5_API_LOG(s_api, b);
}

static __attribute__((noinline)) void geo_log_gps_rx(void) {
    if (!S5_API_LOG_ENABLED(s_api)) return;
    uint32_t fl = geo_core_lock(&s_geo);
    int32_t  lat = s_geo.lat_1e7;
    int32_t  lon = s_geo.lon_1e7;
    int16_t  alt = s_geo.alt_m;
    uint16_t cnt = s_geo.gps_rx_count;
    geo_core_unlock(&s_geo, fl);

    char b[112];
    uint32_t p = 0u;
    b[0] = '\0';
    geo_fmt_str(b, &p, sizeof(b), "[geo] rx gps #");
    geo_fmt_u32(b, &p, sizeof(b), cnt);
    geo_fmt_str(b, &p, sizeof(b), " ");
    geo_fmt_deg4(b, &p, sizeof(b), lat, GEO_LAT_MAX_1E7, 'N', 'S');
    geo_fmt_str(b, &p, sizeof(b), " ");
    geo_fmt_deg4(b, &p, sizeof(b), lon, GEO_LON_MAX_1E7, 'E', 'W');
    geo_fmt_str(b, &p, sizeof(b), " ");
    geo_fmt_i32(b, &p, sizeof(b), alt);
    geo_fmt_str(b, &p, sizeof(b), "m\n");
    S5_API_LOG(s_api, b);
}

static __attribute__((noinline)) void geo_log_time_rx(void) {
    if (!S5_API_LOG_ENABLED(s_api)) return;
    uint32_t fl = geo_core_lock(&s_geo);
    GeoClkDt12 dt = s_geo.pending_dt;
    int16_t tz    = s_geo.clk_tz_min;
    uint8_t dst   = s_geo.clk_dst;
    geo_core_unlock(&s_geo, fl);

    char b[112];
    uint32_t p = 0u;
    b[0] = '\0';
    geo_fmt_str(b, &p, sizeof(b), "[geo] rx time ");
    geo_fmt_u32(b, &p, sizeof(b), dt.year);
    geo_fmt_str(b, &p, sizeof(b), "-");
    geo_fmt_u2(b, &p, sizeof(b), dt.month);
    geo_fmt_str(b, &p, sizeof(b), "-");
    geo_fmt_u2(b, &p, sizeof(b), dt.day);
    geo_fmt_str(b, &p, sizeof(b), " ");
    geo_fmt_hms(b, &p, sizeof(b), dt.hour, dt.minute, dt.second);
    geo_fmt_str(b, &p, sizeof(b), "Z tz=");
    geo_fmt_i32(b, &p, sizeof(b), tz);
    geo_fmt_str(b, &p, sizeof(b), " dst=");
    geo_fmt_u32(b, &p, sizeof(b), dst);
    geo_fmt_str(b, &p, sizeof(b), "\n");
    S5_API_LOG(s_api, b);
}

static __attribute__((noinline)) void geo_log_fw_applied(const char *what, uint8_t ok,
                                                         uint8_t h, uint8_t m, uint8_t s,
                                                         uint32_t cnt) {
    if (!S5_API_LOG_ENABLED(s_api)) return;
    char b[96];
    uint32_t p = 0u;
    b[0] = '\0';
    geo_fmt_str(b, &p, sizeof(b), "[geo] fw ");
    geo_fmt_str(b, &p, sizeof(b), what);
    geo_fmt_str(b, &p, sizeof(b), " #");
    geo_fmt_u32(b, &p, sizeof(b), cnt);
    if (ok) {
        geo_fmt_str(b, &p, sizeof(b), " rtc=");
        geo_fmt_hms(b, &p, sizeof(b), h, m, s);
    }
    geo_fmt_str(b, &p, sizeof(b), "\n");
    S5_API_LOG(s_api, b);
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
    while (s_dev_name[nlen] && nlen < (uint32_t)(sizeof(s_dev_name) - 1u)) nlen++;
    sr[0] = (uint8_t)(nlen + 1u);
    sr[1] = 0x09u; /* Complete Local Name */
    memcpy(sr + 2u, s_dev_name, nlen);

    uint16_t intv = slow_mode ? GEO_ADV_SLOW_MS : GEO_ADV_FAST_MS;
    int rc = s_api->bt_adv_raw(1u, intv, adv, (uint8_t)sizeof(adv), sr, (uint8_t)(nlen + 2u));
    geo_log_kv2(slow_mode ? "adv_slow" : "adv_fast", "ms", (int32_t)intv, "rc", rc);
    if (rc == 0) {
        s_adv_slow = slow_mode ? 1u : 0u;
        if (!slow_mode) s_adv_start_ms = geo_now_ms();
    }
}

static void geo_send_status_notify(uint8_t cmd) {
    if (!s_gatt.connected) return;
    uint8_t lp_act = (s_gatt.conn_interval >= 160u) ? 1u : 0u;
    uint8_t payload[8];
    geo_pack_status8(&s_geo, geo_now_ms(), lp_act, cmd, payload);
    int rc = s5_gatt_notify(&s_gatt, GEO_CH_STATUS, payload, (uint32_t)sizeof(payload));
    geo_log_kv2("tx_status", "cmd", (int32_t)cmd, "rc", rc);
}

static void geo_request_conn_params_now(void) {
    if (!s_gatt.connected) return;
    int rc;
    if (s_lp_ble) {
        rc = s5_gatt_request_conn_params(&s_gatt, GEO_LP_INTV_MIN, GEO_LP_INTV_MAX,
                                         GEO_LP_LATENCY, GEO_LP_TIMEOUT);
        geo_log_conn_params("cp_req_lp", GEO_LP_INTV_MAX, GEO_LP_LATENCY, GEO_LP_TIMEOUT, rc);
    } else {
        rc = s5_gatt_request_conn_params(&s_gatt, GEO_FAST_INTV_MIN, GEO_FAST_INTV_MAX,
                                         GEO_FAST_LATENCY, GEO_FAST_TIMEOUT);
        geo_log_conn_params("cp_req_fast", GEO_FAST_INTV_MAX, GEO_FAST_LATENCY, GEO_FAST_TIMEOUT, rc);
    }
    geo_publish_link_snap();
}

static const S5GaliosSvc *geo_query_galios_svc(void) {
    if (!s_query_svc) return 0;
    const S5GaliosSvc *svc = (const S5GaliosSvc *)s_query_svc(S5_SVC_GALIOS, S5_GALIOS_SVC_VER);
    if (!svc || svc->struct_size < (uint32_t)sizeof(S5GaliosSvc))
        return 0;
    return svc;
}

static void geo_wifi_ensure_fb_creds(void) {
    if (s_wifi_fb_creds_ok) return;
    int32_t seed_i32 = 0;
    uint32_t seed = 0u;
    if (s_kv != S5_KV_INVALID_HANDLE && s_api && s_api->kv_get_i32 &&
        s_api->kv_get_i32(s_kv, "ap_seed", &seed_i32) == S5_KV_OK && seed_i32 != 0) {
        seed = (uint32_t)seed_i32;
    } else {
        seed = geo_now_ms() ^ ((uint32_t)(uintptr_t)&s_geo * 2654435761u) ^ 0xA51F7C3Du;
        if (seed == 0u) seed = 0x5EED1234u;
        if (s_kv != S5_KV_INVALID_HANDLE && s_api && s_api->kv_set_i32)
            (void)s_api->kv_set_i32(s_kv, "ap_seed", (int32_t)seed);
    }
    uint32_t n = 0u;
    while (s_dev_name[n] && n + 1u < sizeof(s_wifi_fb_ssid)) {
        s_wifi_fb_ssid[n] = s_dev_name[n];
        n++;
    }
    s_wifi_fb_ssid[n] = '\0';
    static const char k_psk[33] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    uint32_t x = seed;
    for (uint32_t i = 0u; i < 10u; ++i) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        s_wifi_fb_psk[i] = k_psk[x & 31u];
    }
    s_wifi_fb_psk[10] = '\0';
    s_wifi_fb_creds_ok = 1u;
}

static int geo_is_ap_iface(const S5NetStatus *ns) {
    if (!ns) return 0;
    if (ns->if_name[0] != '\0') {
        return (ns->if_name[0] == 'a' && ns->if_name[1] == 'p' &&
                ns->if_name[2] == '0' && ns->if_name[3] == '\0') ? 1 : 0;
    }
    return (ns->ipv4_be == 0x0136A8C0u) ? 1 : 0;
}

/* Build compact binary WIFI_CTRL status packet (16B header + ssid + optional AP psk).
 * Accepts pre-queried galios & s5_net snapshots so geo_wifi_process_ui() avoids double IPC reads. */
static uint32_t geo_wifi_build_pkt_ui(uint8_t out_buf[80], const S5GaliosSvc *gal,
                                      int has_gi, const S5GaliosWifiInfo *gi,
                                      int has_ns, const S5NetStatus *ns) {
    uint8_t  flags    = 0u;
    uint32_t ipv4_be  = 0u;
    uint16_t tcp_port = 0u;
    uint8_t  band     = 0u;
    uint8_t  channel  = 0u;
    const char *ssid  = 0;
    const char *psk   = 0;

    if (gal) flags |= GEO_WIFI_SF_GALIOS_LOADED;
    if (has_gi && gi) {
        if (gi->flags & S5_GAL_WIFI_F_RUNNING)    flags |= GEO_WIFI_SF_GALIOS_RUN;
        if (gi->flags & S5_GAL_WIFI_F_HIGH_SPEED) flags |= GEO_WIFI_SF_HIGH_SPEED;
        if (gi->flags & S5_GAL_WIFI_F_AP_ACTIVE)  flags |= GEO_WIFI_SF_AP_OWNED;
        if (gi->flags & S5_GAL_WIFI_F_WIFI_UP)    ipv4_be = gi->ipv4_be;
        tcp_port = gi->tcp_port;
        band     = gi->band;
        channel  = gi->channel;
        if (gi->ssid[0]) ssid = gi->ssid;
        if ((gi->flags & S5_GAL_WIFI_F_AP_ACTIVE) || s_wifi_starting) {
            if (gi->psk[0]) psk = gi->psk;
        }
    } else {
        if (has_ns && ns && ns->wifi_up && ns->ipv4_be != 0u) ipv4_be = ns->ipv4_be;
        if (s_wifi_fb_perf) flags |= GEO_WIFI_SF_HIGH_SPEED;
    }

    /* Single unified fallback AP credential fill (covers both galios-absent & hot-loaded-after-fb) */
    if ((flags & GEO_WIFI_SF_AP_OWNED) == 0u && s_wifi_fb_ap_owned) {
        flags  |= GEO_WIFI_SF_AP_OWNED;
        channel = s_wifi_fb_ch;
        band    = (s_wifi_fb_ch == 6u) ? 2u : 5u;
        geo_wifi_ensure_fb_creds();
        ssid = s_wifi_fb_ssid;
        psk  = s_wifi_fb_psk;
    }

    uint8_t wifi_up = (ipv4_be != 0u) ? 1u : 0u;
    uint8_t state   = GEO_WIFI_ST_OFF;
    if (s_wifi_err_code != GEO_WIFI_ERR_NONE) {
        state = GEO_WIFI_ST_ERROR;
    } else if (s_wifi_starting) {
        /* Report STARTING while AP bringup or 5G <-> 2.4G band switch settle is in progress */
        state = GEO_WIFI_ST_STARTING;
    } else if (wifi_up) {
        state = (flags & GEO_WIFI_SF_AP_OWNED) ? GEO_WIFI_ST_AP_READY : GEO_WIFI_ST_STA_READY;
        if (state == GEO_WIFI_ST_STA_READY) {
            /* NEVER transmit any PSK for external STA / home LAN Wi-Fi! */
            psk = 0;
        }
    }

    uint32_t slen = 0u;
    if (ssid) { while (ssid[slen] && slen < 31u) slen++; }
    uint32_t plen = 0u;
    if (psk && (state == GEO_WIFI_ST_AP_READY || state == GEO_WIFI_ST_STARTING)) {
        while (psk[plen] && plen < 31u) plen++;
    }

    memset(out_buf, 0, 16u);
    out_buf[0]  = GEO_WIFI_PROTO_VER;
    out_buf[1]  = state;
    out_buf[2]  = flags;
    out_buf[3]  = band;
    out_buf[4]  = channel;
    out_buf[5]  = s_wifi_err_code;
    out_buf[6]  = s_wifi_last_seq;
    out_buf[7]  = (uint8_t)slen;
    /* ipv4_be is stored in network byte order (e.g. C0 A8 36 01) */
    memcpy(out_buf + 8u, &ipv4_be, 4u);
    out_buf[12] = (uint8_t)(tcp_port & 0xFFu);
    out_buf[13] = (uint8_t)((tcp_port >> 8) & 0xFFu);
    out_buf[14] = (uint8_t)plen;
    out_buf[15] = 0u;
    if (slen > 0u) memcpy(out_buf + 16u, ssid, slen);
    if (plen > 0u) memcpy(out_buf + 16u + slen, psk, plen);
    return 16u + slen + plen;
}

/* Publish WIFI_CTRL status snapshot & notify peer (native 7C4E0005 or 'WF' tunnel on 7C4E0004).
 * NOTE (P2-6): AP_READY payload is ~41B (max 78B, tunneled 80B). BLE clients should negotiate
 * ATT MTU >= 85B (iOS negotiates 185B automatically) or issue a GATT Read when truncated. */
static __attribute__((noinline)) void geo_wifi_publish_and_notify(const uint8_t pkt[80],
                                                                  uint32_t len, int do_notify) {
    geo_ctrl_lock();
    if (len > sizeof(s_wifi_pkt_buf)) len = (uint32_t)sizeof(s_wifi_pkt_buf);
    memcpy(s_wifi_pkt_buf, pkt, len);
    s_wifi_pkt_len = len;
    if (do_notify && s_gatt.connected) {
        if (s_wifi_use_tunnel) {
            uint8_t tun[82];
            tun[0] = GEO_WIFI_TUNNEL_M0;
            tun[1] = GEO_WIFI_TUNNEL_M1;
            memcpy(tun + 2u, s_wifi_pkt_buf, s_wifi_pkt_len);
            (void)s5_gatt_notify(&s_gatt, GEO_CH_STATUS, tun, 2u + s_wifi_pkt_len);
        } else {
            (void)s5_gatt_notify(&s_gatt, GEO_CH_WIFI_CTRL, s_wifi_pkt_buf, s_wifi_pkt_len);
        }
    }
    geo_ctrl_unlock();
}

static void geo_wifi_clear_state_locked(void) {
    s_wifi_cmd_pend     = 0u;
    s_wifi_starting     = 0u;
    s_wifi_want_ch      = 0u;
    s_wifi_snap_dirty   = 0u;
    s_wifi_use_tunnel   = 0u;
    s_wifi_err_code     = GEO_WIFI_ERR_NONE;
    s_wifi_min_ready_ms = 0u;
    s_wifi_pkt_len      = 0u;
    memset(s_wifi_pkt_buf, 0, sizeof(s_wifi_pkt_buf));
}

static __attribute__((noinline)) void geo_wifi_process_ui(uint32_t now_ms, int has_cmd,
                                                          uint8_t op, uint8_t cmd_flags,
                                                          uint8_t seq, int refresh_snap) {
    int should_notify = 0;
    const S5GaliosSvc *gal = geo_query_galios_svc();

    if (has_cmd) {
        /* Silent tunnel poll (QUERY with seq=0) refreshes status without clobbering in-flight seq/err */
        int silent_poll = (op == GEO_WIFI_CMD_QUERY && seq == 0u) ? 1 : 0;
        if (!silent_poll) {
            s_wifi_last_seq = seq;
            s_wifi_err_code = GEO_WIFI_ERR_NONE;
        }
        uint8_t want_hs = (cmd_flags & GEO_WIFI_CF_HIGH_SPEED) ? 1u : 0u;
        geo_log_kv2("wifi_cmd", "op", (int32_t)op, "seq", (int32_t)seq);

        if (op == GEO_WIFI_CMD_QUERY) {
            should_notify = 1;
        } else if (op == GEO_WIFI_CMD_START_AP_5G || op == GEO_WIFI_CMD_START_AP_2G) {
            uint8_t band    = (op == GEO_WIFI_CMD_START_AP_2G) ? 2u : 5u;
            uint8_t want_ch = (band == 2u) ? 6u : 36u;
            int net_up = (s_api && s_api->net_is_enabled && s_api->net_is_enabled()) ? 1 : 0;

            /* Snapshot pre-command channel & link state so 5G <-> 2.4G switches wait for CPU3 hostapd restart */
            uint8_t prev_ap_ch = 0u;
            int     was_wifi_up = 0;
            if (net_up) {
                S5NetStatus pns;
                memset(&pns, 0, sizeof(pns));
                if (s_api->net_get_status && s_api->net_get_status(&pns) == 0 &&
                    pns.wifi_up && pns.ipv4_be != 0u) {
                    was_wifi_up = 1;
                }
                if (gal && gal->get_wifi_info) {
                    S5GaliosWifiInfo pgi;
                    memset(&pgi, 0, sizeof(pgi));
                    if (gal->get_wifi_info(&pgi) == 0 && (pgi.flags & S5_GAL_WIFI_F_AP_ACTIVE))
                        prev_ap_ch = pgi.channel;
                } else if (s_wifi_fb_ap_owned) {
                    prev_ap_ch = s_wifi_fb_ch;
                }
            }

            if (!net_up) {
                s_wifi_starting = 0u;
                s_wifi_want_ch  = 0u;
                s_wifi_err_code = GEO_WIFI_ERR_NO_NET;
            } else if (gal && gal->remote_start) {
                int rc = gal->remote_start(band, want_hs);
                if (rc == 0) {
                    if (s_wifi_fb_ap_owned) {
                        s_wifi_fb_ap_owned = 0u;
                        s_wifi_fb_ch       = 0u;
                        s_wifi_fb_perf     = 0u;
                    }
                    s_wifi_starting     = 1u;
                    s_wifi_want_ch      = want_ch;
                    s_wifi_start_ms     = now_ms;
                    s_wifi_min_ready_ms = (was_wifi_up && prev_ap_ch != 0u && prev_ap_ch != want_ch)
                                        ? (now_ms + GEO_WIFI_SWITCH_SETTLE_MS) : now_ms;
                } else {
                    s_wifi_starting = 0u;
                    s_wifi_want_ch  = 0u;
                    s_wifi_err_code = (rc == S5_NET_ERR_BUSY) ? GEO_WIFI_ERR_BUSY : GEO_WIFI_ERR_FAILED;
                }
            } else if (s_api->net_wifi_ctrl) {
                S5NetStatus ns0;
                memset(&ns0, 0, sizeof(ns0));
                int ext_sta = (!s_wifi_fb_ap_owned && s_api->net_get_status &&
                               s_api->net_get_status(&ns0) == 0 &&
                               ns0.wifi_up && ns0.ipv4_be != 0u && !geo_is_ap_iface(&ns0)) ? 1 : 0;
                if (ext_sta) {
                    s_wifi_starting = 0u;
                    s_wifi_want_ch  = 0u;
                } else {
                    int rc = S5_NET_OK;
                    if (!s_wifi_fb_ap_owned || s_wifi_fb_ch != want_ch) {
                        geo_wifi_ensure_fb_creds();
                        S5NetWifiCtrlReq req;
                        memset(&req, 0, sizeof(req));
                        req.mode    = S5_NET_WIFI_MODE_AP;
                        req.channel = want_ch;
                        req.flags   = want_hs ? S5_NET_WIFI_F_HIGH_SPEED : 0u;
                        req.ipv4_be = 0u;
                        for (uint32_t i = 0u; s_wifi_fb_ssid[i] && i < 31u; ++i) req.ssid[i] = s_wifi_fb_ssid[i];
                        for (uint32_t i = 0u; s_wifi_fb_psk[i]  && i < 63u; ++i) req.psk[i]  = s_wifi_fb_psk[i];
                        rc = s_api->net_wifi_ctrl(&req);
                        if (rc == S5_NET_OK) {
                            s_wifi_fb_ap_owned = 1u;
                            s_wifi_fb_ch       = want_ch;
                            s_wifi_fb_perf     = want_hs;
                        }
                    } else if (want_hs != s_wifi_fb_perf) {
                        S5NetWifiCtrlReq preq;
                        memset(&preq, 0, sizeof(preq));
                        preq.mode  = S5_NET_WIFI_MODE_PERF;
                        preq.flags = want_hs ? S5_NET_WIFI_F_HIGH_SPEED : 0u;
                        if (s_api->net_wifi_ctrl(&preq) == S5_NET_OK) s_wifi_fb_perf = want_hs;
                    }
                    if (rc == S5_NET_OK) {
                        s_wifi_starting     = 1u;
                        s_wifi_want_ch      = want_ch;
                        s_wifi_start_ms     = now_ms;
                        s_wifi_min_ready_ms = (was_wifi_up && prev_ap_ch != 0u && prev_ap_ch != want_ch)
                                            ? (now_ms + GEO_WIFI_SWITCH_SETTLE_MS) : now_ms;
                    } else {
                        s_wifi_starting = 0u;
                        s_wifi_want_ch  = 0u;
                        s_wifi_err_code = (rc == S5_NET_ERR_BUSY) ? GEO_WIFI_ERR_BUSY : GEO_WIFI_ERR_FAILED;
                    }
                }
            } else {
                s_wifi_starting = 0u;
                s_wifi_want_ch  = 0u;
                s_wifi_err_code = GEO_WIFI_ERR_FAILED;
            }
            should_notify = 1;
        } else if (op == GEO_WIFI_CMD_STOP) {
            s_wifi_starting = 0u;
            s_wifi_want_ch  = 0u;
            uint8_t stop_gal = (cmd_flags & GEO_WIFI_CF_STOP_GAL) ? 1u : 0u;
            if (gal && gal->remote_stop) {
                (void)gal->remote_stop(stop_gal);
            }
            if (s_wifi_fb_ap_owned && s_api && s_api->net_wifi_ctrl) {
                S5NetWifiCtrlReq req;
                memset(&req, 0, sizeof(req));
                req.mode = S5_NET_WIFI_MODE_STOP;
                (void)s_api->net_wifi_ctrl(&req);
                s_wifi_fb_ap_owned = 0u;
                s_wifi_fb_ch       = 0u;
                s_wifi_fb_perf     = 0u;
            }
            should_notify = 1;
        }
    }

    if (!s_wifi_starting && !should_notify && !refresh_snap && s_wifi_err_code == GEO_WIFI_ERR_NONE)
        return;

    /* Single snapshot fetch reused for both state transition check and packet build */
    S5GaliosWifiInfo gi;
    memset(&gi, 0, sizeof(gi));
    int has_gi = (gal && gal->get_wifi_info && gal->get_wifi_info(&gi) == 0) ? 1 : 0;

    S5NetStatus ns;
    memset(&ns, 0, sizeof(ns));
    int has_ns = (s_api && s_api->net_get_status && s_api->net_get_status(&ns) == 0) ? 1 : 0;
    int wifi_up = (has_ns && ns.wifi_up && ns.ipv4_be != 0u) ? 1 : 0;

    /* BUG-4: Never stay permanently stuck in ERROR if Wi-Fi comes up cleanly afterwards */
    if (!s_wifi_starting && s_wifi_err_code != GEO_WIFI_ERR_NONE && wifi_up) {
        s_wifi_err_code = GEO_WIFI_ERR_NONE;
        should_notify   = 1;
    }

    if (s_wifi_starting) {
        int ready = 0;
        if (wifi_up && (int32_t)(now_ms - s_wifi_min_ready_ms) >= 0) {
            uint8_t ap_active = has_gi ? ((gi.flags & S5_GAL_WIFI_F_AP_ACTIVE) ? 1u : 0u)
                                       : s_wifi_fb_ap_owned;
            uint8_t cur_ch    = has_gi ? gi.channel : s_wifi_fb_ch;
            /* Ready if external STA is up OR our AP is active on the requested channel */
            if (!ap_active && !geo_is_ap_iface(&ns)) {
                ready = 1;
            } else if (ap_active && (s_wifi_want_ch == 0u || cur_ch == s_wifi_want_ch)) {
                ready = 1;
            }
        }
        if (ready) {
            s_wifi_starting = 0u;
            s_wifi_want_ch  = 0u;
            should_notify   = 1;
        } else if ((int32_t)(now_ms - s_wifi_start_ms) >= (int32_t)GEO_WIFI_START_TIMEOUT_MS) {
            s_wifi_starting = 0u;
            s_wifi_want_ch  = 0u;
            s_wifi_err_code = GEO_WIFI_ERR_FAILED;
            should_notify   = 1;
        }
    }

    if (should_notify || refresh_snap) {
        uint8_t tmp[80];
        uint32_t n = geo_wifi_build_pkt_ui(tmp, gal, has_gi, &gi, has_ns, &ns);
        geo_wifi_publish_and_notify(tmp, n, should_notify);
    }
}

static int geo_gatt_on_read(void *user_ctx, uint16_t char_id, uint8_t *out, uint32_t cap) {
    (void)user_ctx;
    if (char_id == GEO_CH_STATUS && cap >= 8u) {
        uint8_t lp_act = (s_gatt.conn_interval >= 160u) ? 1u : 0u;
        geo_pack_status8(&s_geo, geo_now_ms(), lp_act, GEO_CMD_INFO, out);
        return 8;
    }
    if (char_id == GEO_CH_WIFI_CTRL && cap >= 16u) {
        if (s_wifi_pkt_len >= 16u && s_wifi_pkt_len <= cap) {
            memcpy(out, s_wifi_pkt_buf, s_wifi_pkt_len);
            return (int)s_wifi_pkt_len;
        }
        /* Initial snapshot not yet built: return clean 16B OFF frame and mark dirty for timer */
        memset(out, 0, 16u);
        out[0] = GEO_WIFI_PROTO_VER;
        out[1] = GEO_WIFI_ST_OFF;
        s_wifi_snap_dirty = 1u;
        return 16;
    }
    return 0;
}

static void geo_gatt_on_write(void *user_ctx, uint16_t char_id, const uint8_t *data,
                              uint32_t len, int is_cmd) {
    (void)user_ctx; (void)is_cmd;
    if (char_id == GEO_CH_GPS_FIX) {
        int rc = geo_stage_gps16(&s_geo, data, len, geo_now_ms());
        if (rc == 0) {
            geo_log_gps_rx();
        } else if (rc == 1) {
            S5_API_LOG(s_api, "[geo] rx gps clear ('V')\n");
        } else {
            geo_log_kv2("rx_gps_drop", "rc", rc, "len", (int32_t)len);
        }
    } else if (char_id == GEO_CH_TIME_SYNC) {
        /* Zero-cache tunnel: 6-byte ['W','F', proto=1, op, flags, seq] bypasses iOS GATT cache
         * (normal time sync packets are strictly 10 bytes -> zero collision). */
        if (data && len == 6u &&
            data[0] == GEO_WIFI_TUNNEL_M0 && data[1] == GEO_WIFI_TUNNEL_M1 &&
            data[2] == GEO_WIFI_PROTO_VER) {
            s_wifi_use_tunnel = 1u;
            s_wifi_cmd_op     = data[3];
            s_wifi_cmd_flags  = data[4];
            s_wifi_cmd_seq    = data[5];
            s_wifi_cmd_pend   = 1u;
            return;
        }
        int rc = geo_stage_time10(&s_geo, data, len);
        if (rc == 0) {
            geo_log_time_rx();
        } else {
            geo_log_kv2("rx_time_drop", "rc", rc, "len", (int32_t)len);
        }
    } else if (char_id == GEO_CH_WIFI_CTRL) {
        if (data && len >= 4u && data[0] == GEO_WIFI_PROTO_VER) {
            s_wifi_use_tunnel = 0u;
            s_wifi_cmd_op     = data[1];
            s_wifi_cmd_flags  = data[2];
            s_wifi_cmd_seq    = data[3];
            s_wifi_cmd_pend   = 1u;
        }
    }
}

static void geo_gatt_on_conn(void *user_ctx, uint32_t ev, uint32_t arg) {
    (void)user_ctx;
    if (ev == S5_GATT_EV_CONNECTED) {
        s_conn_ms         = geo_now_ms();
        s_cp_armed        = 1u; /* Request low-power L2CAP params after 2s discovery window */
        s_wifi_use_tunnel = 0u;
        s_wifi_snap_dirty = 1u; /* Refresh WIFI_CTRL snapshot promptly on next timer tick */
        geo_log_conn_params("BLE_conn", s_gatt.conn_interval, s_gatt.conn_latency,
                            s_gatt.conn_timeout, (int32_t)s_gatt.conn_count);
    } else if (ev == S5_GATT_EV_DISCONNECTED) {
        s_cp_armed        = 0u;
        s_wifi_use_tunnel = 0u;
        geo_log_kv2("BLE_disc", "rsn", (int32_t)arg, "rx_att", (int32_t)s_gatt.rx_att_pkts);
        if (s_bt_active && !s_deinited)
            geo_start_adv(0); /* Fast 120ms adv for 30s so phone can reconnect promptly */
    } else if (ev == S5_GATT_EV_MTU_CHANGED) {
        geo_log_kv2("BLE_mtu", "mtu", (int32_t)arg, 0, 0);
    } else if (ev == S5_GATT_EV_CP_RSP) {
        geo_log_kv2((arg == 0u) ? "cp_rsp_OK" : "cp_rsp_REJ", "code", (int32_t)arg, 0, 0);
    } else if (ev == S5_GATT_EV_CONN_UPDATED) {
        geo_log_conn_params("BLE_upd", s_gatt.conn_interval, s_gatt.conn_latency,
                            s_gatt.conn_timeout, (int32_t)s_gatt.conn_param_state);
        geo_send_status_notify(GEO_CMD_INFO);
    }
    geo_publish_link_snap();
    s_bt_ui_dirty = 1u;
}

static void geo_bt_ev_cb(void *ctx, uint32_t ev_type, const void *data, uint32_t len) {
    (void)ctx;
    if (s_deinited) return;

    int need_ui = 0;
    geo_ctrl_lock();
    if (s_bt_active && !s_deinited) {
        s_bt_ui_dirty = 0u;
        if (ev_type == S5_BT_EV_STATUS && data && len >= sizeof(S5BtStatus)) {
            const S5BtStatus *st = (const S5BtStatus *)data;
            geo_log_bt_status(st);
            if (st->ready) {
                s_bt_retries = 0u;
                if (!st->advertising && !s_gatt.connected)
                    geo_start_adv(0);
            }
            need_ui = 1;
        } else if (ev_type == S5_BT_EV_HCI_RX && data && len > 0u) {
            s5_gatt_on_hci_rx(&s_gatt, (const uint8_t *)data, len);
            if (s_bt_ui_dirty) need_ui = 1;
        }
    }
    geo_ctrl_unlock();

    if (need_ui)
        geo_ui_refresh_if_open();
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
    geo_publish_link_snap();
}

static void geo_timer_cb(void *ctx, uint32_t tick_ms) {
    (void)ctx;
    if (!s_enable || s_deinited) return;

    uint32_t now_ms = (tick_ms != 0u) ? tick_ms : geo_now_ms();
    int need_ui  = 0;
    int fused    = 0;

    geo_ctrl_lock();
    if (!s_enable || s_deinited) {
        geo_ctrl_unlock();
        return;
    }

    /* 1. Apply staged GPS / Clock updates on uiTSK (sole writer to 0x066F0D72 & RTC) */
    uint32_t did = geo_service_on_ui(&s_geo, now_ms);
    if (did & 1u) {
        uint32_t fl_g = geo_core_lock(&s_geo);
        uint8_t cur_fix = s_geo.has_fix;
        uint8_t rok = s_geo.last_gps_rtc_ok;
        uint8_t rh = s_geo.last_gps_h, rm = s_geo.last_gps_m, rs = s_geo.last_gps_s;
        uint16_t gcnt = s_geo.gps_rx_count;
        geo_core_unlock(&s_geo, fl_g);
        geo_log_fw_applied(cur_fix ? "gps_ok" : "gps_clr", rok, rh, rm, rs, gcnt);
        if (cur_fix != s_last_notified_fix) {
            s_last_notified_fix = cur_fix;
            if (!(did & 2u))
                geo_send_status_notify(GEO_CMD_INFO);
        }
    }
    if (did & 2u) {
        uint32_t fl_c = geo_core_lock(&s_geo);
        uint8_t cok = s_geo.last_clk_rtc_ok;
        uint8_t ch = s_geo.last_clk_h, cm = s_geo.last_clk_m, cs = s_geo.last_clk_s;
        uint16_t ccnt = s_geo.clk_sync_count;
        geo_core_unlock(&s_geo, fl_c);
        geo_log_fw_applied("clk_ok", cok, ch, cm, cs, ccnt);
        geo_send_status_notify(GEO_CMD_TIME_ACK);
    }
    if (did != 0u)
        need_ui = 1;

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
        s_wifi_fb_ap_owned = 0u;
        s_wifi_fb_ch       = 0u;
        s_wifi_fb_perf     = 0u;
        geo_wifi_clear_state_locked();
        if (s_timer != S5_SCHED_INVALID_HANDLE && s_api->sched_del_timer) {
            (void)s_api->sched_del_timer(s_timer);
            s_timer = S5_SCHED_INVALID_HANDLE;
        }
        fused   = 1;
        need_ui = 1;
    }

    /* 3. Cold-boot /dev/stpbt retry ONLY after explicit CPU3 error or 6s silent grace timeout */
    if (!fused && s_bt_active && !s_gatt.connected && s_api && s_api->bt_get_status && s_api->bt_set_enabled) {
        S5BtStatus bst;
        if (s_api->bt_get_status(&bst) == 0 && !bst.ready) {
            uint32_t wait_ms = (bst.last_err != S5_BT_ERR_NONE) ? GEO_BT_RETRY_MS : GEO_BT_INIT_GRACE_MS;
            if (bst.last_err != S5_BT_ERR_BUSY && bst.last_err != S5_BT_ERR_NO_DAEMON &&
                s_bt_retries < GEO_BT_RETRY_MAX &&
                (int32_t)(now_ms - s_bt_retry_ms) >= (int32_t)wait_ms) {
                s_bt_retry_ms = now_ms;
                s_bt_retries++;
                int drc = s_api->bt_set_enabled(0, 0u);
                if (drc == S5_NET_OK) {
                    int brc = s_api->bt_set_enabled(1, S5_BT_FLAG_FORCE_WMT);
                    geo_log_kv2("bt_retry", "try", (int32_t)s_bt_retries, "rc", brc);
                    if (brc != S5_NET_OK) {
                        /* Avoid bt_refcnt mismatch on later teardown if re-enable failed */
                        s_bt_active = 0u;
                        need_ui = 1;
                    }
                } else {
                    /* Disable failed -> bt_refcnt still held; never stack another enable */
                    geo_log_kv2("bt_retry_dis", "try", (int32_t)s_bt_retries, "rc", drc);
                }
            }
        }
    }

    /* 4. Fast -> Slow BLE advertising step-down after 30 s unconnected */
    if (!fused && s_bt_active && !s_gatt.connected && !s_adv_slow && s_adv_start_ms != 0u) {
        if ((int32_t)(now_ms - s_adv_start_ms) >= (int32_t)GEO_ADV_SLOW_DELAY_MS) {
            geo_start_adv(1);
            need_ui = 1;
        }
    }

    /* 5. Low-Power L2CAP Connection Parameter Update ~2 s after connect */
    if (!fused && s_gatt.connected && s_cp_armed) {
        if ((int32_t)(now_ms - s_conn_ms) >= (int32_t)GEO_CP_REQ_DELAY_MS) {
            s_cp_armed = 0u;
            geo_request_conn_params_now();
        }
    }

    /* 6. Gentle 3-min NEED_FIX keepalive nudge (EXIF fix NEVER auto-expires until new fix / clear / off) */
    if (!fused && s_gatt.connected) {
        uint8_t send_nudge = 0u;
        uint16_t log_gps_cnt = 0u;
        uint32_t fl = geo_core_lock(&s_geo);
        log_gps_cnt = s_geo.gps_rx_count;
        if (s_geo.has_fix && s_geo.has_rx_ts) {
            int32_t age = (int32_t)(now_ms - s_geo.last_rx_ms);
            int32_t nudge_age = s_geo.refresh_sent ? (int32_t)(now_ms - s_geo.last_nudge_ms) : age;
            if (age >= (int32_t)GEO_GPS_REFRESH_MS && nudge_age >= (int32_t)GEO_GPS_REFRESH_MS) {
                s_geo.refresh_sent  = 1u;
                s_geo.last_nudge_ms = now_ms;
                send_nudge          = 1u;
            }
        }
        geo_core_unlock(&s_geo, fl);

        if (send_nudge) {
            geo_send_status_notify(GEO_CMD_NEED_FIX);
            geo_log_kv2("need_fix_sent", "gps_cnt", (int32_t)log_gps_cnt, 0, 0);
        }
    }

    int     wifi_has_cmd  = 0;
    uint8_t wifi_op       = 0u;
    uint8_t wifi_flags    = 0u;
    uint8_t wifi_seq      = 0u;
    int     wifi_refresh  = 0;
    if (!fused) {
        if (s_wifi_cmd_pend) {
            wifi_has_cmd    = 1;
            wifi_op         = s_wifi_cmd_op;
            wifi_flags      = s_wifi_cmd_flags;
            wifi_seq        = s_wifi_cmd_seq;
            s_wifi_cmd_pend = 0u;
        }
        if (s_wifi_snap_dirty) {
            wifi_refresh      = 1;
            s_wifi_snap_dirty = 0u;
        }
    }
    geo_ctrl_unlock();

    if (!fused && (wifi_has_cmd || s_wifi_starting || wifi_refresh ||
                   s_wifi_err_code == GEO_WIFI_ERR_FAILED))
        geo_wifi_process_ui(now_ms, wifi_has_cmd, wifi_op, wifi_flags, wifi_seq, wifi_refresh);

    if (fused)
        geo_sync_hud_vis();
    if (need_ui)
        geo_ui_refresh_if_open();

    /* 7. Event-driven HUD redraw ONLY when arrow color or BLE link state actually changes */
    if (!fused)
        geo_hud_poke_if_changed();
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

        /* 4. Tear down any fallback AP owned by geotag, wipe cached PSK/snapshot, then release s5_net refcount */
        geo_wifi_clear_state_locked();
        if (s_wifi_fb_ap_owned && s_api->net_wifi_ctrl) {
            S5NetWifiCtrlReq req;
            memset(&req, 0, sizeof(req));
            req.mode = S5_NET_WIFI_MODE_STOP;
            (void)s_api->net_wifi_ctrl(&req);
            s_wifi_fb_ap_owned = 0u;
            s_wifi_fb_ch       = 0u;
            s_wifi_fb_perf     = 0u;
        }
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
    geo_sync_hud_vis();
    return rc;
}

static void geo_boot_hydrate_job(void *ctx) {
    (void)ctx;
    if (s_deinited || !s_enable) return;
    geo_log_kv2("boot_hydrate", "en", s_enable, "lp", s_lp_ble);
    int rc = geo_apply_enable(1);
    geo_log_kv2("boot_hydrate_done", "rc", rc, "bt_act", (int32_t)s_bt_active);
    if (rc != 0) {
        s_enable = 0;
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
    geo_ctrl_lock();
    if (s_gatt.connected)
        geo_request_conn_params_now();
    geo_ctrl_unlock();
    geo_ui_refresh_if_open();
}

static int32_t ui_get_hud_en(void *ctx) { (void)ctx; return s_hud_en; }
static void    ui_set_hud_en(void *ctx, int32_t v) {
    (void)ctx;
    s_hud_en = v ? 1 : 0;
    if (!s_boot_ready) return;
    if (s_kv != S5_KV_INVALID_HANDLE) (void)s_api->kv_set_i32(s_kv, "hud_en", s_hud_en);
    if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    geo_sync_hud_vis();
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
    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t  link_con = s_geo.link_connected;
    uint16_t link_itv = s_geo.link_interval;
    uint16_t link_lat = s_geo.link_latency;
    uint8_t  link_cp  = s_geo.link_cp_state;
    geo_core_unlock(&s_geo, fl);

    if (link_con) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.conn"));
        uint32_t intv_ms = ((uint32_t)link_itv * 5u) >> 2;
        if (intv_ms > 0u) {
            geo_fmt_u32(buf, &p, cap, intv_ms);
            geo_fmt_str(buf, &p, cap, "ms L");
            geo_fmt_u32(buf, &p, cap, link_lat);
            if (link_cp == S5_GATT_CP_REJECTED)
                geo_fmt_str(buf, &p, cap, "!");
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
    uint8_t  en       = s_geo.enabled;
    uint8_t  has_fix  = s_geo.has_fix;
    uint8_t  has_ts   = s_geo.has_rx_ts;
    uint8_t  link_con = s_geo.link_connected;
    int32_t  lat      = s_geo.lat_1e7;
    int32_t  lon      = s_geo.lon_1e7;
    uint32_t last_ms  = s_geo.last_rx_ms;
    geo_core_unlock(&s_geo, fl);

    if (!en) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.off"));
        return;
    }
    if (!has_fix) {
        geo_fmt_str(buf, &p, cap,
                    S5_API_TR(s_api, link_con ? "geo.st.wait_fix" : "geo.st.wait_phone"));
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

static void ui_fmt_last_sync(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || cap < 2u) return;
    buf[0] = '\0';

    if (!s_enable) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.off"));
        return;
    }

    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t  has_fix   = s_geo.has_fix;
    uint8_t  has_gps   = s_geo.has_any_gps_ts;
    uint8_t  gps_rtc   = s_geo.last_gps_rtc_ok;
    uint8_t  gh        = s_geo.last_gps_h;
    uint8_t  gm        = s_geo.last_gps_m;
    uint8_t  gs        = s_geo.last_gps_s;
    uint32_t gps_ms    = s_geo.last_sync_ms;
    uint8_t  has_clk   = s_geo.has_clk_ts;
    uint8_t  clk_rtc   = s_geo.last_clk_rtc_ok;
    uint8_t  ch        = s_geo.last_clk_h;
    uint8_t  cm        = s_geo.last_clk_m;
    uint8_t  cs        = s_geo.last_clk_s;
    uint32_t clk_ms    = s_geo.last_clk_ms;
    geo_core_unlock(&s_geo, fl);

    uint32_t now_ms = geo_now_ms();
    if (has_fix && has_gps) {
        if (gps_rtc) {
            geo_fmt_hms(buf, &p, cap, gh, gm, gs);
            geo_fmt_str(buf, &p, cap, " (");
        }
        int32_t delta = (int32_t)(now_ms - gps_ms);
        uint32_t age_s = (delta > 0) ? ((uint32_t)delta / 1000u) : 0u;
        geo_fmt_age(buf, &p, cap, age_s);
        if (gps_rtc)
            geo_fmt_str(buf, &p, cap, ")");
        return;
    }
    if (has_clk) {
        geo_fmt_str(buf, &p, cap, "CLK ");
        if (clk_rtc) {
            geo_fmt_hms(buf, &p, cap, ch, cm, cs);
            geo_fmt_str(buf, &p, cap, " (");
        }
        int32_t delta = (int32_t)(now_ms - clk_ms);
        uint32_t age_s = (delta > 0) ? ((uint32_t)delta / 1000u) : 0u;
        geo_fmt_age(buf, &p, cap, age_s);
        if (clk_rtc)
            geo_fmt_str(buf, &p, cap, ")");
        return;
    }
    geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.never"));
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
    uint16_t drp_cnt = s_geo.drop_count;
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
    if (drp_cnt > 0u) {
        geo_fmt_str(buf, &p, cap, " D:");
        geo_fmt_u32(buf, &p, cap, drp_cnt);
    }
}

static void ui_action_clear(void *ctx) {
    (void)ctx;
    if (!s_enable) return;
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
    s_api       = api;
    s_query_svc = ctx ? ctx->query_service : 0;

    (void)S5_API_REG_TR(s_api, k_geo_tr);
    s_ctrl_lock         = 0u;
    s_boot_ready        = 0u;
    s_deinited          = 0u;
    s_enable            = 0;
    s_clk_en            = 1;
    s_lp_ble            = 1;
    s_hud_en            = 1;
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
    s_hud_rendered_col  = 0u;
    s_hud_rendered_con  = 0xFFu;
    s_bt_ui_dirty       = 0u;
    s_wifi_cmd_pend     = 0u;
    s_wifi_starting     = 0u;
    s_wifi_snap_dirty   = 0u;
    s_wifi_err_code     = 0u;
    s_wifi_last_seq     = 0u;
    s_wifi_fb_ap_owned  = 0u;
    s_wifi_fb_ch        = 0u;
    s_wifi_fb_perf      = 0u;
    s_wifi_fb_creds_ok  = 0u;
    s_wifi_pkt_len      = 0u;
    s_timer             = S5_SCHED_INVALID_HANDLE;
    s_hud               = S5_UI_INVALID_HANDLE;

    geo_core_init(&s_geo);
    geo_derive_device_name();
    s5_gatt_init(&s_gatt, s_dev_name, k_geo_svc_le, k_geo_chars, 4u,
                 geo_hci_tx, 0, geo_gatt_on_read, geo_gatt_on_write, geo_gatt_on_conn, 0);

    s_kv = api->kv_open_self();
    int32_t v = 0;
    if (s_kv != S5_KV_INVALID_HANDLE) {
        if (api->kv_get_i32(s_kv, "en",     &v) == S5_KV_OK) s_enable = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "clk_en", &v) == S5_KV_OK) s_clk_en = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "lp_ble", &v) == S5_KV_OK) s_lp_ble = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "hud_en", &v) == S5_KV_OK) s_hud_en = v ? 1 : 0;
    }
    s_geo.clk_enabled = s_clk_en ? 1u : 0u;

    if (api->ui_register_hud) {
        S5UiHudSpec hs = {
            .plugin_fourcc = FOURCC_GEOTAG,
            .name          = "geo_hud",
            .refresh_ms    = 0u, /* Event-driven: 0 periodic GPU commits; rides native OSD + pokes only on state change */
            .reserved      = 0u,
            .ctx           = 0,
            .on_render     = geo_hud_render,
            .on_key        = 0,
        };
        s_hud = api->ui_register_hud(&hs);
    }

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
        S5UiItemSpec it_hud = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 9u,
            .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "geo.item.hud_en",
            .get_val = ui_get_hud_en, .set_val = ui_set_hud_en,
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
        S5UiItemSpec it_sync = {
            .plugin_fourcc = FOURCC_GEOTAG, .item_id = 8u,
            .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE,
            .label = "geo.item.last_sync", .refresh_ms = 1000u,
            .format_val = ui_fmt_last_sync,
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
        (void)api->ui_register_item(tab, &it_hud);
        (void)api->ui_register_item(tab, &it_ble);
        (void)api->ui_register_item(tab, &it_loc);
        (void)api->ui_register_item(tab, &it_sync);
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
