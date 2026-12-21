/* LUMIX Lab Compatibility Plugin: lumixlab.s5p (strict FAT32 8.3)
 *
 * Route B: 100% Unmodified Official Panasonic LUMIX Lab v3.1.0 Compatibility
 * on Panasonic LUMIX DC-S5 (MC801 V2.90) with ZERO NAND/EEPROM writes:
 *
 *   1. Self-Contained Minimal BLE Pairing (s5_ble_gatt.h + s5_bt HCI H4):
 *      - Exact 31B ADV_IND (UUID 054ac620-..., CID 0x003A, mode 0x03 pairing)
 *        + 9B ScanRsp ("DC-S9\x0A\x01")
 *      - Full unencrypted ATT/GATT server (1fe71b85-..., MTU>=57, 27B ACL
 *        fragmentation/reassembly) handling the 4-step USB-C pairing handshake
 *        (INITIAL_INFORM, APP_UUID, APP_INFO, FRIENDLY_NAME)
 *      - Persists paired phone UUID in Luminol A/B KV so subsequent USB-C
 *        connections skip BLE immediately via 0xC221 (j10=1)
 *
 *   2. EEPROM-Safe USB PID (0x2387) & Model ("DC-S9") Emulation:
 *      - Hooks 09_postboot5 USB PID callsites 0x07F75902 & 0x07F75AEE
 *      - Redirects 5 09_postboot5 model literal-pool slots to read-only shadow
 *        {"Panasonic", "DC-S9"} (0 writes to live eep_fix @ 0x0631C000)
 *
 *   3. Chained USB-C PTP Protocol Bridge (@ 0x07F6943E, coexists with DevLink):
 *      - Compact <128B GetDeviceInfo (0x1001) fitting LUMIX Lab's 512B single read
 *      - Full Handshake (0x9414/9415/940A/940B + 24B Interrupt-IN Event 0xC221)
 *      - LUT Library & Streaming Upload/Download (0x9921..0x9924, 0x9414/9415)
 *        mapped straight to A:\LUT\ (natively parsed by lut17.s5p!)
 *      - Gallery & Streaming File Transfer + Real EXIF Thumbnails (0x9911..0x9918, 0x9931)
 *      - Remote PhotoStyle & LiveView Setup (0x9419, 0x9402/9403; stock 0x9412/0x9706)
 *
 *   4. Strict Zero-Overhead OFF + Hot-Unload / dram_sleep Atomic Restore.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "s5_devlink.h"
#include "common/s5_common.h"

/* Freestanding GCC struct-copy helpers (zero external libc deps) */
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

#include "lumixlab_inc/s5_lab_ble.h"
#include "lumixlab_inc/s5_lab_lut.h"
#include "lumixlab_inc/s5_lab_gallery.h"
#include "lumixlab_inc/s5_lab_style.h"
#include "lumixlab_inc/s5_lab_http.h"
#include "lumixlab_inc/s5_lab_sleep.h"

#define FOURCC_LLAB                 0x42414C4Cu /* "LLAB" */
#define VA_RTOS_SYSTIM_MS           0x08AB6394u /* 1,000 Hz 1 ms monotonic SYSTIM counter */
#define VA_FW_PHYS_KEY_GATE         0x066BFD22u /* int  s5_fw_phys_key_gate(void): 0=normal, 1=power-off/busy */
#define VA_FW_ECO_TIMER_RESET       0x06844DD4u /* void s5_fw_eco_timer_reset(void): stateless Economy timer reset */
#define VA_FW_ECO_5MIN_RESET        0x066BE4AEu /* void s5_fw_eco_5min_reset(void): companion 5-min timer reset */
#define LAB_KEEP_AWAKE_GRACE_MS     20000u      /* 20s grace window (covers 14.5s iOS offline pause & burst gaps) */

/* Verified DC-S5 V2.90 09_postboot5.bin (base 0x07F07000) hook & literal addresses */
#define VA_PB5_PID_CALL_A           0x07F75902u /* bl 0x07F75DE4 (stock: 00 f0 6f fa) */
#define VA_PB5_PID_CALL_B           0x07F75AEEu /* bl 0x07F75DE4 (stock: 00 f0 79 f9) */
#define VA_PB5_USB_EVT_CALL         0x07F69454u /* bl 0x07F83B88 (stock: 1a f0 98 fb) */
#define VA_PB5_USB_OUT_DONE_CALL    0x07F76000u /* bl 0x07F75ECE (stock: ff f7 65 ff) */
#define PB5_PID_CALL_A_STOCK        0xFA6FF000u
#define PB5_PID_CALL_B_STOCK        0xF979F000u
#define PB5_USB_EVT_CALL_STOCK      0xFB98F01Au
#define PB5_USB_OUT_DONE_STOCK      0xFF65F7FFu
#define VA_PB5_USB_OUT_STATE        0x0C222224u /* 40B Bulk-OUT driver state struct */
#define VA_PB5_USB_EP_GET_ACTUAL    0x07F6B9BAu /* uint32_t fn(uint32_t ep) */
#define VA_PB5_USB_EP_GET_MPS       0x07F6BA3Au /* uint32_t fn(uint32_t ep) */
#define VA_PB5_USB_EP_ARM_OUT       0x07F6B976u /* uint32_t fn(va, len, ep, flags) */
#define VA_PB5_USB_NOTIFY           0x07F73310u /* uint32_t fn(uint32_t code, void *arg) */
#define VA_PB5_USB_SET_STATE        0x07F758DAu /* void fn(uint32_t state) */
#define VA_PB5_SEND_INTR_IN         0x07F83486u /* void send_intr(uint32_t slot, uint32_t len, void *buf) */
#define LAB_USB_MSG_EP3_DONE        0x0009C065u /* EP3 Interrupt-IN TX completion -> 0x07F83ACA */
#define VA_PB5_EP3_WR_OFF           0x0C1270C8u /* uint16_t ring write offset (+16 mod 480) */
#define VA_PB5_EP3_ACTIVE_LEN       0x0C12716Cu /* uint16_t active EP3 TX length */
#define VA_PB5_EP3_PEND_CNT         0x0C127170u /* uint16_t pending EP3 count (decremented in 0x07F83ACA) */
#define VA_PB5_EP3_BUSY             0x0C127174u /* uint32_t EP3 busy flag (set in 0x07F8393C, cleared in 0x07F83B2A) */

#define VA_EEP_FIX_MFG              0x0631C000u
#define VA_EEP_FIX_MODEL            0x0631C020u
#define VA_PB5_LIT_PTP_MFG_BASE     0x07F70134u
#define VA_PB5_LIT_USB_MODEL        0x07F74174u
#define VA_PB5_LIT_DEVINFO1_MODEL   0x07F80768u
#define VA_PB5_LIT_DEVINFO2_MODEL   0x07F80C5Cu
#define VA_PB5_LIT_DEVINFO3_MODEL   0x07F810A0u

/* LUMIX Lab USB PID & PTP Opcodes */
#define LAB_USB_PID_DCS9            0x2387u
#define LAB_PTP_EV_BT_SEARCH_RES    0xC221u
#define LAB_PTP_EV_CAM_MODE         0xC222u /* LumixNotifyCameraMode (j10=1 enter, 2 exit) */

#define LAB_TX_USB_SLICE            65536u  /* 64 KiB per USB DMA (exact 1:1 match with Android p6/k.java!) */
#define LAB_TX_STREAM_CHUNK         LAB_TX_USB_SLICE
#define LAB_TX_SD_BURST             65536u  /* Strict 64 KiB direct SD-DMA @ tx+0 (never touches >64 KiB slab!) */
#define VA_FW_FS_READ               0x06432F00u /* uint32_t s5_fw_fs_read(fd, buf, flags, len, z, stat) */
#define LAB_RX_SMALL_CAP            1024u

static const S5TrEntry k_lab_tr[] = {
    TRANSLATION("lab.ap_24g_pfx",         S5_LANG_EN, "2.4G AP: "),
    TRANSLATION("lab.ap_24g_pfx",         S5_LANG_ZH, "2.4G热点: "),
    TRANSLATION("lab.ap_5g_pfx",          S5_LANG_EN, "5G AP: "),
    TRANSLATION("lab.ap_5g_pfx",          S5_LANG_ZH, "5G热点: "),
    TRANSLATION("lab.btn_cancel",         S5_LANG_EN, "Cancel"),
    TRANSLATION("lab.btn_cancel",         S5_LANG_ZH, "取消"),
    TRANSLATION("lab.btn_clear",          S5_LANG_EN, "Clear"),
    TRANSLATION("lab.btn_clear",          S5_LANG_ZH, "清除"),
    TRANSLATION("lab.btn_ok",             S5_LANG_EN, "OK"),
    TRANSLATION("lab.btn_ok",             S5_LANG_ZH, "知道了"),
    TRANSLATION("lab.dlg_clr_msg",        S5_LANG_EN, "Saved pairing info will be deleted.\nRe-pair via Bluetooth next time."),
    TRANSLATION("lab.dlg_clr_msg",        S5_LANG_ZH, "将删除已保存的配对信息，\n下次需通过蓝牙重新配对。"),
    TRANSLATION("lab.dlg_net_msg",        S5_LANG_EN, "Standard base has no CPU3 net bridge.\nFlash NET base for BLE/Wi-Fi:\nS5___V29_DEVKIT_NET.bin"),
    TRANSLATION("lab.dlg_net_msg",        S5_LANG_ZH, "当前为普通基座，无 CPU3 网络桥接\nBLE/Wi-Fi 需刷入 NET 底座固件:\nS5___V29_DEVKIT_NET.bin"),
    TRANSLATION("lab.dlg_net_title",      S5_LANG_EN, "NET Base Firmware Required"),
    TRANSLATION("lab.dlg_net_title",      S5_LANG_ZH, "需要 NET 底座固件"),
    TRANSLATION("lab.item_ap",            S5_LANG_EN, "Standalone AP"),
    TRANSLATION("lab.item_ap",            S5_LANG_ZH, "独立热点"),
    TRANSLATION("lab.item_ap_5g",         S5_LANG_EN, "5GHz High-Speed AP"),
    TRANSLATION("lab.item_ap_5g",         S5_LANG_ZH, "5GHz高速热点"),
    TRANSLATION("lab.item_ble",           S5_LANG_EN, "BLE Auto Pairing"),
    TRANSLATION("lab.item_ble",           S5_LANG_ZH, "BLE自动配对广播"),
    TRANSLATION("lab.item_clear_pair",    S5_LANG_EN, "Clear Paired Phone"),
    TRANSLATION("lab.item_clear_pair",    S5_LANG_ZH, "清除已配对手机"),
    TRANSLATION("lab.item_clk",           S5_LANG_EN, "Auto Clock Sync"),
    TRANSLATION("lab.item_clk",           S5_LANG_ZH, "自动时钟同步"),
    TRANSLATION("lab.item_gps",           S5_LANG_EN, "Geotagging (GPS)"),
    TRANSLATION("lab.item_gps",           S5_LANG_ZH, "地理标记(GPS)"),
    TRANSLATION("lab.item_gps_coord",     S5_LANG_EN, "GPS Location"),
    TRANSLATION("lab.item_gps_coord",     S5_LANG_ZH, "GPS坐标"),
    TRANSLATION("lab.item_status",        S5_LANG_EN, "Status"),
    TRANSLATION("lab.item_status",        S5_LANG_ZH, "运行状态"),
    TRANSLATION("lab.item_wifi_creds",    S5_LANG_EN, "AP SSID / Password"),
    TRANSLATION("lab.item_wifi_creds",    S5_LANG_ZH, "热点名称/密码"),
    TRANSLATION("lab.st_ap_fail",         S5_LANG_EN, "AP Failed"),
    TRANSLATION("lab.st_ap_fail",         S5_LANG_ZH, "热点启动失败"),
    TRANSLATION("lab.st_ap_ready",        S5_LANG_EN, "AP Ready"),
    TRANSLATION("lab.st_ap_ready",        S5_LANG_ZH, "热点就绪"),
    TRANSLATION("lab.st_ap_starting",     S5_LANG_EN, "AP Starting..."),
    TRANSLATION("lab.st_ap_starting",     S5_LANG_ZH, "热点启动中..."),
    TRANSLATION("lab.st_ble_conn",        S5_LANG_EN, "BLE Conn"),
    TRANSLATION("lab.st_ble_conn",        S5_LANG_ZH, "BLE已连"),
    TRANSLATION("lab.st_ble_fail",        S5_LANG_EN, "BLE Fail"),
    TRANSLATION("lab.st_ble_fail",        S5_LANG_ZH, "BLE失败"),
    TRANSLATION("lab.st_ble_pair",        S5_LANG_EN, "BLE Pair"),
    TRANSLATION("lab.st_ble_pair",        S5_LANG_ZH, "BLE配对"),
    TRANSLATION("lab.st_ble_pairing",     S5_LANG_EN, "BLE Pairing"),
    TRANSLATION("lab.st_ble_pairing",     S5_LANG_ZH, "BLE配对中"),
    TRANSLATION("lab.st_ble_ready",       S5_LANG_EN, "BLE Ready"),
    TRANSLATION("lab.st_ble_ready",       S5_LANG_ZH, "BLE就绪"),
    TRANSLATION("lab.st_ble_reconn",      S5_LANG_EN, "BLE Reconn"),
    TRANSLATION("lab.st_ble_reconn",      S5_LANG_ZH, "BLE等待回连"),
    TRANSLATION("lab.st_ble_reconn_s",    S5_LANG_EN, "BLE Reconn"),
    TRANSLATION("lab.st_ble_reconn_s",    S5_LANG_ZH, "BLE回连"),
    TRANSLATION("lab.st_ble_restoring",   S5_LANG_EN, "BLE Restoring..."),
    TRANSLATION("lab.st_ble_restoring",   S5_LANG_ZH, "BLE唤醒恢复中..."),
    TRANSLATION("lab.st_bt_busy",         S5_LANG_EN, "BT Busy"),
    TRANSLATION("lab.st_bt_busy",         S5_LANG_ZH, "蓝牙忙"),
    TRANSLATION("lab.st_bt_starting",     S5_LANG_EN, "BT Starting..."),
    TRANSLATION("lab.st_bt_starting",     S5_LANG_ZH, "蓝牙启动中..."),
    TRANSLATION("lab.st_gps_off",         S5_LANG_EN, "Off"),
    TRANSLATION("lab.st_gps_off",         S5_LANG_ZH, "未开启"),
    TRANSLATION("lab.st_gps_wait_fix",    S5_LANG_EN, "Waiting for phone GPS..."),
    TRANSLATION("lab.st_gps_wait_fix",    S5_LANG_ZH, "等待手机定位..."),
    TRANSLATION("lab.st_gps_wait_link",   S5_LANG_EN, "On (Connect BLE/USB)"),
    TRANSLATION("lab.st_gps_wait_link",   S5_LANG_ZH, "已开(等待BLE/USB)"),
    TRANSLATION("lab.st_idle_pfx",        S5_LANG_EN, "Idle | "),
    TRANSLATION("lab.st_idle_pfx",        S5_LANG_ZH, "待机 | "),
    TRANSLATION("lab.st_off",             S5_LANG_EN, "Off"),
    TRANSLATION("lab.st_off",             S5_LANG_ZH, "未启用"),
    TRANSLATION("lab.st_off_stock_bt",    S5_LANG_EN, "Off Stock BT"),
    TRANSLATION("lab.st_off_stock_bt",    S5_LANG_ZH, "请关原厂蓝牙"),
    TRANSLATION("lab.st_unpaired",        S5_LANG_EN, "Unpaired"),
    TRANSLATION("lab.st_unpaired",        S5_LANG_ZH, "未配对"),
    TRANSLATION("lab.st_usbc_only",       S5_LANG_EN, "USB-C only (NET base req)"),
    TRANSLATION("lab.st_usbc_only",       S5_LANG_ZH, "仅USB-C(需NET底包)"),
    TRANSLATION("lab.st_wait_net",        S5_LANG_EN, "Wait NET..."),
    TRANSLATION("lab.st_wait_net",        S5_LANG_ZH, "等待NET服务..."),
    TRANSLATION("lab.toast_ap_fail_net",  S5_LANG_EN, "AP failed (needs NET base)"),
    TRANSLATION("lab.toast_ap_fail_net",  S5_LANG_ZH, "热点启动失败(需NET底座)"),
    TRANSLATION("lab.toast_ap_off",       S5_LANG_EN, "Standalone AP OFF"),
    TRANSLATION("lab.toast_ap_off",       S5_LANG_ZH, "独立热点已关闭"),
    TRANSLATION("lab.toast_band_24g",     S5_LANG_EN, "Switched to 2.4GHz (ch6)"),
    TRANSLATION("lab.toast_band_24g",     S5_LANG_ZH, "已切至2.4GHz (ch6)"),
    TRANSLATION("lab.toast_band_5g",      S5_LANG_EN, "Requested 5GHz (check status)"),
    TRANSLATION("lab.toast_band_5g",      S5_LANG_ZH, "请求5GHz (状态栏看实际频段)"),
    TRANSLATION("lab.toast_band_fail",    S5_LANG_EN, "Band switch failed, AP OFF"),
    TRANSLATION("lab.toast_band_fail",    S5_LANG_ZH, "频段切换失败，热点已关闭"),
    TRANSLATION("lab.toast_ble_fail_net", S5_LANG_EN, "BLE failed (needs NET base)"),
    TRANSLATION("lab.toast_ble_fail_net", S5_LANG_ZH, "BLE启动失败(需NET底座)"),
    TRANSLATION("lab.toast_ble_off",      S5_LANG_EN, "BLE advertising OFF"),
    TRANSLATION("lab.toast_ble_off",      S5_LANG_ZH, "BLE广播已关闭"),
    TRANSLATION("lab.toast_ble_pair_on",  S5_LANG_EN, "BLE pairing ON (discoverable)"),
    TRANSLATION("lab.toast_ble_pair_on",  S5_LANG_ZH, "BLE配对广播已开(App可搜索)"),
    TRANSLATION("lab.toast_ble_reconn_on", S5_LANG_EN, "BLE reconnect ON (auto-restores on wake)"),
    TRANSLATION("lab.toast_ble_reconn_on", S5_LANG_ZH, "BLE回连已开(休眠唤醒自动恢复)"),
    TRANSLATION("lab.toast_clk_off",      S5_LANG_EN, "Auto Clock Sync OFF"),
    TRANSLATION("lab.toast_clk_off",      S5_LANG_ZH, "自动时钟同步已关闭"),
    TRANSLATION("lab.toast_clk_on",       S5_LANG_EN, "Auto Clock Sync ON"),
    TRANSLATION("lab.toast_clk_on",       S5_LANG_ZH, "自动时钟同步已开"),
    TRANSLATION("lab.toast_clr_ble_fail", S5_LANG_EN, "Cleared; BLE start failed"),
    TRANSLATION("lab.toast_clr_ble_fail", S5_LANG_ZH, "已清除配对，BLE启动失败"),
    TRANSLATION("lab.toast_clr_ble_on",   S5_LANG_EN, "Pairing cleared, BLE pairing ON"),
    TRANSLATION("lab.toast_clr_ble_on",   S5_LANG_ZH, "已清除配对，BLE配对广播中"),
    TRANSLATION("lab.toast_clr_busy",     S5_LANG_EN, "Cleared; disable stock Wi-Fi/BT"),
    TRANSLATION("lab.toast_clr_busy",     S5_LANG_ZH, "已清除配对，请关原厂Wi-Fi/蓝牙"),
    TRANSLATION("lab.toast_gps_off",      S5_LANG_EN, "Geotagging OFF"),
    TRANSLATION("lab.toast_gps_off",      S5_LANG_ZH, "地理标记已关闭"),
    TRANSLATION("lab.toast_gps_on_link",  S5_LANG_EN, "Geotagging ON (connect BLE/USB-C)"),
    TRANSLATION("lab.toast_gps_on_link",  S5_LANG_ZH, "地理标记已开(请连BLE或USB-C)"),
    TRANSLATION("lab.toast_gps_on_wait",  S5_LANG_EN, "Geotagging ON (waiting for GPS)"),
    TRANSLATION("lab.toast_gps_on_wait",  S5_LANG_ZH, "地理标记已开(等待手机定位)"),
    TRANSLATION("lab.toast_lab_off",      S5_LANG_EN, "Restored stock USB/DevLink"),
    TRANSLATION("lab.toast_lab_off",      S5_LANG_ZH, "已恢复原厂USB/DevLink"),
    TRANSLATION("lab.toast_lab_on",       S5_LANG_EN, "LUMIX Lab ON (replug USB)"),
    TRANSLATION("lab.toast_lab_on",       S5_LANG_ZH, "LUMIX Lab已开(重插USB生效)"),
    TRANSLATION("lab.toast_need_net",     S5_LANG_EN, "NET base firmware required"),
    TRANSLATION("lab.toast_need_net",     S5_LANG_ZH, "需要刷入 NET 底座固件"),
    TRANSLATION("lab.toast_off_stock_wfbt", S5_LANG_EN, "Disable stock Wi-Fi/BT first"),
    TRANSLATION("lab.toast_off_stock_wfbt", S5_LANG_ZH, "请先关闭原厂Wi-Fi/蓝牙"),
    TRANSLATION("lab.toast_usbc_ble_fail", S5_LANG_EN, "USB-C ON, BLE failed (disable stock BT)"),
    TRANSLATION("lab.toast_usbc_ble_fail", S5_LANG_ZH, "USB-C已开，BLE失败(请关原厂蓝牙)"),
    TRANSLATION("lab.toast_usbc_need_net", S5_LANG_EN, "USB-C ON (BLE/AP needs NET base)"),
    TRANSLATION("lab.toast_usbc_need_net", S5_LANG_ZH, "USB-C已开(BLE/热点需NET底座)"),
};

