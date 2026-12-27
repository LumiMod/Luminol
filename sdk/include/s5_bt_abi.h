#ifndef S5_BT_ABI_H
#define S5_BT_ABI_H

#include <stdint.h>

/* ============================================================================
 * Lumix DC-S5 (MC801 V2.9) First-Class Cross-CPU Bluetooth Layer ABI (s5_bt)
 *
 * Rides transparently over the existing s5_net 384 KiB shared-memory
 * dual ring (@ 0x87A00000) + ICC Ch2 (/dev/icc2) bridge to CPU3 Linux s5netd,
 * which directly drives MediaTek MT6630 Bluetooth 4.2 (BR/EDR + BLE) via
 * `/dev/stpbt` (mtk_stp_bt.ko, standard HCI H4 packets).
 *
 * First-Class Multi-Plugin Architecture:
 *   - Up to S5_BT_MAX_LISTENERS (4) plugins can simultaneously subscribe to
 *     Bluetooth status, parsed discovery reports (BLE + Classic), and raw HCI
 *     H4 events, and send high-level scan/adv commands OR raw HCI packets.
 *   - Strict Zero-Overhead when disabled: /dev/stpbt is closed (kernel
 *     mtk_stp_bt.ko automatically calls mtk_wcn_wmt_func_off(WMTDRV_TYPE_BT))
 *     and 0% CPU / 0 radio power is consumed until explicitly enabled.
 * ============================================================================ */

#define S5_BT_MAX_LISTENERS       4u
#define S5_BT_MAX_HCI_PKT         264u  /* 1B H4 type + up to 263B HCI cmd/evt/ACL */
#define S5_BT_ADV_NAME_MAX        24u
#define S5_BT_ADV_MFG_MAX         24u
#define S5_BT_REPORT_NAME_MAX     32u
#define S5_BT_REPORT_RAW_MAX      31u

/* s5_bt_set_enabled() flags */
#define S5_BT_FLAG_NONE           0x00u /* Open /dev/stpbt (+ modprobe mtk_stp_bt if needed) */
#define S5_BT_FLAG_FORCE_WMT      0x01u /* Also run /etc/init.d/netdevstart if WMT not up */

/* Peripheral advertising/HCI lease modes (S5_SVC_BT v2 arbitration) */
#define S5_BT_LEASE_NONE          0u    /* No active lease */
#define S5_BT_LEASE_SHARED        1u    /* Shared Luminol BLE Bus (multi-plugin router) */
#define S5_BT_LEASE_EXCLUSIVE     2u    /* Exclusive non-Luminol peripheral (e.g. lumixlab) */
#define S5_BT_LEASE_TAG_MAX       16u

/* s5_bt_scan_start() mode */
#define S5_BT_SCAN_MODE_BLE       0u    /* BLE passive/active LE advertising scan */
#define S5_BT_SCAN_MODE_CLASSIC   1u    /* BR/EDR Classic Bluetooth Inquiry (EIR) */
#define S5_BT_SCAN_MODE_DUAL      2u    /* BLE + Classic Inquiry concurrently */

/* Bluetooth error codes (in S5BtStatus.last_err) */
#define S5_BT_ERR_NONE            0
#define S5_BT_ERR_OPEN_STPBT     (-10)  /* /dev/stpbt open failed (check WMT / stock BT off) */
#define S5_BT_ERR_INIT_HCI       (-11)  /* MT6630 HCI reset/init failed */
#define S5_BT_ERR_BUSY           (-12)  /* /dev/stpbt busy (stock mtkbt running) */
#define S5_BT_ERR_NO_DAEMON      (-13)  /* CPU3 s5netd absent (requires DEVKIT_NET base) */

/* Ring message types (RTOS -> Linux) */
#define S5_NET_MSG_BT_CTRL        0x0020u /* payload: S5BtCtrlReq */
#define S5_NET_MSG_BT_HCI_TX      0x0021u /* payload: raw H4 packet (1..S5_BT_MAX_HCI_PKT) */
#define S5_NET_MSG_BT_SCAN_CFG    0x0022u /* payload: S5BtScanCfg */
/* 0x0023u reserved (superseded by S5_NET_MSG_BT_ADV_RAW) */
#define S5_NET_MSG_BT_ADV_RAW     0x0024u /* payload: S5BtAdvRawCfg (ADV_IND / NONCONN + ScanRsp) */

/* Ring message types (Linux -> RTOS) */
#define S5_NET_MSG_BT_STATUS      0x8020u /* payload: S5BtStatus */
#define S5_NET_MSG_BT_HCI_RX      0x8021u /* payload: raw H4 event/ACL packet */
#define S5_NET_MSG_BT_ADV_EV      0x8022u /* payload: S5BtAdvReport */

/* Wire payloads */
typedef struct {
    uint8_t  enable;     /* 1 = power on & init /dev/stpbt, 0 = close /dev/stpbt */
    uint8_t  flags;      /* S5_BT_FLAG_* */
    uint16_t reserved;
} S5BtCtrlReq;

