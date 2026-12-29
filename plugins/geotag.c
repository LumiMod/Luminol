/* Lightweight BLE Geotag & Auto Clock Sync Plugin: geotag.s5p (strict FAT32 8.3)
 *
 * Clean consumer of Core's BLE Router & Dispatch Service (`S5_SVC_BLEBUS` v1):
 *   - Strict zero overhead when disabled (default OFF): no BLE Bus active ref, no timers.
 *   - Registers 3 endpoints on the shared Luminol BLE connection (`7C4E0001`):
 *       * S5_BLE_EP_GPS        (7C4E0002 raw GPS fix write + link lifecycle)
 *       * S5_BLE_EP_TIME       (7C4E0003 raw 10B TimeSync write)
 *       * S5_BLE_EP_CAM_STATUS (7C4E0004 raw 8B status read/notify)
 *   - Remote Wi-Fi AP control (`7C4E0005`) lives in Core `S5_SVC_BLEBUS`,
 *     so `galios.s5p` works 100% standalone even when `geotag.s5p` is absent or OFF.
 *   - Writes directly to DC-S5 V2.90 native EXIF GPS double-buffer (0x066F0D72, JPEG+RAW
 *     + native OSD GPS icon) and native RTC/TZ/DST/EXIF OffsetTime functions.
 */
#include "s5_plugin_abi.h"
#include "s5_ble_bus_abi.h"
#include "geotag_inc/s5_geo_core.h"

#define FOURCC_GEOTAG             0x47544547u /* "GETG" */
#define GEO_TIMER_PERIOD_MS       500u
#define GEO_CP_REJECTED           3u /* matches S5_GATT_CP_REJECTED */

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
    TRANSLATION("geo.st.bt_busy",       S5_LANG_EN, "BT Busy "),
    TRANSLATION("geo.st.bt_busy",       S5_LANG_ZH, "蓝牙忙 "),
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
    TRANSLATION("geo.toast.bt_busy",    S5_LANG_EN, "BT busy (disable stock/other BLE)"),
    TRANSLATION("geo.toast.bt_busy",    S5_LANG_ZH, "蓝牙忙(请关原厂/其他独占插件)"),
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
 * Plugin State (lean .bss: ~512 B total)
 * ============================================================================ */

static S5CoreApi          s_api_store;
static const S5CoreApi   *s_api        = 0;
static const S5BleBusSvc *s_ble_bus    = 0;
static S5KvHandle         s_kv         = S5_KV_INVALID_HANDLE;
static S5SchedHandle      s_timer      = S5_SCHED_INVALID_HANDLE;
static S5UiHandle         s_hud        = S5_UI_INVALID_HANDLE;
static GeoCoreState       s_geo;

static int32_t          s_enable            = 0; /* Default OFF -> strict zero overhead */
static int32_t          s_clk_en            = 1;
static int32_t          s_lp_ble            = 1;
static int32_t          s_hud_en            = 1;
static uint8_t          s_boot_ready        = 0u;
static uint8_t          s_ep_registered     = 0u;
static uint8_t          s_ep_active         = 0u;
static uint8_t          s_last_notified_fix = 0u;
static uint8_t          s_hud_vis_state     = 0xFFu;
static uint8_t          s_hud_poked_con     = 0xFFu;
static uint32_t         s_hud_poked_col     = 0u;
static uint8_t          s_link_poll_div     = 0u;
static volatile uint8_t s_deinited          = 0u;
static volatile uint32_t s_hud_rendered_col = 0u;
static volatile uint8_t  s_hud_rendered_con = 0xFFu;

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