typedef uint32_t (*usb_pid_fn)(void);
typedef void     (*ptp_msg_fn)(S5PtpMsg *msg);
typedef void     (*usb_evt_fn)(uint32_t a0, uint32_t a1, uint32_t msg_id, void *param, uint32_t a4);
typedef uint32_t (*usb_out_done_fn)(void);
typedef uint32_t (*usb_ep_u32_fn)(uint32_t ep);
typedef uint32_t (*usb_ep_arm_out_fn)(uint32_t va, uint32_t len, uint32_t ep, uint32_t flags);
typedef uint32_t (*usb_notify_fn)(uint32_t code, void *arg);
typedef void     (*usb_set_state_fn)(uint32_t state);
typedef uint32_t (*usb_get_work_buf_fn)(void);
typedef void    *(*usb_map_uncached_fn)(uint32_t addr, uint32_t flag);
typedef void     (*usb_dcache_clean_fn)(void);
typedef void     (*ptp_send_resp_fn)(void *usb_buf);
typedef uint32_t (*ptp_send_intr_fn)(uint32_t slot, uint32_t len, void *buf);
typedef void     (*rtos_post_msg_fn)(uint32_t q1, void *ctx, uint32_t q2, uint32_t q3,
                                     uint32_t msg_id, uint32_t type4, void *param);
typedef void     (*heartbeat_fn)(void);

typedef enum {
    LAB_PH_IDLE       = 0u,
    LAB_PH_DATA_IN    = 1u,
    LAB_PH_STREAM_IN  = 2u, /* Multi-chunk file read (0x9917 Gallery / 0x9921 LUT) */
    LAB_PH_DATA_OUT   = 3u, /* Small Data-OUT into s_rx_small[] */
    LAB_PH_STREAM_OUT = 4u, /* Multi-chunk LUT upload (0x9924) straight to SD */
    LAB_PH_RESP_WAIT  = 5u,
} LabPhase;

/* Read-only 64-byte shadow eep_fix block: {"Panasonic", "DC-S9"} (0 writes to 0x0631C000!) */
static const uint8_t s_fake_s9_blk[64] __attribute__((aligned(4))) = {
    'P','a','n','a','s','o','n','i','c', 0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
    'D','C','-','S','9', 0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
};

typedef struct {
    uint32_t lit_addr;
    uint32_t stock_val;
    uint32_t blk_off;
} LabModelLit;

static const LabModelLit k_lab_lit_slots[5] = {
    { VA_PB5_LIT_PTP_MFG_BASE,   VA_EEP_FIX_MFG,   0x00u },
    { VA_PB5_LIT_USB_MODEL,      VA_EEP_FIX_MODEL, 0x20u },
    { VA_PB5_LIT_DEVINFO1_MODEL, VA_EEP_FIX_MODEL, 0x20u },
    { VA_PB5_LIT_DEVINFO2_MODEL, VA_EEP_FIX_MODEL, 0x20u },
    { VA_PB5_LIT_DEVINFO3_MODEL, VA_EEP_FIX_MODEL, 0x20u },
};

/* ============================================================================
 * Compact Relocatable Plugin State (HTTPS server lazily heap-allocated)
 * ============================================================================ */
static const S5CoreApi *s_api            = 0;
static S5CoreApi        s_api_store;
static S5KvHandle       s_kv             = S5_KV_INVALID_HANDLE;

static S5HookId         s_hk_pid_a       = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_pid_b       = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_ptp         = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_usb_evt     = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_usb_out     = S5_HOOK_INVALID_ID;
static S5SchedHandle    s_hb_timer       = S5_SCHED_INVALID_HANDLE;
static usb_pid_fn       s_next_pid_a     = 0;
static usb_pid_fn       s_next_pid_b     = 0;
static ptp_msg_fn       s_next_ptp       = 0;
static usb_evt_fn       s_next_usb_evt   = 0;
static usb_out_done_fn  s_next_usb_out   = 0;

/* User switches (default OFF = strict zero overhead; BLE reflects live s_ble.bt_active) */
static int32_t          s_enable_lab      = 0;
static int32_t          s_enable_ap       = 0;
static int32_t          s_ap_5g           = 1;
static uint8_t          s_ap_active_wpa2  = 0u;
static uint8_t          s_ap_wait_restart = 0u;
static uint32_t         s_ap_req_ms       = 0u;

static uint8_t          s_deinited       = 0u;
static uint8_t          s_ap_net_held    = 0u;
static uint8_t          s_ble_manual     = 0u; /* 1 when user explicitly enabled BLE via OSD */
static LabBleWakeState  s_ble_wake;            /* Deferred post-Auto-Sleep BLE restore state */

static inline int lab_ble_keep_wanted(void) {
    return (s_ble_manual || s_ble_wake.pending) ? 1 : 0;
}
static uint8_t          s_kv_dirty_pair  = 0u;
static uint8_t          s_has_saved_uuid = 0u;
static uint8_t          s_saved_uuid[16];
static char             s_saved_phone[36];
static uint32_t         s_hb_last_ms     = 0u;
static uint32_t         s_ptp_last_ms    = 0u;
static volatile uint32_t s_lab_state_lock = 0u; /* Guards s_gal/s_lut/s_ble across USB PTP & uiTSK */

static inline int lab_state_trylock(uint32_t max_spins) {
#ifdef S5_HOST_TEST
    (void)max_spins;
    return 1;
#else
    for (uint32_t i = 0u; i <= max_spins; ++i) {
        if (__sync_lock_test_and_set(&s_lab_state_lock, 1u) == 0u) {
            s5_dmb_sy();
            return 1;
        }
        __asm__ volatile("yield" ::: "memory");
    }
    return 0;
#endif
}

static inline void lab_state_lock_task(void) {
#ifndef S5_HOST_TEST
    uint32_t spins = 0u;
    while (__sync_lock_test_and_set(&s_lab_state_lock, 1u) != 0u) {
        if (++spins >= 64u) {
            spins = 0u;
            if (s_api && s_api->yield_ms) s_api->yield_ms(1u);
            else __asm__ volatile("yield" ::: "memory");
        } else {
            __asm__ volatile("yield" ::: "memory");
        }
    }
    s5_dmb_sy();
#endif
}

static inline void lab_state_unlock(void) {
#ifndef S5_HOST_TEST
    s5_dmb_sy();
    __sync_lock_release(&s_lab_state_lock);
#endif
}

/* Sub-module states */
static LabBleState      s_ble;
static LabLutState      s_lut;
static LabGalState      s_gal;
static LabStyleState    s_style;
static LabHttpServer   *s_http           = 0;

/* Active USB PTP transaction state */
static uint16_t         s_active_op      = 0u;
static uint8_t          s_phase          = LAB_PH_IDLE;
static uint8_t          s_rx_overflow    = 0u;
static uint32_t         s_rx_chunks      = 0u;
static uint32_t         s_rx_off         = 0u;
static uint32_t         s_rx_expected    = 0u;
static S5PtpHdr         s_cmd_snap;
static uint8_t          s_rx_small[LAB_RX_SMALL_CAP] __attribute__((aligned(4)));
static uint8_t          s_intr_evt_buf[32] __attribute__((aligned(64)));

/* Multi-chunk Bulk-IN file streaming state (0x9917 / 0x9921) */
static uint32_t         s_tx_fd          = 0u;
static uint8_t          s_tx_fd_open     = 0u;
static uint8_t          s_tx_direct_dma  = 0u;
static uint32_t         s_tx_buf_pos     = 0u;
static uint32_t         s_tx_buf_len     = 0u;
static uint32_t         s_tx_file_rem    = 0u;

/* Pending PTP Response & Interrupt-IN Event State */
static uint16_t         s_pend_rc        = S5_PTP_RC_OK;
static uint32_t         s_pend_npar      = 0u;
static uint32_t         s_pend_par[5];
static uint8_t          s_fire_c221_next = 0u;
static uint8_t          s_fire_c222_next = 0u;
static uint32_t         s_c221_j10       = 2u;
static uint32_t         s_c222_j10       = 1u;
static uint8_t          s_c222_armed     = 0u;
static uint32_t         s_c222_fire_ms   = 0u;
static uint8_t          s_ev_deferred    = 0u;
static uint16_t         s_ev_code        = 0u;
static uint32_t         s_ev_j10         = 0u;
static uint32_t         s_ev_j11         = 0u;
static uint32_t         s_ev_j12         = 0u;

/* ============================================================================
 * Low-Level USB PTP Transport Helpers (matches verified s5_devlink.c ABI)
 * ============================================================================ */

static S5PtpHdr *lab_cmd_hdr(void) {
    return (S5PtpHdr *)(uintptr_t)S5_VA_PTP_CMD_HDR;
}

static S5PtpHdr *lab_resp_hdr(void) {
    return (S5PtpHdr *)(uintptr_t)S5_VA_PTP_RESP_HDR;
}

static uint32_t lab_get_tx_cached_va(void) {
    usb_get_work_buf_fn get_wb = (usb_get_work_buf_fn)(uintptr_t)(S5_VA_USB_GET_WORK_BUF | 1u);
    uint32_t base = get_wb();
    if (base == 0u) return 0u;
    return base + 0x7F800u;
}

static void *lab_get_tx_buf(void) {
    usb_map_uncached_fn map_uc = (usb_map_uncached_fn)(uintptr_t)(S5_VA_USB_MAP_UNCACHED | 1u);
    uint32_t cva = lab_get_tx_cached_va();
    if (cva == 0u) return 0;
    return map_uc(cva, 0u);
}

static void lab_post_data_in(void *usb_buf, uint32_t len, uint8_t is_last) {
    volatile S5PtpXferReq *req = (volatile S5PtpXferReq *)(uintptr_t)S5_VA_PTP_TX_REQ;
    req->is_last = is_last;
    req->pad[0]  = 0u;
    req->pad[1]  = 0u;
    req->pad[2]  = 0u;
    req->buf_va  = (uint32_t)(uintptr_t)usb_buf;
    req->len     = len;
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)usb_buf, len);
    ((usb_dcache_clean_fn)(uintptr_t)(S5_VA_USB_DCACHE_CLEAN | 1u))();
    ((rtos_post_msg_fn)(uintptr_t)(S5_VA_RTOS_POST_MSG | 1u))(
        0x97u, (void *)(uintptr_t)S5_VA_PTP_TX_CTX, 0x97u, 0x9Cu,
        S5_PTP_MSG_TX_DATA_IN, 4u, (void *)(uintptr_t)S5_VA_PTP_TX_REQ);
}

static void lab_arm_data_out(void) {
    ((rtos_post_msg_fn)(uintptr_t)(S5_VA_RTOS_POST_MSG | 1u))(
        0x97u, (void *)(uintptr_t)S5_VA_PTP_RX_CTX, 0x97u, 0x9Cu,
        S5_PTP_MSG_ARM_DATA_OUT, 4u, 0);
}

static void lab_reply_now(uint16_t rc, const uint32_t *params, uint32_t nparams) {
    void *tx = lab_get_tx_buf();
    S5PtpHdr *resp = lab_resp_hdr();
    if (nparams > 5u) nparams = 5u;
    resp->length   = 12u + nparams * 4u;
    resp->type     = 3u;
    resp->opcode   = rc;
    resp->trans_id = s_cmd_snap.trans_id;
    for (uint32_t i = 0u; i < nparams; ++i)
        resp->param[i] = params[i];
    s_phase = LAB_PH_RESP_WAIT;
    if (tx) ((ptp_send_resp_fn)(uintptr_t)(S5_VA_PTP_SEND_RESP | 1u))(tx);
}

static void lab_send_data_in_single(uint32_t payload_len, uint16_t rc,
                                    const uint32_t *params, uint32_t nparams) {
    void *tx = lab_get_tx_buf();
    if (!tx) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
    uint8_t *dst = (uint8_t *)tx;
    uint32_t total = 12u + payload_len;
    s5_wr_u32le(dst + 0u, total);
    s5_wr_u16le(dst + 4u, 2u);
    s5_wr_u16le(dst + 6u, s_cmd_snap.opcode);
    s5_wr_u32le(dst + 8u, s_cmd_snap.trans_id);

    s_pend_rc   = rc;
    s_pend_npar = (nparams > 5u) ? 5u : nparams;
    for (uint32_t i = 0u; i < s_pend_npar; ++i) s_pend_par[i] = params[i];
    s_phase = LAB_PH_DATA_IN;
    lab_post_data_in(tx, total, 1u);
}

static void lab_close_tx_stream(void) {
    if (s_tx_fd_open && s_api && s_api->file_close)
        s_api->file_close(s_tx_fd);
    s_tx_fd_open    = 0u;
    s_tx_direct_dma = 0u;
    s_tx_buf_pos    = 0u;
    s_tx_buf_len    = 0u;
    s_tx_file_rem   = 0u;
}

/* Compact hex logger for live USB-C PTP diagnostics (skips DevLink & Open/CloseSession) */
static void lab_log_ptp_op(uint16_t op, uint32_t p1, int handled) {
    if (!S5_API_LOG_ENABLED(s_api) || !s_api->log_str) return;
    if ((op & 0xFF00u) == 0x9D00u || op == 0x1002u || op == 0x1003u) return;
    static const char hx[] = "0123456789ABCDEF";
    char msg[36];
    msg[0]  = '['; msg[1]  = 'l'; msg[2]  = 'a'; msg[3]  = 'b'; msg[4]  = ']';
    msg[5]  = ' '; msg[6]  = handled ? 'H' : 'S'; msg[7]  = ':';
    msg[8]  = hx[(op >> 12) & 0xFu];
    msg[9]  = hx[(op >> 8)  & 0xFu];
    msg[10] = hx[(op >> 4)  & 0xFu];
    msg[11] = hx[op & 0xFu];
    msg[12] = ' '; msg[13] = 'p'; msg[14] = '=';
    for (uint32_t i = 0u; i < 8u; ++i)
        msg[15u + i] = hx[(p1 >> (28u - i * 4u)) & 0xFu];
    msg[23] = '\n'; msg[24] = '\0';
    s_api->log_str(msg);
}

