#ifndef S5_BLE_BUS_ABI_H
#define S5_BLE_BUS_ABI_H

#include <stdint.h>

/* ============================================================================
 * Luminol Core BLE Router & Dispatch Service ABI (S5_SVC_BLEBUS v1)
 *
 * Hosts the single fixed Luminol BLE GATT peripheral (7C4E0001) inside Core
 * (S5_DK.BIN) so multiple plugins (galios, geotag, future plugins) share one
 * BLE link without fighting over /dev/stpbt, advertising slots, or ATT handles.
 *
 * Wire Compatibility:
 *   - 7C4E0002 (GPS_FIX_WR)   : raw legacy write -> S5_BLE_EP_GPS
 *   - 7C4E0003 (TIME_SYNC_WR) : 6B ['W','F',1,op,fl,seq] -> built-in EP_WIFI
 *                               >=6B ['L','B',1,ep,seq,fl,...] -> muxed EP_id
 *                               other writes (10B) -> S5_BLE_EP_TIME
 *   - 7C4E0004 (CAM_STATUS)   : raw read/notify -> S5_BLE_EP_CAM_STATUS
 *                               ['W','F',...] notify -> EP_WIFI tunnel reply
 *                               ['L','B',1,ep,seq,fl,...] notify -> muxed reply
 *   - 7C4E0005 (WIFI_CTRL)    : native read/write/notify -> built-in EP_WIFI
 *
 * Non-Luminol BLE plugins (e.g. lumixlab) acquire S5_BT_LEASE_EXCLUSIVE on
 * S5_SVC_BT v2; BLE Bus acquires S5_BT_LEASE_SHARED and returns S5_NET_ERR_BUSY
 * cleanly when an exclusive lease is active.
 * ============================================================================ */

#define S5_BLE_BUS_SVC_VER         1u
#define S5_BLE_BUS_MAX_EPS         12u
#define S5_BLE_BUS_MAX_PAYLOAD     176u

/* Static endpoint IDs (0x00..0x01 reserved built-in; 0x02..0x7F plugins) */
#define S5_BLE_EP_SYS              0x00u /* Built-in: capability discovery */
#define S5_BLE_EP_WIFI             0x01u /* Built-in: AP/Wi-Fi remote control */
#define S5_BLE_EP_GPS              0x02u /* geotag: 7C4E0002 GPS fix */
#define S5_BLE_EP_TIME             0x03u /* geotag: 7C4E0003 TimeSync */
#define S5_BLE_EP_CAM_STATUS       0x04u /* geotag: 7C4E0004 CamStatus */
#define S5_BLE_EP_GALLERY          0x05u /* galios: standalone BLE AP trigger / events */
#define S5_BLE_EP_SHUTTER          0x06u /* Reserved: remote shutter */
#define S5_BLE_EP_PRESET           0x07u /* Reserved: preset/LUT sync */

/* Multiplexed frame framing on 7C4E0003 (RX) / 7C4E0004 (TX) */
#define S5_BLE_MUX_M0              ((uint8_t)'L')
#define S5_BLE_MUX_M1              ((uint8_t)'B')
#define S5_BLE_MUX_VER             1u
#define S5_BLE_F_ERR_NO_EP         0x80u /* Reply flag: endpoint not registered */

/* Built-in EP_SYS opcodes */
#define S5_BLE_SYS_OP_GET_CAPS     0x01u

/* s5_ble_bus_send() flags */
#define S5_BLE_SEND_MUX            0x00u /* Wrap in ['L','B',1,ep,seq,flags,...] on 7C4E0004 */
#define S5_BLE_SEND_RAW            0x01u /* Raw notify on legacy char (e.g. EP_CAM_STATUS -> 7C4E0004) */