static void geo_publish_link_snap(void) {
    S5BleLinkInfo info;
    memset(&info, 0, sizeof(info));
    if (s_ble_bus && s_ble_bus->get_link_info)
        (void)s_ble_bus->get_link_info(&info);
    uint32_t fl = geo_core_lock(&s_geo);
    s_geo.link_connected  = info.connected ? 1u : 0u;
    s_geo.link_lease_busy = info.lease_busy;
    s_geo.link_bt_err     = (int8_t)((info.bt_last_err < -127) ? -127 : ((info.bt_last_err > 127) ? 127 : info.bt_last_err));
    s_geo.link_interval   = info.conn_interval;
    geo_core_unlock(&s_geo, fl);
}

static void geo_sync_hud_vis(void) {
    if (s_deinited || !s_api || !s_api->ui_set_hud_visible || s_hud == S5_UI_INVALID_HANDLE)
        return;
    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t geo_en = s_geo.enabled;
    geo_core_unlock(&s_geo, fl);
    uint8_t want = (geo_en && s_hud_en) ? 1u : 0u;
    if (want == s_hud_vis_state)
        return;
    s_hud_vis_state = want;
    if (!want) {
        s_hud_poked_con = 0xFFu;
        s_hud_poked_col = 0u;
    }
    (void)s_api->ui_set_hud_visible(s_hud, (int)want);
}

static int geo_is_clean_live_view(void) {
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) return 0;
    if (*(const volatile uint8_t *)(uintptr_t)GEO_VA_VA_MODE_U8 == 2u) return 0;
    if (s5_mmio_rd16(GEO_VA_OSD_SCREEN_ID) != 0x1001u) return 0;
    if (*(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 0u) != 0u ||
        *(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 1u) != 0u ||
        *(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 2u) != 0u)
        return 0;
    if (s5_mmio_rd16(GEO_VA_OSD_STATE_BASE + 4u) != 0u) return 0;
    if (*(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 0x43u) != 0u ||
        *(const volatile uint8_t *)(uintptr_t)(GEO_VA_OSD_STATE_BASE + 0x44u) != 0u)
        return 0;
    return 1;
}

static uint32_t geo_hud_pick_color(uint8_t *out_con) {
    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t  has_fix    = s_geo.has_fix;
    uint8_t  has_any    = s_geo.has_any_gps_ts;
    uint32_t sync_ms    = s_geo.last_sync_ms;
    uint8_t  link_con   = s_geo.link_connected;
    uint8_t  lease_busy = s_geo.link_lease_busy;
    int8_t   bt_err     = s_geo.link_bt_err;
    geo_core_unlock(&s_geo, fl);

    if (out_con) *out_con = link_con;

    /* Pure-RAM cached snapshot only (never call cross-CPU IPC/locks in OSD render) */
    if (!link_con && (lease_busy || bt_err == S5_BT_ERR_BUSY))
        return GEO_RGBA_RED;

    if (has_fix && has_any) {
        int32_t delta = (int32_t)(geo_now_ms() - sync_ms);
        uint32_t age_s = (delta > 0) ? ((uint32_t)delta / 1000u) : 0u;
        if (age_s <= GEO_HUD_FRESH_SEC) return GEO_RGBA_GREEN;
        if (age_s <= GEO_HUD_STALE_SEC) return GEO_RGBA_AMBER;
        return GEO_RGBA_RED;
    }
    return link_con ? GEO_RGBA_CYAN : GEO_RGBA_WAIT;
}

static const uint8_t k_geo_arrow[24][2] = {
    { 22u,  2u }, { 21u,  3u }, { 18u,  5u }, { 16u,  7u },
    { 14u,  8u }, { 12u, 10u }, {  9u, 12u }, {  7u, 14u },
    {  5u, 16u }, {  2u, 18u }, {  0u, 20u }, {  5u, 14u },
    { 11u,  8u }, { 11u,  7u }, { 11u,  7u }, { 12u,  5u },
    { 12u,  5u }, { 12u,  5u }, { 12u,  4u }, { 12u,  4u },
    { 12u,  3u }, { 13u,  2u }, { 13u,  2u }, { 13u,  1u },
};