/* Send 24-byte PTP Interrupt-IN Event (0xC221 LumixBluetoothSearchResult or
 * 0xC222 LumixNotifyCameraMode).
 *
 * CRITICAL: Stock EP3 TX-done handler (0x07F83ACA) unconditionally decrements
 * pend_cnt @ 0x0C127170, advances rd_off @ 0x0C127172 by 16 mod 480, and loops
 * sending ring_buf[rd_off] until pend_cnt == 0. We MUST sync wr_off, pend_cnt,
 * and active_len before invoking 0x07F83486, otherwise pend_cnt underflows to
 * 0xFFFF and causes infinite 0-byte ZLPs + Panasonic System Error. */
static void lab_send_intr_event(uint16_t ev_code, uint32_t j10, uint32_t j11, uint32_t j12) {
    volatile uint16_t *p_wr   = (volatile uint16_t *)(uintptr_t)VA_PB5_EP3_WR_OFF;
    volatile uint16_t *p_alen = (volatile uint16_t *)(uintptr_t)VA_PB5_EP3_ACTIVE_LEN;
    volatile uint16_t *p_pend = (volatile uint16_t *)(uintptr_t)VA_PB5_EP3_PEND_CNT;
    volatile uint32_t *p_busy = (volatile uint32_t *)(uintptr_t)VA_PB5_EP3_BUSY;

    if (*p_pend != 0u || *p_alen != 0u || *p_busy != 0u) {
        s_ev_code = ev_code;
        s_ev_j10  = j10;
        s_ev_j11  = j11;
        s_ev_j12  = j12;
        if (!s_ev_deferred)
            S5_API_LOG(s_api, (ev_code == LAB_PTP_EV_CAM_MODE) ? "[lab] C222 defer\n" : "[lab] C221 defer\n");
        s_ev_deferred = 1u;
        return;
    }

    s5_wr_u32le(s_intr_evt_buf + 0u,  24u);
    s5_wr_u16le(s_intr_evt_buf + 4u,  4u); /* ContainerType = Event */
    s5_wr_u16le(s_intr_evt_buf + 6u,  ev_code);
    s5_wr_u32le(s_intr_evt_buf + 8u,  0xFFFFFFFFu);
    s5_wr_u32le(s_intr_evt_buf + 12u, j10);
    s5_wr_u32le(s_intr_evt_buf + 16u, j11);
    s5_wr_u32le(s_intr_evt_buf + 20u, j12);

    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)s_intr_evt_buf, 32u);
    ((usb_dcache_clean_fn)(uintptr_t)(S5_VA_USB_DCACHE_CLEAN | 1u))();

    /* Sync stock EP3 queue counters atomically */
    uint16_t wr = (uint16_t)(*p_wr + 16u);
    if (wr >= 480u) wr = 0u;
    *p_wr   = wr;
    *p_pend = 1u;
    *p_alen = 24u;
    s_ev_deferred = 0u;

    ((ptp_send_intr_fn)(uintptr_t)(VA_PB5_SEND_INTR_IN | 1u))(1u, 24u, s_intr_evt_buf);
    S5_API_LOG_BLOCK(s_api, {
        if (ev_code == LAB_PTP_EV_CAM_MODE)
            s_api->log_str((j10 == 1u) ? "[lab] C222 j10=1\n" : "[lab] C222 j10=2\n");
        else
            s_api->log_str((j10 == 1u) ? "[lab] C221 j10=1\n" : "[lab] C221 j10=2\n");
    });
}

static void lab_send_event_c221(uint32_t j10) {
    uint32_t j11 = ((uint32_t)s_ble.pub_mac[0] << 8) | (uint32_t)s_ble.pub_mac[1];
    if (j11 == 0u) j11 = 0x1022u; /* Never 0 so Long.toHexString keeps all 8 lower hex digits! */
    uint32_t j12 = ((uint32_t)s_ble.pub_mac[2] << 24) | ((uint32_t)s_ble.pub_mac[3] << 16) |
                   ((uint32_t)s_ble.pub_mac[4] << 8)  | (uint32_t)s_ble.pub_mac[5];
    lab_send_intr_event(LAB_PTP_EV_BT_SEARCH_RES, j10, j11, j12);
}

/* ============================================================================
 * Compact <128 B GetDeviceInfo (0x1001) — Guaranteed < 512 B Single USB Read
 * ============================================================================ */

static uint32_t lab_write_ptp_str(uint8_t *dst, const char *ascii) {
    uint32_t n = 0u;
    while (ascii && ascii[n] && n < 30u) n++;
    if (n == 0u) { dst[0] = 0u; return 1u; }
    dst[0] = (uint8_t)(n + 1u);
    for (uint32_t i = 0u; i < n; ++i) {
        dst[1u + i * 2u]      = (uint8_t)ascii[i];
        dst[1u + i * 2u + 1u] = 0u;
    }
    dst[1u + n * 2u]      = 0u;
    dst[1u + n * 2u + 1u] = 0u;
    return 1u + (n + 1u) * 2u;
}

static uint32_t lab_build_device_info(uint8_t *out) {
    uint32_t p = 0u;
    s5_wr_u16le(out + p, 100u); p += 2u; /* StandardVersion = 1.00 */
    s5_wr_u32le(out + p, 6u);   p += 4u; /* VendorExtensionID */
    s5_wr_u16le(out + p, 100u); p += 2u; /* VendorExtensionVersion */
    p += lab_write_ptp_str(out + p, ""); /* VendorExtensionDesc */
    s5_wr_u16le(out + p, 0u);   p += 2u; /* FunctionalMode */
    /* 5 empty arrays (C2208k.java ignores all 5 arrays; keeps total < 128 B!) */
    for (uint32_t i = 0u; i < 5u; ++i) { s5_wr_u32le(out + p, 0u); p += 4u; }
    p += lab_write_ptp_str(out + p, "Panasonic");
    p += lab_write_ptp_str(out + p, "DC-S9");
    p += lab_write_ptp_str(out + p, "2.0");
    p += lab_write_ptp_str(out + p, s_ble.cam_serial);
    return p;
}

/* ============================================================================
 * Multi-Chunk Streaming Bulk-IN Helpers (0x9917 Gallery / 0x9921 LUT)
 * ============================================================================ */