/* Link lifecycle events delivered to S5BleEpOps.on_link() */
#define S5_BLE_EV_CONNECTED        1u
#define S5_BLE_EV_DISCONNECTED     2u /* arg = HCI disconnect reason */
#define S5_BLE_EV_MTU_CHANGED      3u /* arg = ATT MTU */
#define S5_BLE_EV_CONN_UPDATED     4u /* arg = LE interval (units of 1.25 ms) */
#define S5_BLE_EV_CP_RSP           5u /* arg = L2CAP response (0=accepted, else rejected) */
#define S5_BLE_EV_BUS_STOPPED      6u /* Bus stopped unexpectedly (e.g. s5_net disabled / crash) */

typedef struct {
    void (*on_rx)(void *ctx, uint8_t ep_id, uint8_t seq, uint8_t flags,
                  const uint8_t *data, uint16_t len);
    int  (*on_read)(void *ctx, uint8_t ep_id, uint8_t *out, uint32_t cap);
    void (*on_link)(void *ctx, uint32_t ev, uint32_t arg);
} S5BleEpOps;

typedef struct {
    uint8_t  connected;
    uint8_t  advertising;
    uint8_t  adv_slow;
    uint8_t  low_power;
    uint8_t  bus_active;
    uint8_t  bt_ready;
    uint8_t  lease_busy;       /* 1 if another owner holds S5_BT_LEASE_EXCLUSIVE */
    uint8_t  cp_state;         /* S5_GATT_CP_* */
    uint16_t conn_interval;    /* 1.25 ms units */
    uint16_t conn_latency;
    uint16_t conn_timeout;     /* 10 ms units */
    uint16_t att_mtu;
    int32_t  bt_last_err;
    uint32_t active_ep_count;
    uint32_t conn_count;
    char     dev_name[20];     /* e.g. "Luminol-S5-XXXX" */
    char     lease_tag[16];    /* Tag of current conflicting exclusive owner (when lease_busy=1) */
} S5BleLinkInfo;

typedef struct {
    uint32_t version;          /* S5_BLE_BUS_SVC_VER (1) */
    uint32_t struct_size;      /* sizeof(S5BleBusSvc) */
    int      (*register_ep)(uint8_t ep_id, const S5BleEpOps *ops, void *ctx);
    int      (*unregister_ep)(uint8_t ep_id);
    int      (*set_active)(uint8_t ep_id, int active);
    int      (*send)(uint8_t ep_id, uint8_t seq, uint8_t flags,
                     const uint8_t *data, uint16_t len);
    int      (*get_link_info)(S5BleLinkInfo *out);
    int      (*set_low_power)(int low_power);
    uint32_t (*get_caps)(uint32_t *out_active_mask);
} S5BleBusSvc;

/* Core-internal API */
void     s5_ble_bus_init(void);
void     s5_ble_bus_shutdown(void);
void     s5_ble_bus_shutdown_poweroff(void);
void     s5_ble_bus_release_owner(int32_t owner_slot);
int      s5_ble_bus_is_owner_busy(int32_t owner_slot);

int      s5_ble_bus_register_ep(uint8_t ep_id, const S5BleEpOps *ops, void *ctx);
int      s5_ble_bus_unregister_ep(uint8_t ep_id);
int      s5_ble_bus_set_active(uint8_t ep_id, int active);
int      s5_ble_bus_send(uint8_t ep_id, uint8_t seq, uint8_t flags,
                         const uint8_t *data, uint16_t len);
int      s5_ble_bus_get_link_info(S5BleLinkInfo *out);
int      s5_ble_bus_set_low_power(int low_power);
uint32_t s5_ble_bus_get_caps(uint32_t *out_active_mask);

#ifdef S5_HOST_TEST
void     s5_ble_bus_test_set_caller_owner(int32_t owner);
void     s5_ble_bus_test_tick(uint32_t now_ms);
void     s5_ble_bus_test_inject_hci(const uint8_t *pkt, uint32_t len);
#endif

#endif /* S5_BLE_BUS_ABI_H */