static __attribute__((noinline)) void geo_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinited || !s_enable || !s_hud_en) return;
    if (!s_api || !s_api->gfx_fill_rrect || vp_w < 120 || vp_h < 120) return;
    if (!geo_is_clean_live_view()) return;

    uint8_t con_u8 = 0u;
    uint32_t col = geo_hud_pick_color(&con_u8);
    int connected = con_u8 ? 1 : 0;
    s_hud_rendered_col = col;
    s_hud_rendered_con = con_u8;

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
    if (s_deinited || !s_enable || !s_hud_en || s_hud == S5_UI_INVALID_HANDLE) return;
    if (!geo_is_clean_live_view()) return;
    uint8_t con = 0u;
    uint32_t col = geo_hud_pick_color(&con);
    if ((col != s_hud_rendered_col || con != s_hud_rendered_con) &&
        (col != s_hud_poked_col || con != s_hud_poked_con)) {
        s_hud_poked_col = col;
        s_hud_poked_con = con;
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

/* ============================================================================
 * Core S5_SVC_BLEBUS Endpoint Callbacks
 * ============================================================================ */

static void geo_send_status_notify(uint8_t cmd) {
    if (!s_ble_bus || !s_ble_bus->send) return;
    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t lp_act = (s_geo.link_interval >= 160u) ? 1u : 0u;
    geo_core_unlock(&s_geo, fl);
    uint8_t payload[8];
    geo_pack_status8(&s_geo, geo_now_ms(), lp_act, cmd, payload);
    int rc = s_ble_bus->send(S5_BLE_EP_CAM_STATUS, 0u, S5_BLE_SEND_RAW, payload, 8u);
    geo_log_kv2("tx_status", "cmd", (int32_t)cmd, "rc", rc);
}

static void geo_ep_gps_rx(void *ctx, uint8_t ep_id, uint8_t seq, uint8_t flags,
                          const uint8_t *data, uint16_t len) {
    (void)ctx; (void)ep_id; (void)seq; (void)flags;
    if (s_deinited || !s_enable) return;
    int rc = geo_stage_gps16(&s_geo, data, (uint32_t)len, geo_now_ms());
    if (rc == 1) S5_API_LOG(s_api, "[geo] rx gps clear ('V')\n");
    else if (rc < 0) geo_log_kv2("rx_gps_drop", "rc", rc, "len", (int32_t)len);
}

static void geo_ep_time_rx(void *ctx, uint8_t ep_id, uint8_t seq, uint8_t flags,
                           const uint8_t *data, uint16_t len) {
    (void)ctx; (void)ep_id; (void)seq; (void)flags;
    if (s_deinited || !s_enable) return;
    int rc = geo_stage_time10(&s_geo, data, (uint32_t)len);
    if (rc < 0) geo_log_kv2("rx_time_drop", "rc", rc, "len", (int32_t)len);
}

static void geo_ep_on_link(void *ctx, uint32_t ev, uint32_t arg) {
    (void)ctx;
    if (s_deinited || !s_enable) return;
    geo_publish_link_snap();
    if (ev == S5_BLE_EV_CONNECTED) {
        geo_log_kv2("BLE_conn", "hdl", (int32_t)arg, 0, 0);
        if (s_enable) geo_send_status_notify(GEO_CMD_INFO);
    } else if (ev == S5_BLE_EV_DISCONNECTED) {
        geo_log_kv2("BLE_disc", "rsn", (int32_t)arg, 0, 0);
    } else if (ev == S5_BLE_EV_CONN_UPDATED) {
        geo_log_kv2("BLE_upd", "intv", (int32_t)arg, 0, 0);
        if (s_enable) geo_send_status_notify(GEO_CMD_INFO);
    } else if (ev == S5_BLE_EV_BUS_STOPPED) {
        s_ep_active = 0u;
        s_enable    = 0;
        s_last_notified_fix = 0u;
        uint32_t fl = geo_core_lock(&s_geo);
        s_geo.enabled = 0u;
        geo_core_unlock(&s_geo, fl);
        geo_clear_now_on_unload(&s_geo);
        if (s_timer != S5_SCHED_INVALID_HANDLE && s_api && s_api->sched_del_timer) {
            (void)s_api->sched_del_timer(s_timer);
            s_timer = S5_SCHED_INVALID_HANDLE;
        }
        geo_sync_hud_vis();
    }
    geo_ui_refresh_if_open();
}

static const S5BleEpOps k_geo_gps_ops = {
    .on_rx   = geo_ep_gps_rx,
    .on_link = geo_ep_on_link,
};

static const S5BleEpOps k_geo_time_ops = {
    .on_rx   = geo_ep_time_rx,
    .on_link = 0,
};

static const S5BleEpOps k_geo_status_ops = {
    .on_rx   = 0,
    .on_link = 0,
};

/* ============================================================================
 * Single-Consumer uiTSK Timer (500 ms; active ONLY while Geotag is ON)
 * ============================================================================ */

static void geo_timer_cb(void *ctx, uint32_t tick_ms) {
    (void)ctx;
    if (!s_enable || s_deinited) return;

    uint32_t now_ms = (tick_ms != 0u) ? tick_ms : geo_now_ms();
    int need_ui = 0;

    if ((++s_link_poll_div & 1u) == 0u) {
        uint32_t fl_p = geo_core_lock(&s_geo);
        uint8_t prev_con  = s_geo.link_connected;
        uint8_t prev_busy = s_geo.link_lease_busy;
        int8_t  prev_err  = s_geo.link_bt_err;
        geo_core_unlock(&s_geo, fl_p);
        if (!prev_con) {
            geo_publish_link_snap();
            fl_p = geo_core_lock(&s_geo);
            if (s_geo.link_connected != prev_con || s_geo.link_lease_busy != prev_busy ||
                s_geo.link_bt_err != prev_err) {
                need_ui = 1;
            }
            geo_core_unlock(&s_geo, fl_p);
        }
    }

    uint32_t did = geo_service_on_ui(&s_geo, now_ms);
    uint8_t notify_cmd = 0u;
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
            if (!(did & 2u)) notify_cmd = GEO_CMD_INFO;
        }
    }
    if (did & 2u) {
        uint32_t fl_c = geo_core_lock(&s_geo);
        uint8_t cok = s_geo.last_clk_rtc_ok;
        uint8_t ch = s_geo.last_clk_h, cm = s_geo.last_clk_m, cs = s_geo.last_clk_s;
        uint16_t ccnt = s_geo.clk_sync_count;
        geo_core_unlock(&s_geo, fl_c);
        geo_log_fw_applied("clk_ok", cok, ch, cm, cs, ccnt);
        notify_cmd = GEO_CMD_TIME_ACK;
    }
    if (did != 0u) need_ui = 1;

    uint16_t log_gps_cnt = 0u;
    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t connected = s_geo.link_connected;
    log_gps_cnt = s_geo.gps_rx_count;
    if (connected && s_geo.has_fix && s_geo.has_rx_ts) {
        int32_t age = (int32_t)(now_ms - s_geo.last_rx_ms);
        int32_t nudge_age = s_geo.refresh_sent ? (int32_t)(now_ms - s_geo.last_nudge_ms) : age;
        if (age >= (int32_t)GEO_GPS_REFRESH_MS && nudge_age >= (int32_t)GEO_GPS_REFRESH_MS) {
            s_geo.refresh_sent  = 1u;
            s_geo.last_nudge_ms = now_ms;
            if (notify_cmd == 0u) notify_cmd = GEO_CMD_NEED_FIX;
        }
    }
    geo_core_unlock(&s_geo, fl);

    if (notify_cmd != 0u) {
        geo_send_status_notify(notify_cmd);
        if (notify_cmd == GEO_CMD_NEED_FIX)
            geo_log_kv2("need_fix_sent", "gps_cnt", (int32_t)log_gps_cnt, 0, 0);
    }
    if (need_ui) geo_ui_refresh_if_open();
    geo_hud_poke_if_changed();
}