static inline uint32_t lab_now_ms(void) {
#ifdef S5_HOST_TEST
    return 0u;
#else
    return *(volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
#endif
}

/* Zero-copy 512B-aligned direct SD-DMA read into cached USB TX buffer (eliminates
 * s5_file_stream_read's 16 KiB bounce + uncached memcpy -> 10x faster for 100MB+ videos!). */
static int32_t lab_fs_read_direct(uint32_t fd, uint32_t cached_va, uint32_t want) {
#ifdef S5_HOST_TEST
    return s_api->file_read(fd, (void *)(uintptr_t)cached_va, want);
#else
    typedef uint32_t (*fw_fs_read_fn)(uint32_t, void *, uint32_t, uint32_t, uint32_t, uint32_t *);
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(cached_va, (want + 63u) & ~63u);
    uint32_t stat[2] = { 0u, 0u };
    uint32_t rc = ((fw_fs_read_fn)(uintptr_t)(VA_FW_FS_READ | 1u))(
        fd, (void *)(uintptr_t)cached_va, 0u, want, 0u, stat);
    if (rc != 0u) return -1;
    if (stat[1] > want) stat[1] = want;
    if (s_api && s_api->dcache_clean_inv && stat[1] > 0u)
        s_api->dcache_clean_inv(cached_va, (stat[1] + 63u) & ~63u);
    return (int32_t)stat[1];
#endif
}

static void lab_begin_stream_file_in(const char *path, uint32_t file_off, uint32_t req_len,
                                     const uint8_t *prefix, uint32_t prefix_len,
                                     uint32_t resp_p0, uint32_t resp_npar) {
    lab_close_tx_stream();
    uint32_t cva = lab_get_tx_cached_va();
    void *tx = lab_get_tx_buf();
    if (!tx || !s_api || !s_api->file_open) {
        lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }
    if (file_off >= 0x80000000u || prefix_len > 0xFFFFFFFFu - 12u ||
        req_len > 0xFFFFFFFFu - 12u - prefix_len) {
        lab_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
        return;
    }
    if (s_api->file_open(path, S5_FOPEN_READ, &s_tx_fd) != 0) {
        lab_reply_now(S5_PTP_RC_OBJ_NOT_FOUND, 0, 0u);
        return;
    }
    if (file_off > 0u && s_api->file_seek && s_api->file_seek(s_tx_fd, (int32_t)file_off, S5_SEEK_SET) != 0) {
        s_api->file_close(s_tx_fd);
        lab_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
        return;
    }

    s_tx_fd_open     = 1u;
    s_tx_file_rem    = req_len;
    s_tx_buf_pos     = 0u;
    s_tx_buf_len     = 0u;
    s_tx_direct_dma  = (cva >= 0x04000000u && cva < 0x40000000u && (cva & 63u) == 0u) ? 1u : 0u;
    s_pend_rc      = S5_PTP_RC_OK;
    s_pend_npar    = resp_npar;
    s_pend_par[0]  = resp_p0;

    /* Chunk #1: write 12B PTP header (+ optional prefix) + first <= 64 KiB slice
     * into cached buffer (if available) so Chunk #1 is 128B-aligned and <= 64 KiB! */
    uint8_t *dst = s_tx_direct_dma ? (uint8_t *)(uintptr_t)cva : (uint8_t *)tx;
    uint32_t total_container = 12u + prefix_len + req_len;
    s5_wr_u32le(dst + 0u, total_container);
    s5_wr_u16le(dst + 4u, 2u);
    s5_wr_u16le(dst + 6u, s_cmd_snap.opcode);
    s5_wr_u32le(dst + 8u, s_cmd_snap.trans_id);
    if (prefix && prefix_len > 0u)
        for (uint32_t i = 0u; i < prefix_len; ++i) dst[12u + i] = prefix[i];

    uint32_t hdr_bytes = 12u + prefix_len;
    uint32_t first_want = LAB_TX_USB_SLICE - hdr_bytes;
    if (first_want > s_tx_file_rem) first_want = s_tx_file_rem;

    uint32_t got = (first_want > 0u) ? s_api->file_read(s_tx_fd, dst + hdr_bytes, first_want) : 0u;
    if (first_want > 0u && got == 0u) {
        lab_close_tx_stream();
        lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }
    s_tx_file_rem = (got >= s_tx_file_rem) ? 0u : (s_tx_file_rem - got);
    uint8_t is_last = (s_tx_file_rem == 0u || got < first_want) ? 1u : 0u;
    if (got < first_want) {
        /* Adjust PTP Data container total length on short first read to avoid framing error */
        s5_wr_u32le(dst + 0u, hdr_bytes + got);
    }
    if (is_last) lab_close_tx_stream();

    if (s_tx_direct_dma && s_api && s_api->dcache_clean)
        s_api->dcache_clean(cva, (hdr_bytes + got + 63u) & ~63u);

    s_phase = LAB_PH_STREAM_IN;
    lab_post_data_in(tx, hdr_bytes + got, is_last);
}

static void lab_continue_stream_file_in(void) {
    if (!s_tx_fd_open && s_tx_buf_pos >= s_tx_buf_len) {
        lab_close_tx_stream();
        lab_reply_now(s_pend_rc, s_pend_par, s_pend_npar);
        return;
    }
    uint32_t cva = lab_get_tx_cached_va();
    void *tx = lab_get_tx_buf();
    if (!tx) {
        lab_close_tx_stream();
        lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }

    /* Refill 64 KiB buffer via single direct SD-DMA burst whenever empty, then emit
     * 64 KiB 128B-aligned USB slices (1:1 match with Android p6/k.java 64 KiB bulkTransfer!). */
    if (s_tx_buf_pos >= s_tx_buf_len) {
        if (!s_tx_fd_open || s_tx_file_rem == 0u) {
            lab_close_tx_stream();
            lab_reply_now(s_pend_rc, s_pend_par, s_pend_npar);
            return;
        }
        uint32_t max_burst = s_tx_direct_dma ? LAB_TX_SD_BURST : LAB_TX_USB_SLICE;
        uint32_t want = (s_tx_file_rem > max_burst) ? max_burst : s_tx_file_rem;
        int32_t nr = s_tx_direct_dma
                     ? lab_fs_read_direct(s_tx_fd, cva, want)
                     : (int32_t)s_api->file_read(s_tx_fd, tx, want);
        if (nr <= 0) {
            lab_close_tx_stream();
            lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
            return;
        }
        uint32_t got = (uint32_t)nr;
        s_tx_file_rem = (got >= s_tx_file_rem) ? 0u : (s_tx_file_rem - got);
        s_tx_buf_pos  = 0u;
        s_tx_buf_len  = got;
        if (got < want && s_tx_file_rem > 0u)
            s_pend_rc = S5_PTP_RC_GENERAL_ERROR;
        if (s_tx_file_rem == 0u || got < want) {
            if (s_tx_fd_open && s_api && s_api->file_close) s_api->file_close(s_tx_fd);
            s_tx_fd_open = 0u;
        }
    }

    uint32_t rem_buf = s_tx_buf_len - s_tx_buf_pos;
    uint32_t slice   = (rem_buf > LAB_TX_USB_SLICE) ? LAB_TX_USB_SLICE : rem_buf;
    uint32_t off     = s_tx_buf_pos;
    s_tx_buf_pos    += slice;
    uint8_t is_last  = (s_tx_buf_pos >= s_tx_buf_len && (!s_tx_fd_open || s_tx_file_rem == 0u)) ? 1u : 0u;
    if (is_last) lab_close_tx_stream();

    lab_post_data_in((uint8_t *)tx + off, slice, is_last);
}

/* ============================================================================
 * PTP Command Dispatch (All LUMIX Lab v3.1.0 USB-C Opcodes)
 * ============================================================================ */

static int lab_is_style_rec_tag(uint32_t p1) {
    if (p1 >= 0x020001F0u && p1 <= 0x020001FCu) return 1;
    if (p1 >= 0x02000220u && p1 <= 0x0200022Au) return 1;
    if (p1 >= 0x02000010u && p1 <= 0x0200001Fu) return 1;
    return 0;
}

static int lab_is_handled_opcode(uint16_t op, uint32_t p1) {
    if (op == 0x1001u) return 1;
    if (op == 0x9107u || op == 0x9108u) return 1;
    if ((op == 0x9402u || op == 0x9403u) && lab_is_style_rec_tag(p1)) return 1;
    if (op == 0x940Au || op == 0x940Bu) return 1;
    if (op == 0x9411u && p1 == LAB_GPS_PTP_TAG_CHANGE) return 1;
    if (op == 0x9414u || op == 0x9415u || op == 0x9419u) return 1;
    if (op >= 0x9911u && op <= 0x9918u) return 1;
    if (op >= 0x9921u && op <= 0x9924u) return 1;
    if (op == 0x9931u) return 1;
    return 0;
}

static int lab_card_probe_cb(const S5DirEntry *e, void *ctx) {
    (void)e; (void)ctx;
    return 0; /* Stop on first entry — just probing drive presence */
}

static uint16_t lab_probe_sd_present(char drive_letter) {
    if (!s_api || !s_api->dir_list) return (drive_letter == 'A') ? 1u : 0u;
    char root[4];
    root[0] = drive_letter; root[1] = ':'; root[2] = '\\'; root[3] = '\0';
    return (s_api->dir_list(root, lab_card_probe_cb, 0) >= 0) ? 1u : 0u;
}

static void lab_handle_get_param_9414(uint32_t p1) {
    void *tx = lab_get_tx_buf();
    if (!tx) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
    uint8_t *pay = (uint8_t *)tx + 12u;
    uint32_t plen = 0u;

    if (p1 == 0x51000030u) {
        /* CameraInfo: 0x51000031 (17B serial nibbles) + 0x51000034 (2B destSub=0) */
        s5_wr_u32le(pay + 0u, 0x51000031u);
        s5_wr_u32le(pay + 4u, 17u);
        for (uint32_t i = 0u; i < 17u; ++i) pay[8u + i] = (uint8_t)((i + 1u) & 0x0Fu);
        s5_wr_u32le(pay + 25u, 0x51000034u);
        s5_wr_u32le(pay + 29u, 2u);
        s5_wr_u16le(pay + 33u, 0u);
        plen = 35u;
    } else if (p1 == 0x12010060u) {
        /* LensInfo: 0x12010061 (61B name) + 0x12010062 (2B ver 1.0) + 0x12010063 (13B serial) */
        s5_wr_u32le(pay + 0u, 0x12010061u);
        s5_wr_u32le(pay + 4u, 61u);
        for (uint32_t i = 0u; i < 61u; ++i) pay[8u + i] = 0u;
        lab_copy_str((char *)(pay + 8u), 61u, "LUMIX S 20-60/F3.5-5.6", 22u);
        uint32_t o = 69u;
        s5_wr_u32le(pay + o + 0u, 0x12010062u);
        s5_wr_u32le(pay + o + 4u, 2u);
        s5_wr_u16le(pay + o + 8u, 0x0100u); /* Ver 1.0 */
        o += 10u;
        s5_wr_u32le(pay + o + 0u, 0x12010063u);
        s5_wr_u32le(pay + o + 4u, 13u);
        for (uint32_t i = 0u; i < 13u; ++i) pay[o + 8u + i] = 0u;
        lab_copy_str((char *)(pay + o + 8u), 13u, "S5LENS000001", 12u);
        plen = o + 21u;
    } else if (p1 == 0x12000010u || p1 == 0x12000015u) {
        /* CardStatus (g.All=0x12000010 or g.CardStatus=0x12000015 -> TLV tag 0x12000015):
         * u32 tag=0x12000015, u32 6, u16 count=2, u16 sd1, u16 sd2 (probed live!) */
        uint16_t sd1 = lab_probe_sd_present('A');
        uint16_t sd2 = lab_probe_sd_present('B');
        s5_wr_u32le(pay + 0u, 0x12000015u);
        s5_wr_u32le(pay + 4u, 6u);
        s5_wr_u16le(pay + 8u, 2u);
        s5_wr_u16le(pay + 10u, sd1);
        s5_wr_u16le(pay + 12u, sd2);
        plen = 14u;
    } else if (p1 == 0x53000011u) {
        plen = lab_lut_build_info_list(&s_lut, pay, LAB_TX_STREAM_CHUNK - 12u);
    } else if (p1 == 0x53000016u) {
        plen = lab_lut_build_disp_setting(&s_lut, pay, 1024u);
    } else if (p1 == 0x53000021u) {
        s5_wr_u32le(pay + 0u, 0x53000021u);
        s5_wr_u32le(pay + 4u, 2u);
        s5_wr_u16le(pay + 8u, 0u);
        plen = 10u;
    } else if (p1 == 0x0D800012u) {
        plen = lab_style_build_lv_qual_list(pay, 64u);
    } else {
        s5_wr_u32le(pay + 0u, p1);
        s5_wr_u32le(pay + 4u, 0u);
        plen = 8u;
    }
    lab_send_data_in_single(plen, S5_PTP_RC_OK, 0, 0u);
}

static void lab_finish_small_data_out(void) {
    uint16_t op = s_cmd_snap.opcode;
    uint32_t p1 = s_cmd_snap.param[0];
    const uint8_t *pay = s_rx_small;
    uint32_t len = s_rx_off;

    if (s_rx_overflow) {
        lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }

    if (op == 0x9415u) {
        if (p1 == 0x53000031u && len >= 24u) {
            /* UuidSearch: u32 tag, u32 16, u8[16] appUuid -> queue 0xC221 after OK! */
            int matched = 0;
            if (s_ble.has_paired_uuid)
                matched = s5_gatt_memeq(s_ble.paired_uuid, pay + 8u, 16u);
            s_c221_j10       = matched ? 1u : 2u;
            s_fire_c221_next = 1u;
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;
        }
        if (p1 == 0x53000032u) {
            /* PairingOperation -> ensure BLE advertising in Pairing Mode (0x03) */
            if (lab_ble_set_active(&s_ble, 1, 1u) == 0 && s_ble_wake.pending) {
                s_ble_manual = 1u;
                lab_ble_wake_reset(&s_ble_wake);
            }
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;
        }
        if (p1 == 0x53000033u && len >= 9u) {
            /* ConnectedDeviceNameNotify: u32 tag, u32 33, u8[33] phoneModelAscii */
            lab_copy_str(s_ble.paired_phone, sizeof(s_ble.paired_phone),
                         (const char *)(pay + 8u), len - 8u);
            s_kv_dirty_pair = 1u;
            /* Pairing & USB handshake succeeded — release /dev/stpbt unless user manually kept BLE ON */
            if (s_ble.bt_active && !lab_ble_keep_wanted())
                (void)lab_ble_set_active(&s_ble, 0, 0u);
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;
        }
        if (p1 >= 0x53000013u && p1 <= 0x53000016u) {
            int rc = lab_lut_handle_set_param(&s_lut, p1, pay, len);
            lab_reply_now((rc == 0) ? S5_PTP_RC_OK : S5_PTP_RC_INVALID_PARAM, 0, 0u);
            return;
        }
        if (p1 == 0x0D800011u && len >= 16u) {
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;
        }
        lab_reply_now(S5_PTP_RC_OK, 0, 0u);
        return;
    }

    if (op == 0x9922u) {
        /* LumixLutStartFileData: Param1=slotId, Data=256B raw ASCII name */
        int rc = lab_lut_start_upload(&s_lut, p1, pay, len);
        lab_reply_now((rc == 0) ? S5_PTP_RC_OK : S5_PTP_RC_INVALID_PARAM, 0, 0u);
        return;
    }
    if (op == 0x9403u) {
        (void)lab_style_handle_set_rec(&s_style, p1, pay, len);
        lab_reply_now(S5_PTP_RC_OK, 0, 0u);
        return;
    }
    if (op == 0x9419u) {
        (void)lab_style_handle_ctrl(&s_style, p1, pay, len);
        lab_reply_now(S5_PTP_RC_OK, 0, 0u);
        return;
    }
    if (op == 0x940Bu) {
        /* LumixSetSetupInfo: LocationInformationSetting (0x0800001C), TimeSetting (0x08000011),
         * HomeSetting (0x08000014). */
        if (p1 == LAB_GPS_PTP_PROP_SETTING && len >= 10u &&
            s5_rd_u32le(pay + 0u) == LAB_GPS_PTP_PROP_SETTING) {
            uint32_t vlen = s5_rd_u32le(pay + 4u);
            if (vlen >= 2u && vlen <= len - 8u) {
                uint8_t en = (s5_rd_u16le(pay + 8u) != 0u) ? 1u : 0u;
                lab_gps_set_enabled_state(&s_ble.gps, en, s_ble.ble_connected ? 1u : 0u, 1u);
                S5_API_LOG(s_api, en ? "[lab] PTP GPS:ON\n" : "[lab] PTP GPS:OFF\n");
            }
        } else if (p1 == LAB_CLK_PTP_PROP_TIME) {
            int crc = lab_clk_stage_ptp_time20(&s_ble.clk, pay, len, lab_now_ms());
            if (crc == 0)
                S5_API_LOG(s_api, "[lab] PTP CLK:time\n");
            else if (crc != -5 && s_ble.clk.drop_count <= 3u)
                S5_API_LOG(s_api, "[lab] PTP CLK:drop\n");
        } else if (p1 == LAB_CLK_PTP_PROP_HOME) {
            int crc = lab_clk_stage_ptp_home12(&s_ble.clk, pay, len);
            if (crc == 0)
                S5_API_LOG(s_api, "[lab] PTP CLK:home\n");
            else if (crc != -5 && s_ble.clk.drop_count <= 3u)
                S5_API_LOG(s_api, "[lab] PTP CLK:drop\n");
        }
        /* Always return OK (by design) so LUMIX Lab USB-C handshake never aborts if en_clk==0 */
        lab_reply_now(S5_PTP_RC_OK, 0, 0u);
        return;
    }
    if (op == 0x9411u) {
        /* LumixSendGPSData: 0x01000021 GpsChangeNotification (30B LE) */
        if (p1 == LAB_GPS_PTP_TAG_CHANGE && s_ble.gps.enabled) {
            int grc = lab_gps_stage_ptp30(&s_ble.gps, pay, len, lab_now_ms());
            if (grc == 0 && s_ble.gps.rx_count <= 3u)
                S5_API_LOG(s_api, "[lab] PTP GPS:rx\n");
            else if (grc != 0 && s_ble.gps.drop_count <= 3u)
                S5_API_LOG(s_api, "[lab] PTP GPS:drop\n");
        }
        lab_reply_now(S5_PTP_RC_OK, 0, 0u);
        return;
    }
    lab_reply_now(S5_PTP_RC_OK, 0, 0u);
}

typedef struct {
    int      forward;
    int      do_c221;
    int      do_c222;
    uint32_t c221_j10;
    uint32_t c222_j10;
} LabPtpPostAction;

static void lab_handle_ptp_msg_locked(S5PtpMsg *msg, LabPtpPostAction *post);

static void lab_handle_ptp_msg(S5PtpMsg *msg) {
    if (!s_enable_lab || s_deinited || !msg || msg->type != 4u) {
        if (s_next_ptp) s_next_ptp(msg);
        return;
    }
    LabPtpPostAction post = { 0, 0, 0, 0u, 0u };
    lab_state_lock_task();
    lab_handle_ptp_msg_locked(msg, &post);
    lab_state_unlock();

    /* Never invoke stock s_next_ptp() while holding s_lab_state_lock! */
    if (post.forward && s_next_ptp)
        s_next_ptp(msg);
    if (post.do_c221 || post.do_c222) {
        lab_state_lock_task();
        if (!s_deinited) {
            if (post.do_c221) lab_send_event_c221(post.c221_j10);
            if (post.do_c222) {
                uint32_t hw = lab_now_ms();
                if (hw != 0u && post.c222_j10 == 1u) {
                    /* Real HW: delay 0xC222(1) ~450 ms so CameraGalleryActivity finishes
                     * onCreate/registerReceiver (MainActivity.I ignores it if on CameraFragment!) */
                    s_c222_fire_ms = hw + 450u;
                    s_c222_armed   = 1u;
                } else {
                    lab_send_intr_event(LAB_PTP_EV_CAM_MODE, post.c222_j10, 0u, 0u);
                }
            }
        }
        lab_state_unlock();
    }
}

static void lab_handle_ptp_msg_locked(S5PtpMsg *msg, LabPtpPostAction *post) {
    uint32_t mid = msg->msg_id;
    S5PtpHdr *cmd = lab_cmd_hdr();

    if (s_ev_deferred)
        lab_send_intr_event(s_ev_code, s_ev_j10, s_ev_j11, s_ev_j12);

    /* 1. New PTP Command arrival (0x0009C037) */
    if (mid == S5_PTP_MSG_CMD) {
        uint16_t op = cmd->opcode;
        lab_close_tx_stream(); /* Release any abandoned Bulk-IN file FD before new command */
        /* Issue #79: clean reset on OpenSession (0x1002) / CloseSession (0x1003) so an
         * earlier USB-C unplug mid-transfer never wedges Bulk-OUT or EP3 on reconnect! */
        if (op == 0x1002u || op == 0x1003u) {
            s_active_op   = 0u;
            s_phase       = LAB_PH_IDLE;
            s_rx_off      = 0u;
            s_rx_expected = 0u;
            s_ev_deferred = 0u;
            s_c222_armed  = 0u;
            if (op == 0x1003u) {
                lab_gps_stage_clear(&s_ble.gps, LAB_GPS_SRC_USB);
                lab_clk_clear_ptp(&s_ble.clk, 0);
            }
        }
        if (op != 0x9924u && op != 0x9923u && s_lut.up_pending && (!s_http || !s_http->lut_rx_active))
            lab_lut_cancel_upload(&s_lut);
        int handled = lab_is_handled_opcode(op, cmd->param[0]);
        lab_log_ptp_op(op, cmd->param[0], handled);
        if (!handled) {
            s_active_op = 0u;
            s_phase     = LAB_PH_IDLE;
            post->forward = 1;
            return;
        }

        s_ptp_last_ms = lab_now_ms();
        s_active_op   = op;
        s_cmd_snap    = *cmd;
        s_rx_off      = 0u;
        s_rx_expected = 0u;
        s_rx_chunks   = 0u;
        s_rx_overflow = 0u;

        void *tx = lab_get_tx_buf();
        uint8_t *pay = tx ? ((uint8_t *)tx + 12u) : 0;

        switch (op) {
        case 0x1001u: {
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint32_t n = lab_build_device_info(pay);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9107u: {
            /* GetCapabilityInfoSize: 7 x u32 = 28B (p205s6/C2222z.java) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint32_t n = lab_style_build_cap_size(s_cmd_snap.param[0], pay, 28u);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9108u: {
            /* GetCapabilityInfo: p260x6/{a,b,c,g}.java ENUM capability payload */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint32_t n = lab_style_build_cap_info(s_cmd_snap.param[0], pay, 2048u, 0);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9414u:
            lab_handle_get_param_9414(s_cmd_snap.param[0]);
            return;

        case 0x940Au: {
            /* LumixGetSetupInfo (0x0800001C LocationInformationSetting -> live gps.enabled) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint16_t val = (s_cmd_snap.param[0] == LAB_GPS_PTP_PROP_SETTING && s_ble.gps.enabled) ? 1u : 0u;
            s5_wr_u32le(pay + 0u, s_cmd_snap.param[0]);
            s5_wr_u32le(pay + 4u, 2u);
            s5_wr_u16le(pay + 8u, val);
            lab_send_data_in_single(10u, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9402u: {
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint32_t n = lab_style_handle_get_rec(&s_style, s_cmd_snap.param[0], pay, 2048u);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9415u:
        case 0x940Bu:
        case 0x9411u:
        case 0x9403u:
        case 0x9419u:
        case 0x9922u:
            s_phase = LAB_PH_DATA_OUT;
            lab_arm_data_out();
            return;

        case 0x9923u:
            lab_lut_cancel_upload(&s_lut);
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;

        case 0x9924u:
            s_phase = LAB_PH_STREAM_OUT;
            lab_arm_data_out();
            return;

        case 0x9921u: {
            /* LumixLutGetFileData (17B Cmd: param[0]=0x53000012, param[1]&0xFF=slotId) */
            lab_lut_refresh(&s_lut);
            uint8_t sid = (uint8_t)(s_cmd_snap.param[1] & 0xFFu);
            if (sid >= LAB_LUT_MAX_SLOTS || !s_lut.slots[sid].used || s_lut.slots[sid].file_size == 0u) {
                lab_reply_now(S5_PTP_RC_OBJ_NOT_FOUND, 0, 0u);
                return;
            }
            char path[32];
            lab_lut_make_path(path, s_lut.slots[sid].fname83);
            uint32_t fsz = s_lut.slots[sid].file_size;
            uint8_t pfx[12];
            s5_wr_u32le(pfx + 0u, 0x53000012u);
            s5_wr_u32le(pfx + 4u, 4u + fsz); /* tlvLen */
            s5_wr_u32le(pfx + 8u, fsz);      /* fileSize */
            lab_begin_stream_file_in(path, 0u, fsz, pfx, 12u, 0u, 0u);
            return;
        }
        case 0x9918u: /* LumixControlCameraMode (1=enter -> 0xC222 j10=1, 2=exit -> j10=2) */
            if (s_cmd_snap.param[0] == 1u || s_cmd_snap.param[0] == 2u) {
                s_c222_j10       = s_cmd_snap.param[0];
                s_fire_c222_next = 1u;
            }
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;

        case 0x9911u: /* LumixGallerySetCurrentSD: 1=SD1(0), 2=SD2(1) */
            s_gal.ui_cur_slot = (s_cmd_snap.param[0] == 2u) ? 1u : 0u;
            lab_gal_bind_slot(&s_gal, s_gal.ui_cur_slot);
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;

        case 0x9912u: { /* LumixGalleryGetListCount (param[1..2] = optional YYYYMMDD filter) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            lab_gal_bind_slot(&s_gal, s_gal.ui_cur_slot);
            uint32_t cnt = lab_gal_count_filtered(&s_gal, s_cmd_snap.param[1], s_cmd_snap.param[2]);
            s5_wr_u32le(pay, cnt);
            lab_send_data_in_single(4u, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9913u: { /* LumixGalleryGetInfoList (601 B/entry; param[3..4] = optional YYYYMMDD) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            lab_gal_bind_slot(&s_gal, s_gal.ui_cur_slot);
            uint32_t n = lab_gal_build_info_list(&s_gal, s_cmd_snap.param[0],
                                                 s_cmd_snap.param[1],
                                                 s_cmd_snap.param[3], s_cmd_snap.param[4],
                                                 0, pay, LAB_TX_STREAM_CHUNK - 12u);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9931u: { /* LumixSelectTransferGetInfoList (596 B/entry) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            lab_gal_bind_slot(&s_gal, s_gal.ui_cur_slot);
            uint32_t n = lab_gal_build_info_list(&s_gal, s_cmd_snap.param[0],
                                                 s_cmd_snap.param[1],
                                                 s_cmd_snap.param[3], s_cmd_snap.param[4],
                                                 1, pay, LAB_TX_STREAM_CHUNK - 12u);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9914u: { /* LumixGalleryGetBurstInfoList (0 items) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            s5_wr_u32le(pay + 0u, s_cmd_snap.param[1]);
            s5_wr_u32le(pay + 4u, 0u);
            pay[8] = 0u;
            lab_send_data_in_single(9u, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9915u: { /* LumixGalleryGetThumbnail -> real EXIF JPEG thumbnail (strict 64 KiB TX slab!) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint32_t tlen = lab_gal_extract_exif_thumb(&s_gal, s_cmd_snap.param[0], pay, LAB_TX_USB_SLICE - 12u);
            if (tlen == 0u) {
                lab_reply_now(S5_PTP_RC_OBJ_NOT_FOUND, 0, 0u);
                return;
            }
            lab_send_data_in_single(tlen, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9916u: { /* LumixGalleryGetObjectStart */
            const LabGalItem *it = lab_gal_find(&s_gal, s_cmd_snap.param[0]);
            if (!it) { lab_reply_now(S5_PTP_RC_OBJ_NOT_FOUND, 0, 0u); return; }
            /* A6/r.java:2349 & LlcService.java:1442:
             * param[1] = media type (1=RAW, 2=JPG, 4=MP4, 5=MOV, 6=HEIF);
             * param[3] = transfer mode (1=orig, 2=resized, 3=manual gallery transfer — NOT RAW!). */
            int is_vid = (it->type == LAB_GAL_TYPE_MP4 || it->type == LAB_GAL_TYPE_MOV);
            int want_raw = !is_vid && ((s_cmd_snap.param[1] == 1u && it->has_raw)
                           || (!it->has_jpg && it->has_raw));
            s_gal.sel_total_size = want_raw ? it->raw_size : it->jpg_size;
            lab_gal_build_path(&s_gal, s_gal.sel_path, it, want_raw);
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9917u: { /* LumixGalleryGetObjectData (stream + 16B Rsp Param1=totalSize!) */
            if (s_gal.sel_total_size == 0u || s_gal.sel_path[0] == '\0') {
                lab_reply_now(S5_PTP_RC_OBJ_NOT_FOUND, 0, 0u);
                return;
            }
            uint32_t off = s_cmd_snap.param[0];
            uint32_t req = s_cmd_snap.param[2];
            if (off >= s_gal.sel_total_size) {
                lab_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
                return;
            }
            uint32_t avail = s_gal.sel_total_size - off;
            if (req == 0u || req > avail) req = avail;
            s_gal.files_sent++;
            lab_begin_stream_file_in(s_gal.sel_path, off, req, 0, 0u, s_gal.sel_total_size, 1u);
            return;
        }
        default:
            lab_reply_now(S5_PTP_RC_OP_NOT_SUPPORTED, 0, 0u);
            return;
        }
    }

    /* 2. Data-IN completion / Data-OUT chunk arrival */
    if (s_active_op != 0u &&
        (mid == S5_PTP_MSG_DATA_RX_A || mid == S5_PTP_MSG_DATA_RX_B || mid == S5_PTP_MSG_DATA_DONE)) {
        const S5PtpRxInfo *rx = (const S5PtpRxInfo *)msg->param;

        if (s_phase == LAB_PH_DATA_IN) {
            if (!rx || rx->is_last)
                lab_reply_now(s_pend_rc, s_pend_par, s_pend_npar);
            return;
        }
        if (s_phase == LAB_PH_STREAM_IN) {
            if (!rx || rx->is_last) {
                lab_reply_now(s_pend_rc, s_pend_par, s_pend_npar);
            } else {
                lab_continue_stream_file_in();
            }
            return;
        }
        if (s_phase == LAB_PH_DATA_OUT || s_phase == LAB_PH_STREAM_OUT) {
            if (!rx) {
                if (s_phase == LAB_PH_STREAM_OUT) lab_lut_cancel_upload(&s_lut);
                lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
                return;
            }
            const uint8_t *src = (const uint8_t *)(uintptr_t)rx->buf_va;
            uint32_t len = rx->len;
            int is_first = (s_rx_chunks == 0u);
            if (is_first) {
                if (len < 12u || !src) {
                    s_rx_overflow = 1u;
                    len = 0u;
                } else {
                    uint32_t clen = s5_rd_u32le(src);
                    s_rx_expected = (clen >= 12u) ? (clen - 12u) : 0u;
                    src += 12u;
                    len -= 12u;
                }
            }
            s_rx_chunks++;

            if (s_phase == LAB_PH_STREAM_OUT) {
                if (!s_rx_overflow) {
                    if (s_rx_expected > 0u) {
                        uint32_t rem = (s_rx_expected > s_lut.up_written)
                                           ? (s_rx_expected - s_lut.up_written) : 0u;
                        if (len > rem) len = rem;
                    }
                    if (lab_lut_upload_chunk(&s_lut, src, len, is_first, rx->is_last ? 1 : 0) != 0)
                        s_rx_overflow = 1u;
                }
                if (rx->is_last) {
                    if (s_rx_overflow) lab_lut_cancel_upload(&s_lut);
                    lab_reply_now(s_rx_overflow ? S5_PTP_RC_GENERAL_ERROR : S5_PTP_RC_OK, 0, 0u);
                } else {
                    lab_arm_data_out();
                }
                return;
            }

            /* Small Data-OUT into s_rx_small[] */
            if (len > 0u && !s_rx_overflow) {
                if (s_rx_off > LAB_RX_SMALL_CAP || len > LAB_RX_SMALL_CAP - s_rx_off)
                    s_rx_overflow = 1u;
                else {
                    for (uint32_t i = 0u; i < len; ++i) s_rx_small[s_rx_off + i] = src[i];
                    s_rx_off += len;
                }
            }
            if (rx->is_last) {
                if (s_rx_expected > 0u && s_rx_off > s_rx_expected)
                    s_rx_off = s_rx_expected;
                lab_finish_small_data_out();
            } else {
                lab_arm_data_out();
            }
            return;
        }
    }

    /* 3. Response completed (0x0009C05B): reset state, let stock re-arm Bulk-OUT, fire 0xC221/0xC222 */
    if (mid == S5_PTP_MSG_RESP_DONE && s_active_op != 0u) {
        post->do_c221    = s_fire_c221_next;
        post->do_c222    = s_fire_c222_next;
        post->c221_j10   = s_c221_j10;
        post->c222_j10   = s_c222_j10;
        s_fire_c221_next = 0u;
        s_fire_c222_next = 0u;
        s_active_op      = 0u;
        s_phase          = LAB_PH_IDLE;
        post->forward    = 1;
        return;
    }

    post->forward = 1;
}

/* ============================================================================
 * 09_postboot5 USB PID (0x2387), Model ("DC-S9") & PTP Hook Management
 * ============================================================================ */

static uint32_t lab_hook_pid_a(void) {
    uint32_t pid = s_next_pid_a ? s_next_pid_a() : 0x2382u;
    if (s_enable_lab && !s_deinited && pid == 0x2382u) return LAB_USB_PID_DCS9;
    return pid;
}

static uint32_t lab_hook_pid_b(void) {
    uint32_t pid = s_next_pid_b ? s_next_pid_b() : 0x2382u;
    if (s_enable_lab && !s_deinited && pid == 0x2382u) return LAB_USB_PID_DCS9;
    return pid;
}

/* Post-hook on 0x07F69454 (bl 0x07F83B88): fires deferred 0xC221/0xC222 the exact
 * microsecond stock's queued EP3 events finish draining (msg_id 0x0009C065). */
static void lab_hook_usb_evt(uint32_t a0, uint32_t a1, uint32_t msg_id, void *param, uint32_t a4) {
    if (s_next_usb_evt) s_next_usb_evt(a0, a1, msg_id, param, a4);
    if (s_enable_lab && !s_deinited && s_ev_deferred && msg_id == LAB_USB_MSG_EP3_DONE)
        lab_send_intr_event(s_ev_code, s_ev_j10, s_ev_j11, s_ev_j12);
}

/* Hook on 0x07F76000 (bl 0x07F75ECE): fixes 3 Panasonic DC-S5 multi-chunk (>512 KiB)
 * Bulk-OUT driver bugs in 09_postboot5.bin during active LUMIX Lab Data-OUT (e.g. 0x9924):
 *   1. 0x07F764B0 clobbers st[2] (+0x08) to 0 on chunk #2+, causing stock 0x07F75EDA
 *      to re-parse the first 4 payload bytes (e.g. "0000" = 808 MB) as total_len.
 *   2. 0x07F75F2C computes (0x80000 - total_rcvd) instead of (0x80000 - chunk_rcvd),
 *      which underflows on chunk #2+ and would DMA >512 KiB into a 512 KiB buffer.
 *   3. 0x07F75EF2 reports total_len instead of chunk_rcvd as rx->len on final chunk. */
static uint32_t lab_hook_usb_out_done(void) {
    if (!s_enable_lab || s_deinited || s_active_op == 0u ||
        (s_phase != LAB_PH_DATA_OUT && s_phase != LAB_PH_STREAM_OUT)) {
        return s_next_usb_out ? s_next_usb_out() : 0u;
    }

    usb_ep_u32_fn     get_actual = (usb_ep_u32_fn)(uintptr_t)(VA_PB5_USB_EP_GET_ACTUAL | 1u);
    usb_ep_u32_fn     get_mps    = (usb_ep_u32_fn)(uintptr_t)(VA_PB5_USB_EP_GET_MPS | 1u);
    usb_ep_arm_out_fn arm_out    = (usb_ep_arm_out_fn)(uintptr_t)(VA_PB5_USB_EP_ARM_OUT | 1u);
    usb_notify_fn     notify     = (usb_notify_fn)(uintptr_t)(VA_PB5_USB_NOTIFY | 1u);
    usb_set_state_fn  set_state  = (usb_set_state_fn)(uintptr_t)(VA_PB5_USB_SET_STATE | 1u);

    uint32_t actual = get_actual(1u);
    s_ptp_last_ms = lab_now_ms();
    volatile uint32_t *st = (volatile uint32_t *)(uintptr_t)VA_PB5_USB_OUT_STATE;
    volatile uint16_t *p_last = (volatile uint16_t *)(uintptr_t)(VA_PB5_USB_OUT_STATE + 0x20u);

    if (s_rx_chunks == 0u && st[6] == 0u) {
        /* First packet of chunk #1: read 12-byte PTP container total length */
        uint32_t base_va = st[0];
        if (base_va == 0u) return 3u;
        uint32_t tlen = (actual >= 4u) ? s5_rd_u32le((const uint8_t *)(uintptr_t)base_va) : actual;
        if (tlen < actual) tlen = actual;
        st[4] = tlen;
        st[5] = actual;
        st[6] = actual;
        st[2] = actual;
        st[7] = base_va;
        *p_last = 0u;
    } else {
        st[5] += actual;
        st[6] += actual;
    }

    uint32_t mps = get_mps(1u);
    if (mps == 0u) return 3u;

    uint32_t total_len  = st[4];
    uint32_t total_rcvd = st[5];
    uint32_t chunk_rcvd = st[6];

    if (total_rcvd >= total_len || actual == 0u || actual < mps) {
        st[2] = chunk_rcvd;
        st[0] = st[7];
        st[9] = 0u;
        *p_last = 1u;
        (void)notify(44u, (void *)(uintptr_t)VA_PB5_USB_OUT_STATE);
        set_state(8u);
        return 0u;
    }

    if (chunk_rcvd >= 0x80000u || (0x80000u - chunk_rcvd) < mps) {
        st[2] = chunk_rcvd;
        st[0] = st[7];
        st[9] = 0u;
        *p_last = 0u;
        (void)notify(44u, (void *)(uintptr_t)VA_PB5_USB_OUT_STATE);
        return 0u;
    }

    uint32_t rem_total = total_len - total_rcvd;
    uint32_t rem_chunk = 0x80000u - chunk_rcvd;
    uint32_t want = (rem_total > rem_chunk) ? rem_chunk : rem_total;
    uint32_t req  = ((want + mps - 1u) / mps) * mps;
    if (req > rem_chunk) req = (rem_chunk / mps) * mps;

    uint32_t dst_va = st[7] + chunk_rcvd;
    uint8_t flags = *(const volatile uint8_t *)(uintptr_t)(VA_PB5_USB_OUT_STATE + 0x0Cu);
    if (arm_out(dst_va, req, 1u, flags) != 0u) {
        st[2] = 0u;
        st[9] = 3u;
        *p_last = 1u;
        (void)notify(44u, (void *)(uintptr_t)VA_PB5_USB_OUT_STATE);
    }
    return 0u;
}

static void lab_apply_model_spoof(int enable) {
    uint32_t n = (uint32_t)(sizeof(k_lab_lit_slots) / sizeof(k_lab_lit_slots[0]));
    for (uint32_t i = 0u; i < n; ++i) {
        if (s_api && s_api->dcache_clean_inv)
            s_api->dcache_clean_inv(k_lab_lit_slots[i].lit_addr, 4u);
        uint32_t cur  = s5_mmio_rd32(k_lab_lit_slots[i].lit_addr);
        uint32_t fake = (uint32_t)(uintptr_t)&s_fake_s9_blk[k_lab_lit_slots[i].blk_off];
        if (cur != k_lab_lit_slots[i].stock_val && cur != fake)
            return;
    }
    if (enable && s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)s_fake_s9_blk, (uint32_t)sizeof(s_fake_s9_blk));

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t fake = (uint32_t)(uintptr_t)&s_fake_s9_blk[k_lab_lit_slots[i].blk_off];
        uint32_t tgt  = enable ? fake : k_lab_lit_slots[i].stock_val;
        s5_mmio_wr32(k_lab_lit_slots[i].lit_addr, tgt);
        s5_dmb_sy();
        if (s_api && s_api->dcache_clean_inv)
            s_api->dcache_clean_inv(k_lab_lit_slots[i].lit_addr, 4u);
    }
}

/* Safe 2-byte aligned Thumb-2 halfword pair read (avoids unaligned LDR at 4n+2 BL callsites)
 * with L1 D-Cache invalidate so CPU0 never pins pre-DMA zeroes after TID 254 loads postboot5. */
static inline uint32_t lab_rd32_hw2(uint32_t va) {
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va, 4u);
    uint32_t lo = (uint32_t)*(const volatile uint16_t *)(uintptr_t)va;
    uint32_t hi = (uint32_t)*(const volatile uint16_t *)(uintptr_t)(va + 2u);
    return lo | (hi << 16);
}

static void lab_reinstall_bl_if_stock(uint32_t va, uint32_t stock_word, void *fn,
                                      S5HookId *hid, void **next_slot) {
    if (lab_rd32_hw2(va) != stock_word) return;
    if (*hid != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(*hid);
        *hid = S5_HOOK_INVALID_ID;
        *next_slot = 0;
    }
    (void)s_api->hook_bl(va, fn, hid, next_slot);
}

static void lab_ensure_hooks(void) {
    if (!s_api || s_deinited) return;
    /* Gate on 09_postboot5.bin "LOAD" header magic (with D-Cache invalidate) before probing callsites */
    if (s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(S5_PB5_BASE_ADDR, 4u);
    if (*(const volatile uint32_t *)(uintptr_t)S5_PB5_BASE_ADDR != S5_PB_LOAD_MAGIC)
        return;
    /* Install or self-heal 09_postboot5 hooks if postboot5 was reloaded in RAM (Issue #79) */
    lab_reinstall_bl_if_stock(VA_PB5_PID_CALL_A, PB5_PID_CALL_A_STOCK,
                              (void *)lab_hook_pid_a, &s_hk_pid_a, (void **)&s_next_pid_a);
    lab_reinstall_bl_if_stock(VA_PB5_PID_CALL_B, PB5_PID_CALL_B_STOCK,
                              (void *)lab_hook_pid_b, &s_hk_pid_b, (void **)&s_next_pid_b);
    /* Chained BL hook on 0x07F6943E: wait until Core DevLink claims stock BL first
     * so s5_devlink_poll_heal() never misses 09_postboot5 reload/dram_sleep wake! */
    uint32_t w_ptp = lab_rd32_hw2(S5_VA_PTP_MSG_CALLSITE);
    if (w_ptp == S5_PTP_MSG_CALLSITE_STOCK && s_hk_ptp != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_hk_ptp);
        s_hk_ptp = S5_HOOK_INVALID_ID;
        s_next_ptp = 0;
    }
    if (s_hk_ptp == S5_HOOK_INVALID_ID && w_ptp != 0u && w_ptp != 0xFFFFFFFFu) {
        static uint8_t s_ptp_wait_ticks = 0u;
        if (w_ptp != S5_PTP_MSG_CALLSITE_STOCK || s_ptp_wait_ticks >= 4u) {
            (void)s_api->hook_bl(S5_VA_PTP_MSG_CALLSITE, (void *)lab_handle_ptp_msg, &s_hk_ptp, (void **)&s_next_ptp);
            s_ptp_wait_ticks = 0u;
        } else {
            s_ptp_wait_ticks++;
        }
    }
    lab_reinstall_bl_if_stock(VA_PB5_USB_EVT_CALL, PB5_USB_EVT_CALL_STOCK,
                              (void *)lab_hook_usb_evt, &s_hk_usb_evt, (void **)&s_next_usb_evt);
    lab_reinstall_bl_if_stock(VA_PB5_USB_OUT_DONE_CALL, PB5_USB_OUT_DONE_STOCK,
                              (void *)lab_hook_usb_out_done, &s_hk_usb_out, (void **)&s_next_usb_out);
    lab_apply_model_spoof(s_enable_lab ? 1 : 0);
}

static int lab_str_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static void lab_persist_pair_if_dirty(void) {
    if (!s_api || s_kv == S5_KV_INVALID_HANDLE) return;
    if (!s_kv_dirty_pair && s_ble.step_mask != 0x0Fu) return;

    int changed = 0;
    if (s_ble.has_paired_uuid) {
        if (!s_has_saved_uuid || !s5_gatt_memeq(s_ble.paired_uuid, s_saved_uuid, 16u))
            changed = 1;
    }
    if (s_ble.paired_phone[0] && !lab_str_eq(s_ble.paired_phone, s_saved_phone))
        changed = 1;

    if (changed) {
        if (s_ble.has_paired_uuid && s_api->kv_set_blob) {
            (void)s_api->kv_set_blob(s_kv, "pair_uuid", s_ble.paired_uuid, 16u);
            s5_gatt_memcpy(s_saved_uuid, s_ble.paired_uuid, 16u);
            s_has_saved_uuid = 1u;
        }
        if (s_ble.paired_phone[0] && s_api->kv_set_str) {
            (void)s_api->kv_set_str(s_kv, "pair_name", s_ble.paired_phone);
            lab_copy_str(s_saved_phone, sizeof(s_saved_phone), s_ble.paired_phone, 35u);
        }
        if (s_api->kv_flush) (void)s_api->kv_flush();
        S5_API_LOG(s_api, "[lab] KV pair saved!\n");
        if (s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
            s_api->ui_invalidate();
    }
    s_kv_dirty_pair = 0u;
    if (s_ble.step_mask == 0x0Fu)
        s_ble.step_mask = 0u;
}

static int lab_apply_ap(int enable);

/* Chained uiTSK heartbeat (~100 Hz; throttled to 500 ms when enabled, 0-overhead OFF):
 *   1. Self-heals 09_postboot5 PID/Model/PTP hooks even before Luminol UI is opened.
 *   2. Persists BLE pairing to KV the instant 4-step GATT finishes.
 *   3. Fires delayed 0xC222(j10=1) mode-change event after 0x9918(1).
 *   4. Route C BLE->Wi-Fi handoff: handles ACTION_MODE writes, starts ap0 + HTTPS :443,
 *      and sends AP_STATE=0x01 notification as soon as ap0 (192.168.54.1) is up. */
/* Stateless anti-sleep predicate: returns 1 while Wi-Fi HTTP/DMA, BLE->AP handoff,
 * or USB-C PTP transfer is active (plus a 20s grace window). Once idle, returns 0 so
 * the user's normal Auto LVF/Monitor Off & Sleep Mode timers count down unmodified. */
static int lab_is_transfer_active(uint32_t now) {
    if (s_http && s_http->running) {
        if (s_http->dma_inflight || s_http->lut_rx_active) return 1;
        for (uint32_t i = 0u; i < LAB_HTTP_MAX_CONNS; ++i) {
            const LabHttpSlot *sl = &s_http->slots[i];
            if (sl->active && (sl->tx_mode != LAB_HTTP_TX_IDLE ||
                               sl->tls.tx_pending || sl->rx_len > 0u))
                return 1;
        }
        if (now != 0u && s_http->last_activity_ms != 0u &&
            (uint32_t)(now - s_http->last_activity_ms) < LAB_KEEP_AWAKE_GRACE_MS)
            return 1;
    }
    if (s_ble.ap_req_pending || s_ap_wait_restart) return 1;
    if (s_enable_ap && s_ble.ble_connected && !s_ble.ap_notified &&
        now != 0u && s_ap_req_ms != 0u &&
        (uint32_t)(now - s_ap_req_ms) < LAB_KEEP_AWAKE_GRACE_MS)
        return 1;
    if (s_enable_lab) {
        if (s_active_op != 0u || s_phase != LAB_PH_IDLE || s_tx_fd_open || s_lut.up_pending)
            return 1;
        if (now != 0u && s_ptp_last_ms != 0u &&
            (uint32_t)(now - s_ptp_last_ms) < LAB_KEEP_AWAKE_GRACE_MS)
            return 1;
    }
    return 0;
}

static void lab_keep_awake_if_transferring(uint32_t now) {
#ifndef S5_HOST_TEST
    if (!lab_is_transfer_active(now)) return;
    typedef int  (*phys_key_gate_fn)(void);
    typedef void (*eco_reset_fn)(void);
    /* Only kick Economy timers in normal running state (phys_key_gate==0);
     * NEVER interferes with physical power switch OFF, low battery, or overheat. */
    if (((phys_key_gate_fn)(uintptr_t)(VA_FW_PHYS_KEY_GATE | 1u))() == 0) {
        ((eco_reset_fn)(uintptr_t)(VA_FW_ECO_TIMER_RESET | 1u))();
        ((eco_reset_fn)(uintptr_t)(VA_FW_ECO_5MIN_RESET  | 1u))();
    }
#else
    (void)now;
#endif
}

/* MT6630 BLE open retry: right after power-up /dev/stpbt sometimes fails to open
 * (S5_BT_ERR_OPEN_STPBT / INIT_HCI) and only a later attempt succeeds. Retry every 3 s, 10 times.
 * Never retried when stock BT is busy or s5netd is absent. */
#define LAB_BLE_RETRY_MS          3000u
#define LAB_BLE_RETRY_MAX         10u
static uint32_t s_ble_retry_ms;
static uint8_t  s_ble_retries;

static void lab_ble_retry_open(uint32_t hw) {
    if (!s_ble.bt_active || !s_api || !s_api->bt_get_status || !s_api->bt_set_enabled) {
        s_ble_retries = 0u;
        return;
    }
    if (hw == 0u) return;
    S5BtStatus st;
    if (s_api->bt_get_status(&st) != 0) return;
    if (st.ready) { s_ble_retries = 0u; return; }
    if (st.last_err != S5_BT_ERR_OPEN_STPBT && st.last_err != S5_BT_ERR_INIT_HCI) return;
    if (s_ble_retries >= LAB_BLE_RETRY_MAX || (hw - s_ble_retry_ms) < LAB_BLE_RETRY_MS) return;
    s_ble_retry_ms = hw;
    s_ble_retries++;
    /* Drop our prior failed bt_refcnt before re-enabling so s5_bt_set_enabled() actually
     * transmits a fresh S5_NET_MSG_BT_CTRL(enable=1) without leaking bt_refcnt!
     * Use S5_BT_FLAG_ASYNC_PWR so uiTSK never sleeps 205 ms under s_lab_state_lock. */
    (void)s_api->bt_set_enabled(0, 0u);
    if (s_api->bt_set_enabled(1, S5_BT_FLAG_FORCE_WMT | S5_BT_FLAG_ASYNC_PWR) == 0) {
        S5BtStatus st2;
        if (s_api->bt_get_status(&st2) == 0 && !st2.enabled)
            s_ble.adv_deferred = 1u;
    }
}

static void lab_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    int gps_work = (s_ble.gps.pending_op != LAB_GPS_OP_NONE ||
                    s_ble.gps.notify_pending != 0u ||
                    s_ble.gps.kv_dirty != 0u ||
                    s_ble.gps.has_fix != 0u);
    int clk_work = lab_clk_has_work(&s_ble.clk);
    if ((!s_enable_lab && !s_enable_ap && !s_ble.bt_active && !s_ble_wake.pending && !gps_work && !clk_work) || s_deinited) return;

    uint32_t hw = lab_now_ms();

    /* Apply pending Auto Clock Sync & Geotagging OUTSIDE s_lab_state_lock (RTC driver uses
     * inter-core hw spinlock #17 and GPS apply triggers OSD redraw; sole uiTSK consumer avoids
     * blocking usbTSK/key task and guarantees single-writer hardware updates). */
    if (clk_work) {
        uint32_t clk_did = lab_clk_service_pending_on_ui(&s_ble.clk, hw);
        if (clk_did != 0u) {
            S5_API_LOG(s_api, "[lab] CLK sync OK\n");
            if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
                s_api->ui_invalidate();
        }
    }
    if (lab_gps_service_pending_on_ui(&s_ble.gps, hw)) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
            s_api->ui_invalidate();
    }

    /* Non-blocking bounded trylock so uiTSK never stalls behind a USB-C PTP transfer */
    if (!lab_state_trylock(32u)) return;
    /* BLE GPS_ACTION_NOTIFICATION & TIME_ACTION_NOTIFICATION queues */
    if (s_ble.ble_connected) {
        uint8_t ntf = 0u;
        uint32_t gfl = lab_gps_lock(&s_ble.gps);
        if (s_ble.gps.reconnect_armed && s_ble.gps.enabled && lab_ble_gps_cccd_enabled(&s_ble)) {
            s_ble.gps.reconnect_armed = 0u;
            s_ble.gps.notify_pending  = 1u;
        }
        if (s_ble.gps.notify_pending != 0u) {
            ntf = s_ble.gps.notify_pending;
            s_ble.gps.notify_pending = 0u;
        }
        lab_gps_unlock(&s_ble.gps, gfl);
        if (ntf != 0u)
            (void)lab_ble_notify_gps(&s_ble, ntf);
    }
    /* Always drain clk.notify_pending (even if BLE disconnected mid-RTC-write) so idle
     * early-exit never latches and a future reconnect never receives a stale ack. */
    {
        uint8_t clk_ntf = 0u, clk_en = 0u;
        uint32_t cfl = lab_clk_lock(&s_ble.clk);
        if (s_ble.clk.notify_pending != 0u) {
            clk_ntf = 1u;
            clk_en  = s_ble.clk.enabled;
            s_ble.clk.notify_pending = 0u;
        }
        lab_clk_unlock(&s_ble.clk, cfl);
        if (clk_ntf != 0u && clk_en != 0u && s_ble.ble_connected)
            (void)lab_ble_notify_time(&s_ble);
    }

    /* Fire delayed 0xC222(j10=1) promptly once ~450 ms elapses after 0x9918(1) */
    if (s_c222_armed && hw != 0u && (int32_t)(hw - s_c222_fire_ms) >= 0) {
        s_c222_armed = 0u;
        lab_send_intr_event(LAB_PTP_EV_CAM_MODE, s_c222_j10, 0u, 0u);
    }

    /* Route C: phone wrote BLE SET_WIFI_FREQUENCY_BAND -> sync s_ap_5g, persist KV, and restart AP if active */
    if (s_ble.wifi_band_dirty) {
        s_ble.wifi_band_dirty = 0u;
        s_ap_5g = s_ble.wifi_5g_en ? 1 : 0;
        s_ble.ap_notified = 0u;
        if (s_api && s_api->ui_mark_cfg_dirty)
            s_api->ui_mark_cfg_dirty();
        if (s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) {
            (void)s_api->kv_set_i32(s_kv, "_ui.7", s_ap_5g);
            if (s_api->kv_flush) (void)s_api->kv_flush();
        }
        if (s_enable_ap) {
            if (lab_apply_ap(1) != 0) s_enable_ap = 0;
        }
        if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
            s_api->ui_invalidate();
    } else {
        s_ble.wifi_5g_en = s_ap_5g ? 1u : 0u;
    }

    /* Route C: phone wrote BLE ACTION_MODE -> immediately spin up ap0 + HTTPS :443
     * (also restart AP if active WPA2/WPA3 mode differs from peer's auto-detected requirement). */
    if (s_ble.ap_req_pending) {
        s_ble.ap_req_pending = 0u;
        uint8_t want_wpa2 = (s_ble.wpa2_requested || lab_ble_is_apple_name(s_ble.paired_phone)) ? 1u : 0u;
        if (!s_enable_ap || want_wpa2 != s_ap_active_wpa2) {
            if (lab_apply_ap(1) == 0) {
                s_enable_ap = 1;
            } else {
                s_enable_ap = 0;
            }
            if (s_api && s_api->ui_is_open && s_api->ui_is_open())
                s_api->ui_invalidate();
        } else if (!s_http) {
            s_http = lab_http_start(s_api, &s_gal, &s_lut);
        }
    }

    /* Flush deferred BLE ADV_RAW as soon as async MT6630 stage 2 has pushed BT_CTRL(1) */
    if (s_ble.bt_active && s_ble.adv_deferred && s_api && s_api->bt_get_status) {
        S5BtStatus bst;
        if (s_api->bt_get_status(&bst) == 0 && bst.enabled) {
            s_ble.adv_deferred = 0u;
            lab_ble_start_adv(&s_ble, s_ble.adv_pairing);
        }
    }

    if (hw != 0u && (hw - s_hb_last_ms) < 500u) {
        lab_state_unlock();
        return;
    }
    s_hb_last_ms = hw;

    lab_keep_awake_if_transferring(hw);
    lab_persist_pair_if_dirty();
    /* Update in-RAM KV "en_gps" (pure RAM <10 us, never calls blocking SD kv_flush inside
     * s5_sched <=4 ms budget / s_lab_state_lock; Core auto-flushes on UI close & power-off). */
    {
        uint8_t save_gps = 0u, en_snap = 0u;
        uint32_t gfl = lab_gps_lock(&s_ble.gps);
        if (s_ble.gps.kv_dirty) {
            s_ble.gps.kv_dirty = 0u;
            save_gps = 1u;
            en_snap  = s_ble.gps.enabled;
        }
        lab_gps_unlock(&s_ble.gps, gfl);
        if (save_gps) {
            if (s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32)
                (void)s_api->kv_set_i32(s_kv, "en_gps", en_snap ? 1 : 0);
            if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
                s_api->ui_invalidate();
        }
    }
    /* GPS 150 s BLE refresh nudge & 180 s stale-fix expiry watchdog (locked + signed delta) */
    {
        uint8_t do_expire = 0u, do_refresh = 0u;
        uint32_t now_wd = lab_now_ms();
        uint32_t gfl = lab_gps_lock(&s_ble.gps);
        if (s_ble.gps.has_fix && s_ble.gps.has_rx_ts &&
            s_ble.gps.pending_op != LAB_GPS_OP_APPLY && now_wd != 0u) {
            int32_t delta = (int32_t)(now_wd - s_ble.gps.last_rx_ms);
            if (delta >= (int32_t)LAB_GPS_STALE_MS) {
                s_ble.gps.pending_op   = LAB_GPS_OP_CLEAR;
                s_ble.gps.source       = LAB_GPS_SRC_NONE;
                s_ble.gps.refresh_sent = 0u;
                do_expire = 1u;
            } else if (delta >= (int32_t)LAB_GPS_REFRESH_MS && !s_ble.gps.refresh_sent) {
                s_ble.gps.refresh_sent = 1u;
                if (s_ble.gps.source == LAB_GPS_SRC_BLE && s_ble.ble_connected)
                    do_refresh = 1u;
            }
        }
        lab_gps_unlock(&s_ble.gps, gfl);
        if (do_expire) {
            (void)lab_gps_service_pending_on_ui(&s_ble.gps, now_wd);
            S5_API_LOG(s_api, "[lab] GPS stale -> clear\n");
            if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
                s_api->ui_invalidate();
        } else if (do_refresh) {
            (void)lab_ble_notify_gps(&s_ble, 0x03u);
        }
    }
    /* Deferred Auto-Sleep wake BLE restore (strictly non-blocking <= 1 ms on uiTSK:
     * 0 dly_tsk via S5_NET_ENABLE_ASYNC + S5_BT_FLAG_ASYNC_PWR, 0 VFS probe via S5LB cached sd2).
     * Never fires once shutdown/sleep has started (between core_pre_power_off_flush and dram_sleep). */
    if (s_ble_wake.pending) {
        uint32_t poff_rsn = lab_read_poff_reason();
        uint32_t pwr_sw   = lab_read_phys_pwr_sw();
        int key_gate_shut = 0;
#ifndef S5_HOST_TEST
        typedef int (*phys_key_gate_fn)(void);
        key_gate_shut = (((phys_key_gate_fn)(uintptr_t)(VA_FW_PHYS_KEY_GATE | 1u))() != 0) ? 1 : 0;
#endif
        if (s_ble.bt_active) {
            s_ble_manual = 1u;
            lab_ble_wake_reset(&s_ble_wake);
        } else if (poff_rsn != 0u || (pwr_sw & LAB_PHYS_PWR_SW_ON_BIT) == 0u || key_gate_shut) {
            /* Shutdown/sleep already in progress: stay silent and let lab_restore_all handle S5LB */
        } else if (lab_ble_wake_due(&s_ble_wake, hw)) {
            if (lab_stock_radio_busy()) {
                lab_ble_wake_reset(&s_ble_wake);
                S5_API_LOG(s_api, "[lab] BLE wake skipped (stock BT/WiFi)\n");
            } else {
                s_ble.wifi_5g_en  = s_ap_5g ? 1u : 0u;
                uint8_t pair_mode = s_ble.has_paired_uuid ? 0u : 1u;
                int wrc = lab_ble_set_active_ex(&s_ble, 1, pair_mode, 1);
                if (wrc == 0) {
                    s_ble_manual = 1u;
                    lab_ble_wake_reset(&s_ble_wake);
                    S5_API_LOG(s_api, "[lab] BLE wake restored\n");
                } else if (wrc == S5_NET_ERR_NO_DAEMON) {
                    lab_ble_wake_reset(&s_ble_wake);
                    lab_ble_sleep_clear(s_api);
                    S5_API_LOG(s_api, "[lab] BLE wake skipped (no daemon)\n");
                } else if (lab_ble_wake_on_fail(&s_ble_wake, hw)) {
                    S5_API_LOG(s_api, "[lab] BLE wake gave up\n");
                }
            }
            if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
                s_api->ui_invalidate();
        }
    }
    lab_ble_retry_open(hw);
    if (s_enable_lab)
        lab_ensure_hooks();

    /* Notify BLE peer once standalone ap0 (192.168.54.1) is ready & refresh UI if open */
    if (s_api && s_api->net_get_status) {
        S5NetStatus nst;
        int nrc = s_api->net_get_status(&nst);
        if (nrc == S5_NET_ERR_NO_DAEMON) {
            /* Plain DEVKIT_BASE auto-fuse tripped: cleanly roll back wireless toggles */
            if (s_enable_ap || s_ap_net_held || s_ble.bt_active || s_ble.net_held || s_ble_wake.pending) {
                lab_http_stop(&s_http);
                s_enable_ap       = 0;
                s_ap_net_held     = 0u;
                s_ap_wait_restart = 0u;
                s_ble_manual      = 0u;
                lab_ble_wake_reset(&s_ble_wake);
                lab_ble_sleep_clear(s_api);
                s_ble.bt_active        = 0u;
                s_ble.adv_deferred     = 0u;
                s_ble.ra_step          = 0u;
                s_ble.net_held         = 0u;
                s_ble.ble_connected    = 0u;
                s_ble.ap_notified      = 0u;
                s_ble.gatt.connected   = 0u;
                s_ble.gatt.conn_handle = 0xFFFFu;
                lab_gps_stage_clear(&s_ble.gps, LAB_GPS_SRC_BLE);
                (void)lab_gps_service_pending_on_ui(&s_ble.gps, hw);
                {
                    uint32_t cfl = lab_clk_lock(&s_ble.clk);
                    s_ble.clk.notify_pending = 0u;
                    lab_clk_unlock(&s_ble.clk, cfl);
                }
                if (s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
                    s_api->ui_invalidate();
            }
        } else if (nrc == 0) {
            static uint8_t s_prev_wifi_up = 0xFFu;
            if (nst.wifi_up != s_prev_wifi_up) {
                s_prev_wifi_up = nst.wifi_up;
                if (s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_invalidate)
                    s_api->ui_invalidate();
            }
            if (s_enable_ap && s_ble.ble_connected && !s_ble.ap_notified && nst.wifi_up) {
                int ap_ready = 1;
#ifndef S5_HOST_TEST
                const volatile S5NetShmHdr *sh = (const volatile S5NetShmHdr *)(uintptr_t)S5_NET_SHM_PHYS_ADDR;
                if (sh->magic == S5_NET_SHM_MAGIC) {
                    uint8_t ast  = sh->ap_state;
                    uint8_t asec = sh->ap_sec;
                    uint8_t abnd = sh->ap_band;
                    if (s_ap_wait_restart) {
                        int sec_ok  = s_ap_active_wpa2 ? (asec == 1u) : (asec >= 2u);
                        int band_ok = (abnd == (s_ap_5g ? 5u : 2u));
                        if (ast != 2u || (sec_ok && band_ok) ||
                            (hw != 0u && (hw - s_ap_req_ms) >= 3500u)) {
                            s_ap_wait_restart = 0u;
                        }
                    }
                    if (s_ap_wait_restart || ast == 1u || ast == 3u) ap_ready = 0;
                }
#endif
                if (ap_ready)
                    lab_ble_notify_ap_ready(&s_ble);
            }
        }
    }
    lab_state_unlock();
}

/* ============================================================================
 * Teardown (Hot-Unload deinit + Warm-Reboot dram_sleep)
 * ============================================================================ */

static int lab_apply_ap_ex(int enable, int preserve_ble) {
    if (!s_api || !s_api->net_wifi_ctrl) return -1;
    if (enable) {
        int had_ble = s_ble.bt_active ? 1 : 0;
        if (!s_ap_net_held && s_api->net_set_enabled) {
            int nrc = s_api->net_set_enabled(1);
            if (nrc != S5_NET_OK)
                return (nrc == S5_NET_ERR_NO_DAEMON) ? S5_NET_ERR_NO_DAEMON : -1;
            s_ap_net_held = 1u;
        }
        S5NetWifiCtrlReq req;
        s5_gatt_memset(&req, 0u, (uint32_t)sizeof(req));
        req.mode    = S5_NET_WIFI_MODE_AP;
        req.channel = s_ap_5g ? 36u : 6u;
        uint8_t want_wpa2 = (s_ble.wpa2_requested || lab_ble_is_apple_name(s_ble.paired_phone)) ? 1u : 0u;
        if (want_wpa2) req.flags |= S5_NET_WIFI_F_WPA2_ONLY;
        s_ap_wait_restart = s_enable_ap ? 1u : 0u;
        s_ap_req_ms       = lab_now_ms();
        s_ap_active_wpa2  = want_wpa2;
        req.ipv4_be = 0x0136A8C0u; /* 192.168.54.1 */
        lab_copy_str(req.ssid, sizeof(req.ssid), s_ble.wifi_ssid, 15u);
        lab_copy_str(req.psk,  sizeof(req.psk),  s_ble.wifi_psk, 11u);
        s_ble.wifi_5g_en  = s_ap_5g ? 1u : 0u;
        s_ble.ap_notified = 0u;
        int wrc = s_api->net_wifi_ctrl(&req);
        if (wrc != S5_NET_OK) {
            (void)lab_apply_ap_ex(0, had_ble || lab_ble_keep_wanted());
            return (wrc == S5_NET_ERR_BUSY) ? -4 : -2;
        }
        if (!s_http) {
            s_http = lab_http_start(s_api, &s_gal, &s_lut);
            if (!s_http) {
                (void)lab_apply_ap_ex(0, had_ble || lab_ble_keep_wanted());
                return -3;
            }
        }
        if (!s_ble.bt_active) {
            s_ble.sd2_present = (uint8_t)lab_probe_sd_present('B');
            if (lab_ble_set_active(&s_ble, 1, s_ble.has_paired_uuid ? 0u : 1u) == 0 && s_ble_wake.pending) {
                s_ble_manual = 1u;
                lab_ble_wake_reset(&s_ble_wake);
            }
        }
        return 0;
    } else {
        lab_http_stop(&s_http);
        s_ble.ap_notified = 0u;
        if (s_api->net_is_enabled && s_api->net_is_enabled()) {
            S5NetWifiCtrlReq req;
            s5_gatt_memset(&req, 0u, (uint32_t)sizeof(req));
            req.mode = S5_NET_WIFI_MODE_STOP;
            (void)s_api->net_wifi_ctrl(&req);
        }
        /* Only tear down BLE if caller did not ask to preserve a pre-existing/manual BLE session */
        if (!preserve_ble) {
            s_ble_manual = 0u;
            (void)lab_ble_set_active(&s_ble, 0, 0u);
        }
        if (s_ap_net_held && s_api->net_set_enabled) {
            s_ap_net_held = 0u;
            (void)s_api->net_set_enabled(0);
        }
        return 0;
    }
}

static int lab_apply_ap(int enable) {
    return lab_apply_ap_ex(enable, lab_ble_keep_wanted());
}

static void lab_restore_all(int is_poweroff, int remove_owned) {
    /* Persist BLE wake-restore flag ONLY across Auto-Sleep (reason 0x0008/0x0002/0x0402 & phys switch ON)
     * when the user had BLE enabled; clear unconditionally on physical Power Switch OFF,
     * fault/low-battery shutdown, or hot-unload / cold-reboot. */
    uint8_t keep_ble = (uint8_t)lab_ble_keep_wanted();
    if (is_poweroff) {
        uint32_t rsn = lab_read_poff_reason();
        uint32_t sw  = lab_read_phys_pwr_sw();
        int saved = lab_ble_sleep_on_poweroff(s_api, keep_ble, s_ble.sd2_present, rsn, sw);
        if (keep_ble && S5_API_LOG_ENABLED(s_api) && s_api->log_str) {
            static const char k_hx[] = "0123456789ABCDEF";
            char msg[44];
            msg[0]='['; msg[1]='l'; msg[2]='a'; msg[3]='b'; msg[4]=']'; msg[5]=' ';
            msg[6]='p'; msg[7]='o'; msg[8]='f'; msg[9]='f'; msg[10]=' ';
            msg[11]='r'; msg[12]='=';
            msg[13]=k_hx[(rsn >> 12) & 15u]; msg[14]=k_hx[(rsn >> 8) & 15u];
            msg[15]=k_hx[(rsn >> 4) & 15u];  msg[16]=k_hx[rsn & 15u];
            msg[17]=' '; msg[18]='s'; msg[19]='='; msg[20]=k_hx[sw & 1u];
            msg[21]=' '; msg[22]=saved ? 'S' : 'C'; msg[23]='\n'; msg[24]='\0';
            s_api->log_str(msg);
        }
    } else {
        lab_ble_sleep_clear(s_api);
    }
    s_ble_manual    = 0u;
    lab_ble_wake_reset(&s_ble_wake);
    s_c222_armed    = 0u;
    s_ev_deferred   = 0u;
    s_ptp_last_ms   = 0u;
    s_ble_retries   = 0u;
    s_ble_retry_ms  = 0u;
    if (!is_poweroff) {
        lab_close_tx_stream();
        lab_lut_cancel_upload(&s_lut);
    } else {
        /* dram_sleep runs after SD unmount: drop FD bookkeeping without touching VFS */
        s_tx_fd_open    = 0u;
        s_tx_direct_dma = 0u;
        s_tx_buf_pos    = 0u;
        s_tx_buf_len    = 0u;
        s_tx_file_rem   = 0u;
        s_lut.up_pending = 0u;
        s_lut.up_fd_open = 0u;
    }
    lab_http_stop_ex(&s_http, is_poweroff ? 0 : 1);
    if (is_poweroff)
        lab_gal_reset_poweroff(&s_gal);
    else
        lab_gal_free(&s_gal);
    if (s_enable_ap || s_ap_net_held) {
        if (!is_poweroff)
            (void)lab_apply_ap(0);
        s_enable_ap   = 0;
        s_ap_net_held = 0u;
    }
    if (!is_poweroff) {
        lab_clk_clear_pending(&s_ble.clk);
        lab_gps_clear_now_on_unload(&s_ble.gps);
        (void)lab_ble_set_active(&s_ble, 0, 0u);
    } else {
        lab_clk_clear_poweroff(&s_ble.clk);
        if (s_ble.gps.fw_dirty || s_ble.gps.has_fix || s_ble.gps.pending_op != LAB_GPS_OP_NONE)
            lab_gps_fw_clear_poweroff();
        s_ble.gps.has_fix    = 0u;
        s_ble.gps.fw_dirty   = 0u;
        s_ble.gps.has_rx_ts  = 0u;
        s_ble.gps.pending_op = LAB_GPS_OP_NONE;
        s_ble.bt_active      = 0u;
        s_ble.adv_deferred   = 0u;
        s_ble.net_held       = 0u;
    }
    lab_apply_model_spoof(0);
    if (remove_owned && s_api && s_api->sched_del_timer && s_hb_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s_api->sched_del_timer(s_hb_timer);
    }
    s_hb_timer = S5_SCHED_INVALID_HANDLE;
    if (remove_owned && s_api && s_api->hook_remove) {
        if (s_hk_usb_out   != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_usb_out);   }
        if (s_hk_usb_evt   != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_usb_evt);   }
        if (s_hk_ptp       != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_ptp);       }
        if (s_hk_pid_b     != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_pid_b);     }
        if (s_hk_pid_a     != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_pid_a);     }
    }
    s_hk_usb_out     = S5_HOOK_INVALID_ID;
    s_hk_usb_evt     = S5_HOOK_INVALID_ID;
    s_hk_ptp         = S5_HOOK_INVALID_ID;
    s_hk_pid_b       = S5_HOOK_INVALID_ID;
    s_hk_pid_a       = S5_HOOK_INVALID_ID;
    s_next_usb_out   = 0;
    s_next_usb_evt   = 0;
    s_next_ptp       = 0;
    s_next_pid_a     = 0;
    s_next_pid_b     = 0;
}