typedef struct {
    uint8_t  enable;      /* 1 = start discovery, 0 = stop discovery */
    uint8_t  active;      /* 1 = active scan (requests scan response), 0 = passive */
    uint8_t  mode;        /* S5_BT_SCAN_MODE_* */
    uint8_t  filter_dup;  /* 0 = report all, 1 = controller duplicate filter */
    uint16_t interval_ms; /* e.g. 60 ms (clamped to valid BLE range) */
    uint16_t window_ms;   /* e.g. 30 ms */
} S5BtScanCfg;

typedef struct {
    uint8_t  enable;                      /* 1 = start BLE advertising, 0 = stop */
    uint8_t  connectable;                 /* 0 = ADV_NONCONN_IND, 1 = ADV_IND (connectable) */
    uint16_t interval_ms;                 /* e.g. 100..200 ms */
    uint8_t  adv_len;                     /* 0..31 raw AD bytes (Flags/128-bit UUID/MfgData...) */
    uint8_t  scan_rsp_len;                /* 0..31 raw Scan Response bytes (e.g. DeviceName) */
    uint8_t  adv_data[31];
    uint8_t  scan_rsp_data[31];
} S5BtAdvRawCfg;

/* Public Bluetooth status snapshot (returned by api->bt_get_status & S5_BT_EV_STATUS) */
typedef struct {
    uint8_t  enabled;       /* 1 if RTOS requested BT on */
    uint8_t  ready;         /* 1 if CPU3 opened /dev/stpbt & completed HCI init */
    uint8_t  scanning;      /* 1 if BLE/Classic discovery active */
    uint8_t  advertising;   /* 1 if BLE advertising active */
    uint8_t  local_addr[6]; /* Local MT6630 BD_ADDR (MSB first: addr[0]:..:addr[5]) */
    uint8_t  scan_mode;     /* Current S5_BT_SCAN_MODE_* */
    uint8_t  reserved;
    int32_t  last_err;      /* 0 = OK, negative = S5_BT_ERR_* or -errno */
    uint32_t tx_cmds;       /* HCI packets sent to /dev/stpbt */
    uint32_t rx_events;     /* HCI events received from /dev/stpbt */
} S5BtStatus;

/* Parsed discovery report (BLE LE Advertising Report or Classic EIR Inquiry Result) */
typedef struct {
    uint8_t  addr[6];                         /* Peer BD_ADDR (MSB first: addr[0]:..:addr[5]) */
    uint8_t  addr_type;                       /* 0=Public, 1=Random (BLE); 0 for Classic */
    uint8_t  ev_type;                         /* BLE adv event type (0..4) or Classic mode */
    int8_t   rssi;                            /* Signed dBm (e.g. -52; 127 = unavailable) */
    uint8_t  is_classic;                      /* 0 = BLE, 1 = Classic BR/EDR */
    uint8_t  raw_len;                         /* 0..S5_BT_REPORT_RAW_MAX */
    uint8_t  reserved;
    char     name[S5_BT_REPORT_NAME_MAX];     /* NUL-terminated AD/EIR Local Name (if present) */
    uint8_t  raw_data[S5_BT_REPORT_RAW_MAX];  /* Raw AD / EIR payload bytes */
    uint8_t  pad;
} S5BtAdvReport;

/* Event types delivered to plugin s5_bt_event_cb callbacks */
#define S5_BT_EV_STATUS           1u /* data = const S5BtStatus *, len = sizeof(S5BtStatus) */
#define S5_BT_EV_ADV_REPORT       2u /* data = const S5BtAdvReport *, len = sizeof(S5BtAdvReport) */
#define S5_BT_EV_HCI_RX           3u /* data = raw HCI H4 bytes (0x04/0x02...), len = bytes */

typedef void (*s5_bt_event_cb)(void *ctx, uint32_t ev_type, const void *data, uint32_t len);

/* Core runtime API (implemented in sdk/src/s5_net.c) */
int s5_bt_set_enabled(int enable, uint32_t flags);
int s5_bt_get_status(S5BtStatus *out);
int s5_bt_register_cb(s5_bt_event_cb on_event, void *ctx);
int s5_bt_unregister_cb(int32_t handle);
int s5_bt_hci_send(const uint8_t *h4_pkt, uint32_t len);
int s5_bt_scan_start(uint8_t active, uint16_t interval_ms, uint16_t window_ms, uint8_t mode);
int s5_bt_scan_stop(void);
int s5_bt_adv_start(const char *name, const uint8_t *mfg_data, uint8_t mfg_len, uint16_t interval_ms);
int s5_bt_adv_raw(uint8_t connectable, uint16_t interval_ms,
                  const uint8_t *adv_data, uint8_t adv_len,
                  const uint8_t *scan_rsp, uint8_t scan_rsp_len);
int s5_bt_adv_stop(void);
/* S5_SVC_BT v2: Peripheral lease arbitration (PC-first caller ownership) */
int s5_bt_lease_acquire(uint8_t mode, const char *tag);
int s5_bt_lease_release(void);
int s5_bt_lease_get_owner(uint8_t *out_mode, char *out_tag, uint32_t tag_cap);
#ifdef S5_HOST_TEST
void s5_bt_test_set_caller_owner(int32_t owner);
#endif

#endif /* S5_BT_ABI_H */