/* ============================================================================
 * Enable / Disable Lifecycle (delegates BLE hardware to Core S5_SVC_BLEBUS)
 * ============================================================================ */

static int geo_register_eps(void) {
    if (s_ep_registered) return 0;
    if (!s_ble_bus || !s_ble_bus->register_ep || !s_ble_bus->unregister_ep) return S5_NET_ERR_DISABLED;
    int rc = s_ble_bus->register_ep(S5_BLE_EP_GPS, &k_geo_gps_ops, 0);
    if (rc != 0) return rc;
    rc = s_ble_bus->register_ep(S5_BLE_EP_TIME, &k_geo_time_ops, 0);
    if (rc != 0) {
        (void)s_ble_bus->unregister_ep(S5_BLE_EP_GPS);
        return rc;
    }
    rc = s_ble_bus->register_ep(S5_BLE_EP_CAM_STATUS, &k_geo_status_ops, 0);
    if (rc != 0) {
        (void)s_ble_bus->unregister_ep(S5_BLE_EP_TIME);
        (void)s_ble_bus->unregister_ep(S5_BLE_EP_GPS);
        return rc;
    }
    s_ep_registered = 1u;
    return 0;
}

static void geo_unregister_eps(void) {
    if (!s_ep_registered) return;
    s_ep_registered = 0u;
    if (!s_ble_bus || !s_ble_bus->unregister_ep) return;
    (void)s_ble_bus->unregister_ep(S5_BLE_EP_GPS);
    (void)s_ble_bus->unregister_ep(S5_BLE_EP_TIME);
    (void)s_ble_bus->unregister_ep(S5_BLE_EP_CAM_STATUS);
}