static void lab_deinit(int is_poweroff, int remove_owned) {
    if (s_deinited) return;
    s_deinited = 1u;
    /* NOTE: Core invokes s5_plugin_deinit_all() -> lab_deinit() on both hot-unload
     * and power-off dram_sleep (after SD FS unmount). NEVER flush KV / write SD here;
     * pairing state is already persisted every 500 ms from lab_timer_cb(). */
    lab_restore_all(is_poweroff, remove_owned);
}

/* ============================================================================
 * Luminol UI Tab ("LUMIX Lab")
 * ============================================================================ */

static void lab_append_str(char *dst, uint32_t *p, uint32_t cap, const char *s) {
    while (s && *s && *p + 1u < cap) dst[(*p)++] = *s++;
    if (*p < cap) dst[*p] = '\0';
}

static void lab_append_u32(char *dst, uint32_t *p, uint32_t cap, uint32_t v) {
    char t[12]; uint32_t n = 0u;
    if (v == 0u) { if (*p + 1u < cap) { dst[(*p)++] = '0'; dst[*p] = '\0'; } return; }
    while (v > 0u && n < sizeof(t)) { t[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0u && *p + 1u < cap) dst[(*p)++] = t[--n];
    if (*p < cap) dst[*p] = '\0';
}

static int32_t lab_get_i32(void *ctx) {
    return ctx ? *(int32_t *)ctx : 0;
}

static int32_t lab_get_ble(void *ctx) {
    (void)ctx;
    return (s_ble.bt_active || s_ble_wake.pending) ? 1 : 0;
}

static void lab_show_need_net_dialog(void) {
    if (!s_api) return;
    if (s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_show_dialog) {
        S5UiDialogSpec dlg = {
            .title       = "lab.dlg_net_title",
            .message     = "lab.dlg_net_msg",
            .btn_left    = "lab.btn_ok",
            .btn_right   = 0,
            .default_btn = 0u,
            .ctx         = 0,
            .on_result   = 0,
        };
        (void)s_api->ui_show_dialog(&dlg);
    } else if (s_api->ui_toast) {
        s_api->ui_toast("lab.toast_need_net", 2200u);
    }
}

static void lab_set_enable(void *ctx, int32_t new_val) {
    (void)ctx;
    int en_val = new_val ? 1 : 0;
    s_enable_lab = en_val;
    lab_ensure_hooks();
    int from_ui = (s_api && s_api->ui_is_open && s_api->ui_is_open()) ? 1 : 0;
    if (from_ui && s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) {
        (void)s_api->kv_set_i32(s_kv, "en_lab", en_val);
        if (s_api->kv_flush) (void)s_api->kv_flush();
    }
    int ble_warn = 0;
    lab_state_lock_task();
    if (s_enable_lab) {
        /* Only open /dev/stpbt on interactive UI toggle (never silently on boot
         * during S5_DEVKIT.CFG restore, which collides with stock ./mtkbt!). */
        if (from_ui && !s_ble.has_paired_uuid && !s_ble.bt_active) {
            s_ble.sd2_present = (uint8_t)lab_probe_sd_present('B');
            int brc = lab_ble_set_active(&s_ble, 1, 1u);
            if (brc == 0 && s_ble_wake.pending) {
                s_ble_manual = 1u;
                lab_ble_wake_reset(&s_ble_wake);
            } else if (brc == S5_NET_ERR_NO_DAEMON) {
                ble_warn = 2;
            } else if (brc != 0) {
                ble_warn = 1;
            }
        }
    } else {
        /* Cleanly abort any in-flight USB-C file stream / LUT upload / deferred events */
        s_c222_armed  = 0u;
        s_ev_deferred = 0u;
        s_phase       = LAB_PH_IDLE;
        s_active_op   = 0u;
        lab_close_tx_stream();
        lab_lut_cancel_upload(&s_lut);
        lab_gps_stage_clear(&s_ble.gps, LAB_GPS_SRC_USB);
        lab_clk_clear_ptp(&s_ble.clk, 1);
        if (!s_enable_ap && !lab_ble_keep_wanted())
            (void)lab_ble_set_active(&s_ble, 0, 0u);
    }
    lab_state_unlock();
    if (from_ui) {
        s_api->ui_invalidate();
        if (ble_warn == 2)
            s_api->ui_toast("lab.toast_usbc_need_net", 2200u);
        else if (ble_warn == 1)
            s_api->ui_toast("lab.toast_usbc_ble_fail", 1800u);
        else
            s_api->ui_toast(s_enable_lab ? "lab.toast_lab_on" : "lab.toast_lab_off", 1600u);
    }
}

static void lab_set_ble(void *ctx, int32_t new_val) {
    (void)ctx;
    int want = new_val ? 1 : 0;
    s_ble_retries = 0u;
    int from_ui = (s_api && s_api->ui_is_open && s_api->ui_is_open()) ? 1 : 0;
    if (want) {
        uint8_t pair_mode = 0u;
        int rc = 0;
        lab_state_lock_task();
        lab_ble_wake_reset(&s_ble_wake);
        s_ble.sd2_present = (uint8_t)lab_probe_sd_present('B');
        s_ble.wifi_5g_en  = s_ap_5g ? 1u : 0u;
        pair_mode = s_ble.has_paired_uuid ? 0u : 1u;
        rc = lab_ble_set_active(&s_ble, 1, pair_mode);
        if (rc == 0) s_ble_manual = 1u;
        lab_state_unlock();
        if (from_ui) {
            s_api->ui_invalidate();
            if (rc == S5_NET_ERR_NO_DAEMON) {
                lab_show_need_net_dialog();
            } else if (rc != 0) {
                s_api->ui_toast((rc == S5_NET_ERR_BUSY)
                    ? "lab.toast_off_stock_wfbt"
                    : "lab.toast_ble_fail_net", 1800u);
            } else if (pair_mode) {
                s_api->ui_toast("lab.toast_ble_pair_on", 1800u);
            } else {
                s_api->ui_toast("lab.toast_ble_reconn_on", 1800u);
            }
        }
    } else {
        lab_state_lock_task();
        lab_ble_wake_reset(&s_ble_wake);
        s_ble_manual = 0u;
        lab_ble_sleep_clear(s_api);
        (void)lab_ble_set_active(&s_ble, 0, 0u);
        lab_state_unlock();
        if (from_ui) {
            s_api->ui_invalidate();
            s_api->ui_toast("lab.toast_ble_off", 1400u);
        }
    }
}

static void lab_set_ap(void *ctx, int32_t new_val) {
    (void)ctx;
    int want = new_val ? 1 : 0;
    lab_state_lock_task();
    int rc = lab_apply_ap(want);
    if (want && rc != 0) {
        s_enable_ap = 0;
        lab_state_unlock();
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            s_api->ui_invalidate();
            if (rc == S5_NET_ERR_NO_DAEMON)
                lab_show_need_net_dialog();
            else
                s_api->ui_toast((rc == -4)
                    ? "lab.toast_off_stock_wfbt"
                    : "lab.toast_ap_fail_net", 1800u);
        }
        return;
    }
    s_enable_ap = want;
    char ssid_snap[16];
    lab_copy_str(ssid_snap, sizeof(ssid_snap), s_ble.wifi_ssid, 15u);
    int is_5g = s_ap_5g;
    lab_state_unlock();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (want) {
            char msg[48];
            uint32_t mp = 0u;
            msg[0] = '\0';
            lab_append_str(msg, &mp, sizeof(msg),
                S5_API_TR(s_api, is_5g ? "lab.ap_5g_pfx" : "lab.ap_24g_pfx"));
            lab_append_str(msg, &mp, sizeof(msg), ssid_snap);
            s_api->ui_toast(msg, 1800u);
        } else {
            s_api->ui_toast("lab.toast_ap_off", 1800u);
        }
    }
}