static int geo_apply_enable(int enable) {
    if (!s_api) return -1;

    if (!enable) {
        if (s_timer != S5_SCHED_INVALID_HANDLE && s_api->sched_del_timer) {
            (void)s_api->sched_del_timer(s_timer);
            s_timer = S5_SCHED_INVALID_HANDLE;
        }
        uint8_t was_act = s_ep_active;
        s_ep_active         = 0u;
        s_last_notified_fix = 0u;
        uint32_t fl = geo_core_lock(&s_geo);
        s_geo.enabled = 0u;
        s_geo.has_fix = 0u;
        geo_core_unlock(&s_geo, fl);
        geo_clear_now_on_unload(&s_geo);

        if (was_act) {
            geo_send_status_notify(GEO_CMD_INFO);
            if (s_ble_bus && s_ble_bus->set_active)
                (void)s_ble_bus->set_active(S5_BLE_EP_GPS, 0);
        }
        geo_unregister_eps();
        geo_publish_link_snap();
        geo_sync_hud_vis();
        return 0;
    }

    if (s_deinited) return S5_NET_ERR_DISABLED;
    if (!s_ble_bus || !s_ble_bus->set_active) return S5_NET_ERR_DISABLED;

    int reg_rc = geo_register_eps();
    if (reg_rc != 0) return reg_rc;

    if (!s_ep_active) {
        int rc = s_ble_bus->set_active(S5_BLE_EP_GPS, 1);
        if (rc != 0) {
            geo_unregister_eps();
            return rc;
        }
        s_ep_active = 1u;
    }

    if (s_ble_bus->set_low_power)
        (void)s_ble_bus->set_low_power(s_lp_ble);

    if (s_timer == S5_SCHED_INVALID_HANDLE && s_api->sched_add_timer) {
        s_timer = s_api->sched_add_timer(GEO_TIMER_PERIOD_MS, geo_timer_cb, 0);
        if (s_timer == S5_SCHED_INVALID_HANDLE) {
            s_ep_active = 0u;
            (void)s_ble_bus->set_active(S5_BLE_EP_GPS, 0);
            geo_unregister_eps();
            return S5_NET_ERR_BUSY;
        }
    }

    uint32_t fl = geo_core_lock(&s_geo);
    s_geo.enabled     = 1u;
    s_geo.clk_enabled = s_clk_en ? 1u : 0u;
    geo_core_unlock(&s_geo, fl);

    geo_publish_link_snap();
    geo_sync_hud_vis();
    return 0;
}

static void geo_boot_hydrate_job(void *ctx) {
    (void)ctx;
    if (s_deinited || !s_enable) return;
    int rc = geo_apply_enable(1);
    if (rc != 0) s_enable = 0;
    geo_ui_refresh_if_open();
}

/* ============================================================================
 * Luminol Control Center UI Callbacks
 * ============================================================================ */

static int32_t ui_get_en(void *ctx) { (void)ctx; return s_enable; }
static void    ui_set_en(void *ctx, int32_t v) {
    (void)ctx;
    s_enable = v ? 1 : 0;
    if (!s_boot_ready) return;
    int rc = geo_apply_enable(s_enable);
    if (s_enable && rc == S5_NET_ERR_NO_DAEMON) {
        s_enable = 0;
        if (s_api->ui_show_dialog) {
            S5UiDialogSpec dlg = {
                .title = "geo.dlg.no_net.title", .message = "geo.dlg.no_net.msg",
                .btn_left = "geo.dlg.ok", .btn_right = 0, .default_btn = 0u,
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
    if (s_ble_bus && s_ble_bus->set_low_power)
        (void)s_ble_bus->set_low_power(s_lp_ble);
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

    S5BleLinkInfo info;
    memset(&info, 0, sizeof(info));
    if (s_ble_bus && s_ble_bus->get_link_info)
        (void)s_ble_bus->get_link_info(&info);

    if (info.connected) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.conn"));
        uint32_t intv_ms = ((uint32_t)info.conn_interval * 5u) >> 2;
        if (intv_ms > 0u) {
            geo_fmt_u32(buf, &p, cap, intv_ms);
            geo_fmt_str(buf, &p, cap, "ms L");
            geo_fmt_u32(buf, &p, cap, info.conn_latency);
            if (info.cp_state == GEO_CP_REJECTED)
                geo_fmt_str(buf, &p, cap, "!");
        } else {
            geo_fmt_str(buf, &p, cap, info.dev_name);
        }
        return;
    }
    if (info.lease_busy) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.bt_busy"));
        geo_fmt_str(buf, &p, cap, info.lease_tag[0] ? info.lease_tag : "excl");
        return;
    }
    if (info.bt_last_err == S5_BT_ERR_BUSY) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.bt_busy"));
        return;
    }
    if (!info.bt_ready) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.bt_starting"));
        return;
    }
    geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, info.adv_slow ? "geo.st.adv_slow" : "geo.st.adv_fast"));
    geo_fmt_str(buf, &p, cap, info.dev_name);
}