static void lab_fmt_wifi_creds(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!buf || cap < 8u) return;
    uint32_t p = 0u;
    buf[0] = '\0';
    lab_append_str(buf, &p, cap, s_ble.wifi_ssid);
    lab_append_str(buf, &p, cap, " / ");
    lab_append_str(buf, &p, cap, s_ble.wifi_psk);
}

static void lab_set_ap_5g(void *ctx, int32_t new_val) {
    (void)ctx;
    int want_5g = new_val ? 1 : 0;
    int ap_ok = 1;
    lab_state_lock_task();
    s_ap_5g = want_5g;
    s_ble.wifi_5g_en = s_ap_5g ? 1u : 0u;
    if (s_enable_ap && lab_apply_ap(1) != 0) {
        s_enable_ap = 0;
        ap_ok = 0;
    }
    lab_state_unlock();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (!ap_ok)
            s_api->ui_toast("lab.toast_band_fail", 1800u);
        else
            s_api->ui_toast(want_5g ? "lab.toast_band_5g" : "lab.toast_band_24g", 1600u);
    }
}

static void lab_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!buf || cap < 8u) return;
    /* Pure read-only UI render callback (runs on high-priority OSD task):
     * NEVER call lab_persist_pair_if_dirty() / kv_flush() or hook patchers here,
     * otherwise spinlock contention with uiTSK's SD write deadlocks the camera! */
    uint32_t p = 0u;
    buf[0] = '\0';
    if (!s_enable_lab && !s_enable_ap && !s_ble.bt_active && !s_ble_wake.pending) {
        S5NetStatus nst;
        if (s_api && s_api->net_get_status && s_api->net_get_status(&nst) == S5_NET_ERR_NO_DAEMON) {
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_usbc_only"));
            return;
        }
        if (s_ble.paired_phone[0]) {
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_idle_pfx"));
            lab_append_str(buf, &p, cap, s_ble.paired_phone);
        } else {
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_off"));
        }
        return;
    }
    if (s_enable_lab)
        lab_append_str(buf, &p, cap, "USB-C");
    if (s_enable_ap) {
        S5NetStatus nst;
        int got_net = (s_api && s_api->net_get_status && s_api->net_get_status(&nst) == 0);
        uint8_t ab = 0u, ac = 0u, asec = 0u, ast = 0u;
#ifndef S5_HOST_TEST
        const volatile S5NetShmHdr *sh = (const volatile S5NetShmHdr *)(uintptr_t)S5_NET_SHM_PHYS_ADDR;
        if (sh->magic == S5_NET_SHM_MAGIC) {
            ab   = sh->ap_band;
            ac   = sh->ap_channel;
            asec = sh->ap_sec;
            ast  = sh->ap_state;
        }
#endif
        if (got_net && !nst.linux_ready) {
            if (p) lab_append_str(buf, &p, cap, " | ");
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_wait_net"));
        } else if (got_net && nst.wifi_up) {
            if (p) lab_append_str(buf, &p, cap, " | ");
            if (ab == 5u || ab == 2u) {
                lab_append_str(buf, &p, cap, (ab == 5u) ? "5G ch" : "2.4G ch");
                lab_append_u32(buf, &p, cap, ac);
                if (asec == 1u)      lab_append_str(buf, &p, cap, " WPA2");
                else if (asec >= 2u) lab_append_str(buf, &p, cap, " WPA3");
            } else {
                lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_ap_ready"));
            }
        } else {
            if (p) lab_append_str(buf, &p, cap, " | ");
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, (ast == 3u) ? "lab.st_ap_fail" : "lab.st_ap_starting"));
        }
        if (s_ble.bt_active) {
            S5BtStatus bst;
            if (s_ble.ble_connected) {
                lab_append_str(buf, &p, cap, " | ");
                lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_ble_conn"));
            } else if (s_api && s_api->bt_get_status && s_api->bt_get_status(&bst) == 0) {
                if (bst.ready && bst.advertising) {
                    lab_append_str(buf, &p, cap, " | ");
                    lab_append_str(buf, &p, cap, S5_API_TR(s_api, s_ble.adv_pairing ? "lab.st_ble_pair" : "lab.st_ble_reconn_s"));
                } else if (bst.last_err == S5_BT_ERR_BUSY) {
                    lab_append_str(buf, &p, cap, " | ");
                    lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_bt_busy"));
                }
            }
        }
    } else if (s_ble.bt_active) {
        S5NetStatus nst;
        int lready = (s_api && s_api->net_get_status && s_api->net_get_status(&nst) == 0 && nst.linux_ready);
        S5BtStatus bst;
        if (!lready) {
            if (p) lab_append_str(buf, &p, cap, " | ");
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_wait_net"));
        } else if (s_ble.ble_connected) {
            if (p) lab_append_str(buf, &p, cap, " | ");
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_ble_conn"));
            if (s_ble.paired_phone[0]) {
                lab_append_str(buf, &p, cap, ":");
                lab_append_str(buf, &p, cap, s_ble.paired_phone);
            }
        } else if (s_api && s_api->bt_get_status && s_api->bt_get_status(&bst) == 0) {
            if (p) lab_append_str(buf, &p, cap, " | ");
            if (bst.ready && bst.advertising) {
                lab_append_str(buf, &p, cap, S5_API_TR(s_api, s_ble.adv_pairing ? "lab.st_ble_pairing" : "lab.st_ble_reconn"));
            } else if (bst.ready) {
                lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_ble_ready"));
            } else if (bst.last_err == S5_BT_ERR_BUSY) {
                lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_off_stock_bt"));
            } else if (bst.last_err != 0) {
                lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_ble_fail"));
            } else {
                lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_bt_starting"));
            }
        } else {
            if (p) lab_append_str(buf, &p, cap, " | ");
            lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_ble_pairing"));
        }
    } else if (s_ble_wake.pending) {
        if (p) lab_append_str(buf, &p, cap, " | ");
        lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_ble_restoring"));
    } else if (s_ble.paired_phone[0]) {
        lab_append_str(buf, &p, cap, p ? " | " : "");
        lab_append_str(buf, &p, cap, s_ble.paired_phone);
    } else {
        if (p) lab_append_str(buf, &p, cap, " | ");
        lab_append_str(buf, &p, cap, S5_API_TR(s_api, "lab.st_unpaired"));
    }
}