static void ui_fmt_location(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || cap < 2u) return;
    buf[0] = '\0';

    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t en = s_geo.enabled, has_fix = s_geo.has_fix, has_ts = s_geo.has_rx_ts;
    uint8_t link_con = s_geo.link_connected;
    int32_t lat = s_geo.lat_1e7, lon = s_geo.lon_1e7;
    uint32_t last_ms = s_geo.last_rx_ms;
    geo_core_unlock(&s_geo, fl);

    if (!en) { geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.off")); return; }
    if (!has_fix) {
        geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, link_con ? "geo.st.wait_fix" : "geo.st.wait_phone"));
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
    if (!s_enable) { geo_fmt_str(buf, &p, cap, S5_API_TR(s_api, "geo.st.off")); return; }

    uint32_t fl = geo_core_lock(&s_geo);
    uint8_t has_fix = s_geo.has_fix, has_gps = s_geo.has_any_gps_ts, gps_rtc = s_geo.last_gps_rtc_ok;
    uint8_t gh = s_geo.last_gps_h, gm = s_geo.last_gps_m, gs = s_geo.last_gps_s;
    uint32_t gps_ms = s_geo.last_sync_ms;
    uint8_t has_clk = s_geo.has_clk_ts, clk_rtc = s_geo.last_clk_rtc_ok;
    uint8_t ch = s_geo.last_clk_h, cm = s_geo.last_clk_m, cs = s_geo.last_clk_s;
    uint32_t clk_ms = s_geo.last_clk_ms;
    geo_core_unlock(&s_geo, fl);

    uint32_t now_ms = geo_now_ms();
    if (has_fix && has_gps) {
        if (gps_rtc) { geo_fmt_hms(buf, &p, cap, gh, gm, gs); geo_fmt_str(buf, &p, cap, " ("); }
        int32_t d = (int32_t)(now_ms - gps_ms);
        geo_fmt_age(buf, &p, cap, (d > 0) ? ((uint32_t)d / 1000u) : 0u);
        if (gps_rtc) geo_fmt_str(buf, &p, cap, ")");
        return;
    }
    if (has_clk) {
        geo_fmt_str(buf, &p, cap, "CLK ");
        if (clk_rtc) { geo_fmt_hms(buf, &p, cap, ch, cm, cs); geo_fmt_str(buf, &p, cap, " ("); }
        int32_t d = (int32_t)(now_ms - clk_ms);
        geo_fmt_age(buf, &p, cap, (d > 0) ? ((uint32_t)d / 1000u) : 0u);
        if (clk_rtc) geo_fmt_str(buf, &p, cap, ")");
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
    uint8_t has_fix = s_geo.has_fix;
    int16_t alt_m = s_geo.alt_m;
    uint16_t gps_cnt = s_geo.gps_rx_count, clk_cnt = s_geo.clk_sync_count, drp_cnt = s_geo.drop_count;
    geo_core_unlock(&s_geo, fl);

    geo_fmt_str(buf, &p, cap, "GPS:");
    geo_fmt_u32(buf, &p, cap, gps_cnt);
    geo_fmt_str(buf, &p, cap, " CLK:");
    geo_fmt_u32(buf, &p, cap, clk_cnt);
    if (has_fix) { geo_fmt_str(buf, &p, cap, " "); geo_fmt_i32(buf, &p, cap, alt_m); geo_fmt_str(buf, &p, cap, "m"); }
    if (drp_cnt > 0u) { geo_fmt_str(buf, &p, cap, " D:"); geo_fmt_u32(buf, &p, cap, drp_cnt); }
}

static void ui_action_clear(void *ctx) {
    (void)ctx;
    if (!s_enable) return;
    geo_stage_clear_fix(&s_geo);
    s_api->ui_toast("geo.toast.cleared", 1200u);
    geo_ui_refresh_if_open();
}

/* ============================================================================
 * ABI v3 3-Stage Fast-Boot Lifecycle
 * ============================================================================ */