static int32_t lab_get_gps(void *ctx) {
    (void)ctx;
    return s_ble.gps.enabled ? 1 : 0;
}

static void lab_set_gps(void *ctx, int32_t new_val) {
    (void)ctx;
    uint8_t want = new_val ? 1u : 0u;
    int from_ui = (s_api && s_api->ui_is_open && s_api->ui_is_open()) ? 1 : 0;
    /* Stage clear/notify for uiTSK single writer (lab_timer_cb): never call 0x066F0D72
     * or s5_gatt_notify directly from the physical key polling task! */
    lab_gps_set_enabled_state(&s_ble.gps, want, s_ble.ble_connected ? 1u : 0u, 0u);
    if (from_ui && s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) {
        (void)s_api->kv_set_i32(s_kv, "en_gps", want ? 1 : 0);
        if (s_api->kv_flush) (void)s_api->kv_flush();
    }
    if (from_ui) {
        s_api->ui_invalidate();
        if (!want) {
            s_api->ui_toast("lab.toast_gps_off", 1400u);
        } else if (s_ble.ble_connected || s_enable_lab) {
            s_api->ui_toast("lab.toast_gps_on_wait", 1600u);
        } else {
            s_api->ui_toast("lab.toast_gps_on_link", 1800u);
        }
    }
}

static void lab_fmt_gps(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    int ready = (s_ble.ble_connected || s_enable_lab) ? 1 : 0;
    lab_gps_fmt_status_tr(&s_ble.gps, lab_now_ms(), ready,
                          S5_API_TR(s_api, "lab.st_gps_off"),
                          S5_API_TR(s_api, "lab.st_gps_wait_fix"),
                          S5_API_TR(s_api, "lab.st_gps_wait_link"),
                          buf, cap);
}

static int32_t lab_get_clk(void *ctx) {
    (void)ctx;
    return s_ble.clk.enabled ? 1 : 0;
}

static void lab_set_clk(void *ctx, int32_t new_val) {
    (void)ctx;
    uint8_t want = new_val ? 1u : 0u;
    int from_ui = (s_api && s_api->ui_is_open && s_api->ui_is_open()) ? 1 : 0;
    uint32_t cfl = lab_clk_lock(&s_ble.clk);
    s_ble.clk.enabled = want;
    if (!want) {
        s_ble.clk.pend_ble_utc   = 0u;
        s_ble.clk.pend_ptp_local = 0u;
        s_ble.clk.pend_ptp_home  = 0u;
        s_ble.clk.notify_pending = 0u;
        s_ble.clk.has_ptp_local  = 0u;
    }
    lab_clk_unlock(&s_ble.clk, cfl);
    if (from_ui && s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) {
        (void)s_api->kv_set_i32(s_kv, "en_clk", want ? 1 : 0);
        if (s_api->kv_flush) (void)s_api->kv_flush();
    }
    if (from_ui) {
        s_api->ui_invalidate();
        s_api->ui_toast(want ? "lab.toast_clk_on" : "lab.toast_clk_off", 1400u);
    }
}

static void lab_do_clear_pair(void) {
    if (s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_del) {
        (void)s_api->kv_del(s_kv, "pair_uuid");
        (void)s_api->kv_del(s_kv, "pair_name");
        if (s_api->kv_flush) (void)s_api->kv_flush();
    }
    lab_state_lock_task();
    s_ble.has_paired_uuid = 0u;
    s_ble.wpa2_requested  = 0u;
    s_ble.step_mask       = 0u;
    s_ble.paired_phone[0] = '\0';
    for (uint32_t i = 0u; i < 16u; ++i) s_ble.paired_uuid[i] = 0u;
    s_has_saved_uuid = 0u;
    s_kv_dirty_pair  = 0u;
    s_saved_phone[0] = '\0';
    for (uint32_t i = 0u; i < 16u; ++i) s_saved_uuid[i] = 0u;
    lab_ble_wake_reset(&s_ble_wake);
    s_ble.sd2_present = (uint8_t)lab_probe_sd_present('B');
    int rc = lab_ble_set_active(&s_ble, 1, 1u);
    if (rc == 0) s_ble_manual = 1u;
    lab_state_unlock();
    if (s_api) {
        s_api->ui_invalidate();
        if (rc == 0)
            s_api->ui_toast("lab.toast_clr_ble_on", 1800u);
        else
            s_api->ui_toast((rc == S5_NET_ERR_BUSY)
                ? "lab.toast_clr_busy"
                : "lab.toast_clr_ble_fail", 1800u);
    }
}

static void lab_clear_pair_dlg_cb(void *ctx, int32_t btn) {
    (void)ctx;
    if (btn == 1) lab_do_clear_pair();
}

static void lab_act_clear_pair(void *ctx) {
    (void)ctx;
    if (s_api && s_api->ui_show_dialog) {
        static const S5UiDialogSpec dlg = {
            .title       = "lab.item_clear_pair",
            .message     = "lab.dlg_clr_msg",
            .btn_left    = "lab.btn_cancel",
            .btn_right   = "lab.btn_clear",
            .default_btn = 0u,
            .ctx         = 0,
            .on_result   = lab_clear_pair_dlg_cb,
        };
        (void)s_api->ui_show_dialog(&dlg);
    } else {
        lab_do_clear_pair();
    }
}

/* ============================================================================
 * Plugin Entry Point
 * ============================================================================ */

static int lab_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api            = api;
    (void)S5_API_REG_TR(api, k_lab_tr);
    s_deinited       = 0u;
    s_kv_dirty_pair  = 0u;
    s_has_saved_uuid = 0u;
    s_saved_phone[0] = '\0';
    for (uint32_t i = 0u; i < 16u; ++i) s_saved_uuid[i] = 0u;
    s_hk_pid_a       = S5_HOOK_INVALID_ID;
    s_hk_pid_b       = S5_HOOK_INVALID_ID;
    s_hk_ptp         = S5_HOOK_INVALID_ID;
    s_hk_usb_evt     = S5_HOOK_INVALID_ID;
    s_hk_usb_out     = S5_HOOK_INVALID_ID;
    s_hb_timer       = S5_SCHED_INVALID_HANDLE;
    s_next_pid_a     = 0;
    s_next_pid_b     = 0;
    s_next_ptp       = 0;
    s_next_usb_evt   = 0;
    s_next_usb_out   = 0;
    s_enable_ap       = 0;
    s_ap_net_held     = 0u;
    s_ap_active_wpa2  = 0u;
    s_ap_wait_restart = 0u;
    s_ap_req_ms       = 0u;
    s_ble_manual      = 0u;
    lab_ble_wake_reset(&s_ble_wake);
    s_hb_last_ms     = 0u;
    s_ptp_last_ms    = 0u;
    s_lab_state_lock = 0u;
    s_fire_c221_next = 0u;
    s_fire_c222_next = 0u;
    s_c222_armed     = 0u;
    s_ev_deferred    = 0u;

    lab_ble_init(&s_ble, api);
    s_ble.sd2_present = 0u; /* Probed lazily when BLE/Wi-Fi starts (avoids boot dir_list("B:\\")) */
    s_ble.wifi_5g_en  = s_ap_5g ? 1u : 0u;
    s_http            = 0;
    s5_gatt_memset(&s_lut, 0u, (uint32_t)sizeof(s_lut));
    s_lut.api = api;
    s5_gatt_memset(&s_gal, 0u, (uint32_t)sizeof(s_gal));
    s_gal.api = api;
    s_gal.scanned_slot = 0xFFu;
    lab_style_init(&s_style);

    /* Load persisted paired phone UUID/name if previously paired */
    if (api->kv_open_self) {
        s_kv = api->kv_open_self();
        if (s_kv != S5_KV_INVALID_HANDLE) {
            uint32_t ulen = 0u;
            if (api->kv_get_blob &&
                api->kv_get_blob(s_kv, "pair_uuid", s_ble.paired_uuid, 16u, &ulen) == 0 &&
                ulen == 16u) {
                s_ble.has_paired_uuid = 1u;
                s5_gatt_memcpy(s_saved_uuid, s_ble.paired_uuid, 16u);
                s_has_saved_uuid = 1u;
            }
            if (api->kv_get_str &&
                api->kv_get_str(s_kv, "pair_name", s_ble.paired_phone, sizeof(s_ble.paired_phone), 0) == 0) {
                lab_copy_str(s_saved_phone, sizeof(s_saved_phone), s_ble.paired_phone, 35u);
            }
            int32_t en_kv = 0;
            if (api->kv_get_i32 && api->kv_get_i32(s_kv, "en_lab", &en_kv) == 0) {
                s_enable_lab = en_kv ? 1 : 0;
            } else if (s_ble.has_paired_uuid) {
                /* Preserve enabled state across hot-push for already-paired cameras */
                s_enable_lab = 1;
            }
            int32_t gps_kv = 0;
            if (api->kv_get_i32 && api->kv_get_i32(s_kv, "en_gps", &gps_kv) == 0) {
                s_ble.gps.enabled = gps_kv ? 1u : 0u;
            }
            int32_t clk_kv = 1;
            if (api->kv_get_i32 && api->kv_get_i32(s_kv, "en_clk", &clk_kv) == 0) {
                s_ble.clk.enabled = clk_kv ? 1u : 0u;
            }
        }
    }

    if (api->sched_add_timer)
        s_hb_timer = api->sched_add_timer(10u, lab_timer_cb, 0);

    lab_ensure_hooks();

    S5UiHandle l1 = api->ui_add_l1_tab("LUMIX Lab", FOURCC_LLAB);
    if (l1 < 0) {
        lab_deinit(0, 1);
        return -10;
    }

    static const S5UiItemSpec items[10] = {
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 1u, .kind = S5_UI_TOGGLE,
            /* Persisted directly via "en_lab" KV (single source of truth; avoids UI_FLAG_PERSIST race) */
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "LUMIX Lab USB-C",
            .ctx = &s_enable_lab, .get_val = lab_get_i32, .set_val = lab_set_enable,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 2u, .kind = S5_UI_TOGGLE,
            /* Live BLE state (never persisted ON when /dev/stpbt is actually OFF!) */
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "lab.item_ble",
            .ctx = 0, .get_val = lab_get_ble, .set_val = lab_set_ble,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 6u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "lab.item_ap",
            .ctx = &s_enable_ap, .get_val = lab_get_i32, .set_val = lab_set_ap,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 7u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "lab.item_ap_5g",
            .ctx = &s_ap_5g, .get_val = lab_get_i32, .set_val = lab_set_ap_5g,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 8u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "lab.item_wifi_creds",
            .format_val = lab_fmt_wifi_creds,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "lab.item_status",
            .format_val = lab_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 9u, .kind = S5_UI_TOGGLE,
            /* Persisted via "en_gps" KV so BLE/USB/UI share one SSOT */
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "lab.item_gps",
            .ctx = 0, .get_val = lab_get_gps, .set_val = lab_set_gps,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 10u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 1000u,
            .label = "lab.item_gps_coord",
            .format_val = lab_fmt_gps,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 11u, .kind = S5_UI_TOGGLE,
            /* Enabled by default (persisted via "en_clk" KV) so LUMIX Lab Auto Clock Sync works out of the box */
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "lab.item_clk",
            .ctx = 0, .get_val = lab_get_clk, .set_val = lab_set_clk,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 5u, .kind = S5_UI_ACTION,
            .label = "lab.item_clear_pair",
            .on_action = lab_act_clear_pair,
        },
    };
    for (uint32_t i = 0u; i < 10u; ++i) {
        if (api->ui_register_item(l1, &items[i]) < 0) {
            lab_deinit(0, 1);
            return -11;
        }
    }

    /* Do NOT auto-open /dev/stpbt synchronously at boot (prevents fighting stock ./mtkbt
     * during boot and triggering Panasonic's ~50s BT watchdog System Error!).
     * Exception: if waking from Auto-Sleep (dram_sleep with reason 0x0008/0x0002/0x0402 & phys switch ON)
     * where the user had manually enabled BLE before sleep, arm deferred uiTSK restore
     * (2 s post-init settle + stock BT/NETMW check) and consume the one-shot DRAM record. */
    uint8_t wake_sd2 = 0u;
    if (lab_ble_sleep_consume_on_boot(api, lab_read_phys_pwr_sw(), &wake_sd2)) {
        s_ble.sd2_present = wake_sd2;
        lab_ble_wake_arm(&s_ble_wake, lab_now_ms());
        S5_API_LOG(api, "[lab] BLE wake restore armed\n");
    }
    if (api->trace_push) api->trace_push('X');
    S5_API_LOG(api, "[lumixlab] init ok (USB-C + BLE + 5GHz AP)\n");
    return 0;
}

static void lab_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    lab_deinit(reason == S5_DEINIT_POWER_OFF ? 1 : 0, 0);
}

static const S5PluginDesc g_lab_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "lumixlab",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = lab_on_register,
    .on_config_ready = 0,
    .on_deinit       = lab_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_lab_desc;
}