static int geotag_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0) return -1;
    const S5CoreApi *api = &s_api_store;
    s_api     = api;
    s_ble_bus = (ctx && ctx->query_service)
                ? (const S5BleBusSvc *)ctx->query_service(S5_SVC_BLEBUS, 1u)
                : 0;

    (void)S5_API_REG_TR(s_api, k_geo_tr);
    s_boot_ready        = 0u;
    s_deinited          = 0u;
    s_enable            = 0;
    s_clk_en            = 1;
    s_lp_ble            = 1;
    s_hud_en            = 1;
    s_ep_registered     = 0u;
    s_ep_active         = 0u;
    s_last_notified_fix = 0u;
    s_hud_vis_state     = 0xFFu;
    s_hud_poked_con     = 0xFFu;
    s_hud_poked_col     = 0u;
    s_link_poll_div     = 0u;
    s_hud_rendered_col  = 0u;
    s_hud_rendered_con  = 0xFFu;
    s_timer             = S5_SCHED_INVALID_HANDLE;
    s_hud               = S5_UI_INVALID_HANDLE;

    geo_core_init(&s_geo);
    /* Lazy BLE endpoint registration happens in geo_apply_enable(1) -> 0 B heap/slot overhead when OFF. */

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
            .plugin_fourcc = FOURCC_GEOTAG, .name = "geo_hud",
            .refresh_ms = 0u, .on_render = geo_hud_render,
        };
        s_hud = api->ui_register_hud(&hs);
    }

    S5UiHandle tab = api->ui_add_l1_tab("geo.tab", FOURCC_GEOTAG);
    if (tab != S5_UI_INVALID_HANDLE) {
        static const S5UiItemSpec k_geo_items[] = {
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 1u, .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "geo.item.en", .get_val = ui_get_en, .set_val = ui_set_en },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 2u, .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "geo.item.clk_en", .get_val = ui_get_clk_en, .set_val = ui_set_clk_en },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 3u, .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "geo.item.lp_ble", .get_val = ui_get_lp_ble, .set_val = ui_set_lp_ble },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 9u, .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "geo.item.hud_en", .get_val = ui_get_hud_en, .set_val = ui_set_hud_en },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 4u, .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE, .label = "geo.item.ble_st", .refresh_ms = 1000u, .format_val = ui_fmt_ble_status },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 5u, .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE, .label = "geo.item.loc", .refresh_ms = 1000u, .format_val = ui_fmt_location },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 8u, .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE, .label = "geo.item.last_sync", .refresh_ms = 1000u, .format_val = ui_fmt_last_sync },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 6u, .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE, .label = "geo.item.stats", .refresh_ms = 1000u, .format_val = ui_fmt_stats },
            { .plugin_fourcc = FOURCC_GEOTAG, .item_id = 7u, .kind = S5_UI_ACTION, .flags = S5_UI_FLAG_NONE, .label = "geo.item.clear", .on_action = ui_action_clear },
        };
        for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_geo_items) / sizeof(k_geo_items[0])); ++i)
            (void)api->ui_register_item(tab, &k_geo_items[i]);
    }

    api->trace_push('G');
    S5_API_LOG(api, "[geo] init ok (blebus)\n");
    return 0;
}

static void geotag_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    s_boot_ready = 1u;
    if (s_enable && s_api && s_api->sched_post_deferred)
        (void)s_api->sched_post_deferred(500u, S5_SCHED_PRIO_LOW, geo_boot_hydrate_job, 0);
}

static void geotag_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinited = 1u;
    s5_dmb_sy();
    if (reason == S5_DEINIT_POWER_OFF) {
        if (s_geo.has_fix || s_geo.fw_dirty)
            geo_fw_gps_clear_poweroff();
        return;
    }
    /* Safe across both uiTSK and DevLink PTP hot-unload task: use pure-RAM GPS clear
     * instead of invoking Panasonic OSD notifier 0x0683291C off uiTSK. */
    if (s_geo.has_fix || s_geo.fw_dirty)
        geo_fw_gps_clear_poweroff();
    if (s_timer != S5_SCHED_INVALID_HANDLE && s_api && s_api->sched_del_timer) {
        (void)s_api->sched_del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }
    if (s_ep_active && s_ble_bus && s_ble_bus->set_active) {
        uint32_t fl = geo_core_lock(&s_geo);
        s_geo.enabled  = 0u;
        s_geo.has_fix  = 0u;
        s_geo.fw_dirty = 0u;
        geo_core_unlock(&s_geo, fl);
        geo_send_status_notify(GEO_CMD_INFO);
        (void)s_ble_bus->set_active(S5_BLE_EP_GPS, 0);
        s_ep_active = 0u;
    }
    geo_unregister_eps();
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
