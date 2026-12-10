#ifndef S5_LAB_BLE_H
#define S5_LAB_BLE_H

/* ============================================================================
 * s5_lab_ble.h — LUMIX Lab v3.1.0 BLE Advertising & 4-Step GATT Pairing Engine
 *
 * Wraps sdk/include/common/s5_ble_gatt.h on top of Luminol's s5_bt HCI bridge.
 * Handles:
 *   - Deterministic 6-byte camera Public BT Address (with non-zero upper 16b
 *     so PTP 0xC221 Long.toHexString never drops leading zeros!)
 *   - Exact 31B ADV_IND (bArr[0]=0x03 pairing / 0x00 normal) + 9B ScanRsp ("DC-S9\x0A\x01")
 *   - 4-step unencrypted USB-C pairing handshake (INITIAL_INFORM, APP_UUID,
 *     APP_INFO, FRIENDLY_NAME) + Route C base info characteristics
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_ble_gatt.h"
#include "s5_lab_ble_codec.h"
#include "s5_lab_cert.h"
#include "s5_lab_gps.h"
#include "s5_lab_clk.h"

/* Characteristic IDs */
#define LAB_CH_INITIAL_INFORM      1u
#define LAB_CH_APP_UUID            2u
#define LAB_CH_APP_INFO            3u
#define LAB_CH_FRIENDLY_NAME       4u
#define LAB_CH_CAM_MODEL_NAME      5u
#define LAB_CH_CAM_FM_VERSION      6u
#define LAB_CH_FUNCTION_LEVEL      7u
#define LAB_CH_SD_CARD_SLOTS       8u
#define LAB_CH_AP_STATE            9u
#define LAB_CH_BLE_CTRL_S         10u
#define LAB_CH_WIFI_SSID          11u
#define LAB_CH_WIFI_PASS          12u
#define LAB_CH_WIFI_BAND          13u
#define LAB_CH_CAM_DEST           14u
#define LAB_CH_CAM_DEST_SUB       15u
#define LAB_CH_CER_FP             16u
#define LAB_CH_CAM_SERIAL         17u
#define LAB_CH_LENS_NAME          18u
#define LAB_CH_LENS_FW            19u
#define LAB_CH_LENS_SERIAL        20u
#define LAB_CH_AUTO_XFER_SET      21u
#define LAB_CH_TIME_INFO          22u
#define LAB_CH_ACTION_MODE        23u
#define LAB_CH_ACTION_MODE_RES    24u
/* Extended write characteristics appended after #24 (preserves existing ATT handles 0x0012..0x0042!)
 * Required because LUMIX Lab H5/j.java calls .setWriteType(1) WITHOUT null checks on these! */
#define LAB_CH_SET_WIFI_BAND      25u
#define LAB_CH_SHUTTER_ACTION     26u /* bd2014d1-be15-4fab-9f47-4d10437f3a89 (SHUTTER_ACTION in H5/d.java) */
#define LAB_CH_AUTO_XFER_START    27u
#define LAB_CH_GPS_INFO           28u
#define LAB_CH_GPS_START_CMD      29u
#define LAB_CH_IMG_XFER_ACT       30u
#define LAB_CH_LIVE_SSID          31u
#define LAB_CH_LIVE_PASS          32u
#define LAB_CH_LIVE_QUALITY       33u
#define LAB_CH_LIVE_URL           34u
#define LAB_CH_LIVE_ACTION        35u
#define LAB_CH_AUTO_XFER_NOTIFY   36u /* 52f8c131-dd62-4e34-9283-3086db261fad (AUTO_TRANSFER_START_NOTIFY) */
#define LAB_CH_GPS_NOTIFY         37u /* 437e6512-321a-4a94-9281-fab1bff49a91 (GPS_ACTION_NOTIFICATION) */
#define LAB_CH_TIME_NOTIFY        40u /* 289270d6-c07d-46de-bf70-70f5120234d1 (TIME_ACTION_NOTIFICATION) */

typedef struct {
    const S5CoreApi *api;
    S5GattServer     gatt;
    int32_t          bt_cb_id;
    uint8_t          bt_active;
    uint8_t          adv_pairing;
    uint8_t          ble_connected;
    uint8_t          step_mask;       /* bit0=Init, bit1=UUID, bit2=AppInfo, bit3=Friendly */
    uint8_t          sd2_present;     /* 1 if B:\ is mounted */
    uint8_t          ap_req_pending;  /* 1 when phone wrote ACTION_MODE (requesting SoftAP) */
    uint8_t          ap_notified;     /* 1 after AP_STATE=0x01 notification sent */
    uint8_t          wpa2_requested;  /* 1 if phone wrote BLE_CTRL_S={0x02} */
    uint8_t          net_held;        /* 1 while BLE holds an s5_net refcount */
    uint8_t          wifi_5g_en;      /* Mirrored from s_ap_5g: 1=5GHz, 0=2.4GHz */
    uint8_t          wifi_band_dirty; /* 1 when phone wrote SET_WIFI_FREQUENCY_BAND */
    uint8_t          auto_xfer_setting; /* 0x01=ON, 0x02=OFF (default 0x02) */
    uint8_t          ra_step;         /* random-address ADV restart step (0 = idle) */
    uint8_t          adv_deferred;    /* 1 while awaiting async MT6630 stage 2 -> BT_CTRL(1) */

    uint8_t          pub_mac[6];      /* MSB-first 6-byte BD_ADDR; pub_mac[2..5] = 4B PublicBTAddr */
    uint8_t          xor_key[4];      /* INITIAL_INFORM 4-byte scramble key */

    /* Deterministic per-body identity derived from eep_adj SHA-256 */
    char             wifi_ssid[16];   /* "LUMIX-S5-XXXX" (13 chars) */
    char             wifi_psk[12];    /* 8 decimal digits (e.g. "48291053") */
    char             cam_serial[12];  /* "MC8259XXXX" (10 chars) */

    uint8_t          has_paired_uuid;
    uint8_t          paired_uuid[16];
    char             paired_phone[36];

    LabGpsState      gps;
    LabClkState      clk;
} LabBleState;

/* LUMIX Lab Primary GATT Service UUID: 1fe71b85-8344-4e6a-bf1a-ac7acdb3f8af (LE) */
static const uint8_t k_lab_gatt_svc_le[16] = {
    0xAFu, 0xF8u, 0xB3u, 0xCDu, 0x7Au, 0xACu, 0x1Au, 0xBFu,
    0x6Au, 0x4Eu, 0x44u, 0x83u, 0x85u, 0x1Bu, 0xE7u, 0x1Fu
};

#define LAB_GATT_NUM_CHARS        44u

_Static_assert(S5_GATT_MAX_CHARS >= LAB_GATT_NUM_CHARS, "raise S5_GATT_MAX_CHARS");

static const S5GattCharDef k_lab_gatt_chars[LAB_GATT_NUM_CHARS] = {
    /* 1: INITIAL_INFORM 239c7203-922f-43e9-bdf1-6d1fedf6f43f */
    { LAB_CH_INITIAL_INFORM, S5_GATT_PROP_READ, 0u,
      { 0x3Fu, 0xF4u, 0xF6u, 0xEDu, 0x1Fu, 0x6Du, 0xF1u, 0xBDu, 0xE9u, 0x43u, 0x2Fu, 0x92u, 0x03u, 0x72u, 0x9Cu, 0x23u } },
    /* 2: APP_UUID bff12e7f-5944-4eb6-a90f-48d8786157ea */
    { LAB_CH_APP_UUID, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0xEAu, 0x57u, 0x61u, 0x78u, 0xD8u, 0x48u, 0x0Fu, 0xA9u, 0xB6u, 0x4Eu, 0x44u, 0x59u, 0x7Fu, 0x2Eu, 0xF1u, 0xBFu } },
    /* 3: APP_INFO ed8b1352-5aa7-4155-b7c9-521292dd1932 */
    { LAB_CH_APP_INFO, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x32u, 0x19u, 0xDDu, 0x92u, 0x12u, 0x52u, 0xC9u, 0xB7u, 0x55u, 0x41u, 0xA7u, 0x5Au, 0x52u, 0x13u, 0x8Bu, 0xEDu } },
    /* 4: FRIENDLY_NAME 05a797b6-9c2f-4d18-99a7-fa61a3880bfe */
    { LAB_CH_FRIENDLY_NAME, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0xFEu, 0x0Bu, 0x88u, 0xA3u, 0x61u, 0xFAu, 0xA7u, 0x99u, 0x18u, 0x4Du, 0x2Fu, 0x9Cu, 0xB6u, 0x97u, 0xA7u, 0x05u } },
    /* 5: CAMERA_MODEL_NAME c623f9bd-beae-443b-b5e6-af4652b81343 */
    { LAB_CH_CAM_MODEL_NAME, S5_GATT_PROP_READ, 0u,
      { 0x43u, 0x13u, 0xB8u, 0x52u, 0x46u, 0xAFu, 0xE6u, 0xB5u, 0x3Bu, 0x44u, 0xAEu, 0xBEu, 0xBDu, 0xF9u, 0x23u, 0xC6u } },
    /* 6: CAMERA_FM_VERSION d2a2a363-16a4-43df-89f4-7817be9f0cde */
    { LAB_CH_CAM_FM_VERSION, S5_GATT_PROP_READ, 0u,
      { 0xDEu, 0x0Cu, 0x9Fu, 0xBEu, 0x17u, 0x78u, 0xF4u, 0x89u, 0xDFu, 0x43u, 0xA4u, 0x16u, 0x63u, 0xA3u, 0xA2u, 0xD2u } },
    /* 7: READ_FUNCTION_LEVEL 56e01cb5-9941-448c-a84f-671c7cf847b8 */
    { LAB_CH_FUNCTION_LEVEL, S5_GATT_PROP_READ, 0u,
      { 0xB8u, 0x47u, 0xF8u, 0x7Cu, 0x1Cu, 0x67u, 0x4Fu, 0xA8u, 0x8Cu, 0x44u, 0x41u, 0x99u, 0xB5u, 0x1Cu, 0xE0u, 0x56u } },
    /* 8: SD_CARD_SLOTS_INFO d6bbd828-eb91-4b00-acfc-b2c5821ff0f7 */
    { LAB_CH_SD_CARD_SLOTS, S5_GATT_PROP_READ, 0u,
      { 0xF7u, 0xF0u, 0x1Fu, 0x82u, 0xC5u, 0xB2u, 0xFCu, 0xACu, 0x00u, 0x4Bu, 0x91u, 0xEBu, 0x28u, 0xD8u, 0xBBu, 0xD6u } },
    /* 9: AP_STATE dcba3a74-80bc-4919-8ef4-0c9f99cc20dd */
    { LAB_CH_AP_STATE, S5_GATT_PROP_NOTIFY, 0u,
      { 0xDDu, 0x20u, 0xCCu, 0x99u, 0x9Fu, 0x0Cu, 0xF4u, 0x8Eu, 0x19u, 0x49u, 0xBCu, 0x80u, 0x74u, 0x3Au, 0xBAu, 0xDCu } },
    /* 10: BLE_CTRL_S 36f99090-e79b-4060-9ac7-89f3f8bf88d5 */
    { LAB_CH_BLE_CTRL_S, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0xD5u, 0x88u, 0xBFu, 0xF8u, 0xF3u, 0x89u, 0xC7u, 0x9Au, 0x60u, 0x40u, 0x9Bu, 0xE7u, 0x90u, 0x90u, 0xF9u, 0x36u } },
    /* 11: WIFI_SSID 657edba2-5bc8-42dd-974f-21871d7dbcd1 */
    { LAB_CH_WIFI_SSID, S5_GATT_PROP_READ, 0u,
      { 0xD1u, 0xBCu, 0x7Du, 0x1Du, 0x87u, 0x21u, 0x4Fu, 0x97u, 0xDDu, 0x42u, 0xC8u, 0x5Bu, 0xA2u, 0xDBu, 0x7Eu, 0x65u } },
    /* 12: WIFI_PASSWORD 42d509f7-f122-4816-92d1-5e402d9453cb */
    { LAB_CH_WIFI_PASS, S5_GATT_PROP_READ, 0u,
      { 0xCBu, 0x53u, 0x94u, 0x2Du, 0x40u, 0x5Eu, 0xD1u, 0x92u, 0x16u, 0x48u, 0x22u, 0xF1u, 0xF7u, 0x09u, 0xD5u, 0x42u } },
    /* 13: READ_WIFI_FREQUENCY_BAND 419010c2-3a85-47d6-9e71-a1ea58ced881 (allow write so iOS 5G toggle works) */
    { LAB_CH_WIFI_BAND, S5_GATT_PROP_READ | S5_GATT_PROP_WRITE | S5_GATT_PROP_WRITE_NR, 0u,
      { 0x81u, 0xD8u, 0xCEu, 0x58u, 0xEAu, 0xA1u, 0x71u, 0x9Eu, 0xD6u, 0x47u, 0x85u, 0x3Au, 0xC2u, 0x10u, 0x90u, 0x41u } },
    /* 14: CAMERA_DESTINATION e08508ea-b4f8-4a22-8025-b1f22748e8e4 */
    { LAB_CH_CAM_DEST, S5_GATT_PROP_READ, 0u,
      { 0xE4u, 0xE8u, 0x48u, 0x27u, 0xF2u, 0xB1u, 0x25u, 0x80u, 0x22u, 0x4Au, 0xF8u, 0xB4u, 0xEAu, 0x08u, 0x85u, 0xE0u } },
    /* 15: CAMERA_DESTINATION_SUB b2c2c10e-2702-4f75-9c0e-d676dd249b20 */
    { LAB_CH_CAM_DEST_SUB, S5_GATT_PROP_READ, 0u,
      { 0x20u, 0x9Bu, 0x24u, 0xDDu, 0x76u, 0xD6u, 0x0Eu, 0x9Cu, 0x75u, 0x4Fu, 0x02u, 0x27u, 0x0Eu, 0xC1u, 0xC2u, 0xB2u } },
    /* 16: CER_FINGER_PRINT 1be8a9e3-178b-46c4-b6b3-43d4a5311fc1 */
    { LAB_CH_CER_FP, S5_GATT_PROP_READ, 0u,
      { 0xC1u, 0x1Fu, 0x31u, 0xA5u, 0xD4u, 0x43u, 0xB3u, 0xB6u, 0xC4u, 0x46u, 0x8Bu, 0x17u, 0xE3u, 0xA9u, 0xE8u, 0x1Bu } },
    /* 17: CAMERA_SERIAL_NUMBER f665a6cb-aac8-4c58-9601-3534a72f47c1 */
    { LAB_CH_CAM_SERIAL, S5_GATT_PROP_READ, 0u,
      { 0xC1u, 0x47u, 0x2Fu, 0xA7u, 0x34u, 0x35u, 0x01u, 0x96u, 0x58u, 0x4Cu, 0xC8u, 0xAAu, 0xCBu, 0xA6u, 0x65u, 0xF6u } },
    /* 18: LENS_NAME e416bfbd-2716-4976-be32-1bc28c5b6192 */
    { LAB_CH_LENS_NAME, S5_GATT_PROP_READ, 0u,
      { 0x92u, 0x61u, 0x5Bu, 0x8Cu, 0xC2u, 0x1Bu, 0x32u, 0xBEu, 0x76u, 0x49u, 0x16u, 0x27u, 0xBDu, 0xBFu, 0x16u, 0xE4u } },
    /* 19: LENS_FM_VERSION 799b5d87-e680-4ddf-bfd7-7b075830aff3 */
    { LAB_CH_LENS_FW, S5_GATT_PROP_READ, 0u,
      { 0xF3u, 0xAFu, 0x30u, 0x58u, 0x07u, 0x7Bu, 0xD7u, 0xBFu, 0xDFu, 0x4Du, 0x80u, 0xE6u, 0x87u, 0x5Du, 0x9Bu, 0x79u } },
    /* 20: LENS_SERIAL_NUMBER d4684037-9580-47e1-98c5-f9d766197e1c */
    { LAB_CH_LENS_SERIAL, S5_GATT_PROP_READ, 0u,
      { 0x1Cu, 0x7Eu, 0x19u, 0x66u, 0xD7u, 0xF9u, 0xC5u, 0x98u, 0xE1u, 0x47u, 0x80u, 0x95u, 0x37u, 0x40u, 0x68u, 0xD4u } },
    /* 21: AUTO_TRANSFER_GET_SETTING 79780bf7-897e-4a4f-a4f2-ae51fa3fa51b */
    { LAB_CH_AUTO_XFER_SET, S5_GATT_PROP_READ, 0u,
      { 0x1Bu, 0xA5u, 0x3Fu, 0xFAu, 0x51u, 0xAEu, 0xF2u, 0xA4u, 0x4Fu, 0x4Au, 0x7Eu, 0x89u, 0xF7u, 0x0Bu, 0x78u, 0x79u } },
    /* 22: TIME_INFORMATION 39a02c41-c6e3-4b73-a3ea-537f23f0085a */
    { LAB_CH_TIME_INFO, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x5Au, 0x08u, 0xF0u, 0x23u, 0x7Fu, 0x53u, 0xEAu, 0xA3u, 0x73u, 0x4Bu, 0xE3u, 0xC6u, 0x41u, 0x2Cu, 0xA0u, 0x39u } },
    /* 23: ACTION_MODE 7644371c-1ddc-4b16-832f-f07c322e311b (0x01=normal Wi-Fi, 0x05=auto, 0x06=select) */
    { LAB_CH_ACTION_MODE, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x1Bu, 0x31u, 0x2Eu, 0x32u, 0x7Cu, 0xF0u, 0x2Fu, 0x83u, 0x16u, 0x4Bu, 0xDCu, 0x1Du, 0x1Cu, 0x37u, 0x44u, 0x76u } },
    /* 24: ACTION_MODE_RESULT 6c875728-7636-425e-818a-f1d93a39e075 */
    { LAB_CH_ACTION_MODE_RES, S5_GATT_PROP_NOTIFY, 0u,
      { 0x75u, 0xE0u, 0x39u, 0x3Au, 0xD9u, 0xF1u, 0x8Au, 0x81u, 0x5Eu, 0x42u, 0x36u, 0x76u, 0x28u, 0x57u, 0x87u, 0x6Cu } },
    /* 25: SET_WIFI_FREQUENCY_BAND e1e91dde-ad9b-4887-9cee-07a8284bdc16 (Camera 5GHz toggle!) */
    { LAB_CH_SET_WIFI_BAND, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x16u, 0xDCu, 0x4Bu, 0x28u, 0xA8u, 0x07u, 0xEEu, 0x9Cu, 0x87u, 0x48u, 0x9Bu, 0xADu, 0xDEu, 0x1Du, 0xE9u, 0xE1u } },
    /* 26: SHUTTER_ACTION bd2014d1-be15-4fab-9f47-4d10437f3a89 */
    { LAB_CH_SHUTTER_ACTION, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x89u, 0x3Au, 0x7Fu, 0x43u, 0x10u, 0x4Du, 0x47u, 0x9Fu, 0xABu, 0x4Fu, 0x15u, 0xBEu, 0xD1u, 0x14u, 0x20u, 0xBDu } },
    /* 27: AUTO_TRANSFER_START_CMD 09b2bddf-452b-48e8-96de-92954f48c21b */
    { LAB_CH_AUTO_XFER_START, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x1Bu, 0xC2u, 0x48u, 0x4Fu, 0x95u, 0x92u, 0xDEu, 0x96u, 0xE8u, 0x48u, 0x2Bu, 0x45u, 0xDFu, 0xBDu, 0xB2u, 0x09u } },
    /* 28: GPS_INFORMATION 565b4253-8bac-46ae-8c5d-ec6f94fc8714 */
    { LAB_CH_GPS_INFO, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x14u, 0x87u, 0xFCu, 0x94u, 0x6Fu, 0xECu, 0x5Du, 0x8Cu, 0xAEu, 0x46u, 0xACu, 0x8Bu, 0x53u, 0x42u, 0x5Bu, 0x56u } },
    /* 29: GPS_ACTION_START_CMD c289b6a4-b9ee-49ab-ab06-7099bb5edaa8 */
    { LAB_CH_GPS_START_CMD, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0xA8u, 0xDAu, 0x5Eu, 0xBBu, 0x99u, 0x70u, 0x06u, 0xABu, 0xABu, 0x49u, 0xEEu, 0xB9u, 0xA4u, 0xB6u, 0x89u, 0xC2u } },
    /* 30: IMAGE_TRANSFER_ACTION 72ef8930-887b-47b2-bab0-a2cbbd657300 */
    { LAB_CH_IMG_XFER_ACT, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x00u, 0x73u, 0x65u, 0xBDu, 0xCBu, 0xA2u, 0xB0u, 0xBAu, 0xB2u, 0x47u, 0x7Bu, 0x88u, 0x30u, 0x89u, 0xEFu, 0x72u } },
    /* 31: SSID 1641e3dc-b07e-4028-b5dc-d09e591b576a */
    { LAB_CH_LIVE_SSID, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x6Au, 0x57u, 0x1Bu, 0x59u, 0x9Eu, 0xD0u, 0xDCu, 0xB5u, 0x28u, 0x40u, 0x7Eu, 0xB0u, 0xDCu, 0xE3u, 0x41u, 0x16u } },
    /* 32: AP_PASSWORD_APS 3a42969f-2c83-4a1f-a140-b8f4d08e6062 */
    { LAB_CH_LIVE_PASS, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x62u, 0x60u, 0x8Eu, 0xD0u, 0xF4u, 0xB8u, 0x40u, 0xA1u, 0x1Fu, 0x4Au, 0x83u, 0x2Cu, 0x9Fu, 0x96u, 0x42u, 0x3Au } },
    /* 33: SET_QUALITY 3ee36c7f-0e48-4c47-8446-04b103b771c5 */
    { LAB_CH_LIVE_QUALITY, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0xC5u, 0x71u, 0xB7u, 0x03u, 0xB1u, 0x04u, 0x46u, 0x84u, 0x47u, 0x4Cu, 0x48u, 0x0Eu, 0x7Fu, 0x6Cu, 0xE3u, 0x3Eu } },
    /* 34: SERVER_URL 5c565e17-8fba-4aec-b863-32b9b318bfbd */
    { LAB_CH_LIVE_URL, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0xBDu, 0xBFu, 0x18u, 0xB3u, 0xB9u, 0x32u, 0x63u, 0xB8u, 0xECu, 0x4Au, 0xBAu, 0x8Fu, 0x17u, 0x5Eu, 0x56u, 0x5Cu } },
    /* 35: LIVE_STREAMING_ACTION ed38e89c-0a0c-4e0b-a3f5-ee0ef2e7fb68 */
    { LAB_CH_LIVE_ACTION, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
      { 0x68u, 0xFBu, 0xE7u, 0xF2u, 0x0Eu, 0xEEu, 0xF5u, 0xA3u, 0x0Bu, 0x4Eu, 0x0Cu, 0x0Au, 0x9Cu, 0xE8u, 0x38u, 0xEDu } },
    /* 36: AUTO_TRANSFER_START_NOTIFY 52f8c131-dd62-4e34-9283-3086db261fad */
    { LAB_CH_AUTO_XFER_NOTIFY, S5_GATT_PROP_NOTIFY, 0u,
      { 0xADu, 0x1Fu, 0x26u, 0xDBu, 0x86u, 0x30u, 0x83u, 0x92u, 0x34u, 0x4Eu, 0x62u, 0xDDu, 0x31u, 0xC1u, 0xF8u, 0x52u } },
    /* 37: GPS_ACTION_NOTIFICATION 437e6512-321a-4a94-9281-fab1bff49a91 */
    { LAB_CH_GPS_NOTIFY, S5_GATT_PROP_NOTIFY, 0u,
      { 0x91u, 0x9Au, 0xF4u, 0xBFu, 0xB1u, 0xFAu, 0x81u, 0x92u, 0x94u, 0x4Au, 0x1Au, 0x32u, 0x12u, 0x65u, 0x7Eu, 0x43u } },
    /* 38..44: the remaining notify characteristics in the iOS app's notifyUUIDArr (declared only).
     * The app force-unwraps characteristicsArr[uuid] for any UUID it uses; a missing one traps it. */
    /* 38: iOS notify list 30185b4a-f18f-44c1-9b19-1bf787956185 */
    { 38u, S5_GATT_PROP_NOTIFY, 0u,
      { 0x85u, 0x61u, 0x95u, 0x87u, 0xF7u, 0x1Bu, 0x19u, 0x9Bu, 0xC1u, 0x44u, 0x8Fu, 0xF1u, 0x4Au, 0x5Bu, 0x18u, 0x30u } },
    /* 39: iOS notify list ca1b02cb-0cdd-42fb-aba4-a4212e019ffb */
    { 39u, S5_GATT_PROP_NOTIFY, 0u,
      { 0xFBu, 0x9Fu, 0x01u, 0x2Eu, 0x21u, 0xA4u, 0xA4u, 0xABu, 0xFBu, 0x42u, 0xDDu, 0x0Cu, 0xCBu, 0x02u, 0x1Bu, 0xCAu } },
    /* 40: TIME_ACTION_NOTIFICATION 289270d6-c07d-46de-bf70-70f5120234d1 */
    { LAB_CH_TIME_NOTIFY, S5_GATT_PROP_NOTIFY, 0u,
      { 0xD1u, 0x34u, 0x02u, 0x12u, 0xF5u, 0x70u, 0x70u, 0xBFu, 0xDEu, 0x46u, 0x7Du, 0xC0u, 0xD6u, 0x70u, 0x92u, 0x28u } },
    /* 41: iOS notify list 16726c35-52ef-4d00-868d-099549a90d9b */
    { 41u, S5_GATT_PROP_NOTIFY, 0u,
      { 0x9Bu, 0x0Du, 0xA9u, 0x49u, 0x95u, 0x09u, 0x8Du, 0x86u, 0x00u, 0x4Du, 0xEFu, 0x52u, 0x35u, 0x6Cu, 0x72u, 0x16u } },
    /* 42: iOS notify list 21bd7079-2f9a-40ac-91fd-89871a4ac364 */
    { 42u, S5_GATT_PROP_NOTIFY, 0u,
      { 0x64u, 0xC3u, 0x4Au, 0x1Au, 0x87u, 0x89u, 0xFDu, 0x91u, 0xACu, 0x40u, 0x9Au, 0x2Fu, 0x79u, 0x70u, 0xBDu, 0x21u } },
    /* 43: iOS notify list 0b29969b-a89a-4636-8e63-575d416663d6 */
    { 43u, S5_GATT_PROP_NOTIFY, 0u,
      { 0xD6u, 0x63u, 0x66u, 0x41u, 0x5Du, 0x57u, 0x63u, 0x8Eu, 0x36u, 0x46u, 0x9Au, 0xA8u, 0x9Bu, 0x96u, 0x29u, 0x0Bu } },
    /* 44: iOS notify list e3285094-b091-4883-8885-93ba7e621136 */
    { 44u, S5_GATT_PROP_NOTIFY, 0u,
      { 0x36u, 0x11u, 0x62u, 0x7Eu, 0xBAu, 0x93u, 0x85u, 0x88u, 0x83u, 0x48u, 0x91u, 0xB0u, 0x94u, 0x50u, 0x28u, 0xE3u } },
};

static int lab_ble_hci_tx(void *io_ctx, const uint8_t *pkt, uint32_t len) {
    LabBleState *b = (LabBleState *)io_ctx;
    if (!b || !b->api || !b->api->bt_hci_send) return -1;
    return b->api->bt_hci_send(pkt, len);
}

static inline char lab_ble_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int lab_ble_is_apple_name(const char *s) {
    if (!s) return 0;
    for (uint32_t i = 0u; s[i]; ++i) {
        if (lab_ble_lower(s[i]) == 'i' && lab_ble_lower(s[i + 1u]) == 'p') {
            if (lab_ble_lower(s[i + 2u]) == 'a' && lab_ble_lower(s[i + 3u]) == 'd')
                return 1;
            if (lab_ble_lower(s[i + 2u]) == 'h' && lab_ble_lower(s[i + 3u]) == 'o' &&
                lab_ble_lower(s[i + 4u]) == 'n' && lab_ble_lower(s[i + 5u]) == 'e')
                return 1;
        }
    }
    return 0;
}

static int lab_ble_on_read(void *user_ctx, uint16_t char_id, uint8_t *out, uint32_t cap) {
    LabBleState *b = (LabBleState *)user_ctx;
    if (!b || !out) return 0;

    if (char_id == LAB_CH_INITIAL_INFORM && cap >= 4u) {
        s5_gatt_memcpy(out, b->xor_key, 4u);
        b->step_mask |= 0x01u;
        S5_API_LOG(b->api, "[lab] BLE R:init\n");
        return 4;
    }
    if (char_id == LAB_CH_CAM_MODEL_NAME && cap >= 5u) {
        s5_gatt_memcpy(out, "DC-S9", 5u);
        return 5;
    }
    if (char_id == LAB_CH_CAM_FM_VERSION && cap >= 3u) {
        /* M1.java:225-245 parses CAMERA_FM_VERSION as decimal int: DC-S9 uses (v>>8).(v&0x7F) -> "512" = 0x0200 = "2.0" */
        s5_gatt_memcpy(out, "512", 3u);
        return 3;
    }
    if (char_id == LAB_CH_FUNCTION_LEVEL && cap >= 1u) {
        /* bit0=LUT transfer ONLY over BLE/Wi-Fi (do NOT advertise unsupported Wi-Fi Remote PhotoStyle bit4;
         * USB-C Remote PhotoStyle is hardcoded to 17 inside official APK C2538k2.java:1222). */
        out[0] = 0x01u;
        return 1;
    }
    if (char_id == LAB_CH_SD_CARD_SLOTS && cap >= 11u) {
        s5_gatt_memcpy(out, b->sd2_present ? "SD1,1,SD2,1" : "SD1,1,SD2,0", 11u);
        uint32_t gfl = lab_gps_lock(&b->gps);
        if (b->gps.reconnect_armed && b->gps.enabled) {
            b->gps.reconnect_armed = 0u;
            b->gps.notify_pending  = 1u;
        }
        lab_gps_unlock(&b->gps, gfl);
        S5_API_LOG(b->api, "[lab] BLE R:sd OK\n");
        return 11;
    }
    if (char_id == LAB_CH_WIFI_SSID && cap >= 13u) {
        s5_gatt_memcpy(out, b->wifi_ssid, 13u);
        return 13;
    }
    if (char_id == LAB_CH_WIFI_PASS && cap >= 12u) {
        /* Exact inverse of M1.java:402: plain=[len=8, psk[0..7], 0,0,0] -> 4B reversed XOR */
        uint8_t pw_plain[12];
        pw_plain[0] = 8u;
        s5_gatt_memcpy(pw_plain + 1u, b->wifi_psk, 8u);
        pw_plain[9] = 0u; pw_plain[10] = 0u; pw_plain[11] = 0u;
        s5_lumix_ble_scramble(b->xor_key, pw_plain, out, 12u);
        return 12;
    }
    if (char_id == LAB_CH_WIFI_BAND && cap >= 1u) {
        /* M1.java:291 EnumC0639m.values()[bArr[0] - 1]: 1 = 2.4GHz, 2 = 5GHz (MUST be >= 1!) */
        out[0] = b->wifi_5g_en ? 0x02u : 0x01u;
        return 1;
    }
    if (char_id == LAB_CH_CAM_DEST && cap >= 1u) {
        out[0] = 0x00u;
        return 1;
    }
    if (char_id == LAB_CH_CAM_DEST_SUB && cap >= 1u) {
        out[0] = 0x00u;
        return 1;
    }
    if (char_id == LAB_CH_CER_FP && cap >= 64u) {
        /* 64-char ASCII hex SHA-256 of our DER leaf cert (read via ATT Read + Read Blob) */
        s5_gatt_memcpy(out, k_lab_tls_cert_fp_hex, 64u);
        return 64;
    }
    if (char_id == LAB_CH_CAM_SERIAL && cap >= 10u) {
        s5_gatt_memcpy(out, b->cam_serial, 10u);
        return 10;
    }
    if (char_id == LAB_CH_LENS_NAME && cap >= 22u) {
        s5_gatt_memcpy(out, "LUMIX S 20-60/F3.5-5.6", 22u);
        return 22;
    }
    if (char_id == LAB_CH_LENS_FW && cap >= 3u) {
        /* M1.java:216-254 parses LENS_FM_VERSION as decimal int (v>>8).(v&0x7F): "256" = 0x0100 -> "1.0" */
        s5_gatt_memcpy(out, "256", 3u);
        return 3;
    }
    if (char_id == LAB_CH_LENS_SERIAL && cap >= 12u) {
        s5_gatt_memcpy(out, "S5LENS000001", 12u);
        return 12;
    }
    if (char_id == LAB_CH_AUTO_XFER_SET && cap >= 1u) {
        out[0] = b->auto_xfer_setting ? b->auto_xfer_setting : 0x02u; /* 2 = auto-transfer OFF */
        uint32_t gfl = lab_gps_lock(&b->gps);
        if (b->gps.reconnect_armed && b->gps.enabled) {
            b->gps.reconnect_armed = 0u;
            b->gps.notify_pending  = 1u;
        }
        lab_gps_unlock(&b->gps, gfl);
        return 1;
    }
    return 0;
}

static void lab_ble_on_write(void *user_ctx, uint16_t char_id, const uint8_t *data,
                             uint32_t len, int is_cmd) {
    LabBleState *b = (LabBleState *)user_ctx;
    (void)is_cmd;
    if (!b || !data) return;

    if (char_id == LAB_CH_APP_UUID && len >= 20u && (len & 3u) == 0u) {
        uint8_t plain[24];
        uint32_t n = (len > 20u) ? 20u : len;
        s5_lumix_ble_descramble(b->xor_key, data, plain, n);
        if (plain[0] == 0x10u) {
            s5_gatt_memcpy(b->paired_uuid, plain + 1u, 16u);
            b->has_paired_uuid = 1u;
            b->step_mask |= 0x02u;
            S5_API_LOG(b->api, "[lab] BLE W:uuid\n");
        }
    } else if (char_id == LAB_CH_APP_INFO && len > 0u) {
        b->step_mask |= 0x04u;
        S5_API_LOG(b->api, "[lab] BLE W:info\n");
    } else if (char_id == LAB_CH_FRIENDLY_NAME && len >= 4u && (len & 3u) == 0u) {
        uint8_t plain[40];
        uint32_t n = (len > sizeof(plain)) ? (uint32_t)sizeof(plain) : len;
        s5_lumix_ble_descramble(b->xor_key, data, plain, n);
        uint32_t flen = plain[0];
        if (flen >= sizeof(b->paired_phone)) flen = sizeof(b->paired_phone) - 1u;
        if (1u + flen <= n) {
            for (uint32_t i = 0u; i < flen; ++i) {
                uint8_t c = plain[1u + i];
                b->paired_phone[i] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : ' ';
            }
            b->paired_phone[flen] = '\0';
            b->step_mask |= 0x08u;
            /* Apple iOS/iPadOS Wi-Fi + MT6630 ieee80211w=1 (MFP) triggers 245ms first-segment
             * TCP stalls (81-96% drops vs 0% on WPA2-PSK ieee80211w=0); auto-select 5GHz VHT80
             * WPA2-PSK whenever an iPhone/iPad identifies itself over BLE FRIENDLY_NAME. */
            if (lab_ble_is_apple_name(b->paired_phone)) {
                b->wpa2_requested = 1u;
                S5_API_LOG(b->api, "[lab] BLE W:name OK (iOS->WPA2)\n");
            } else {
                b->wpa2_requested = 0u;
                S5_API_LOG(b->api, "[lab] BLE W:name OK\n");
            }
        }
    } else if ((char_id == LAB_CH_SET_WIFI_BAND || char_id == LAB_CH_WIFI_BAND) && len >= 1u) {
        if (data[0] == 0x01u || data[0] == 0x02u) {
            b->wifi_5g_en      = (data[0] == 0x02u) ? 1u : 0u;
            b->wifi_band_dirty = 1u;
            S5_API_LOG(b->api, b->wifi_5g_en ? "[lab] BLE W:band=5G\n" : "[lab] BLE W:band=2.4G\n");
        }
    } else if (char_id == LAB_CH_AUTO_XFER_START && len >= 1u) {
        /* Acknowledge Auto-Transfer command with OFF (0x02) notification so LUMIX Lab UI
         * cleanly unlocks f6984b0 instead of staying wedged waiting for a notification. */
        b->auto_xfer_setting = 0x02u;
        uint8_t off = 0x02u;
        (void)s5_gatt_notify(&b->gatt, LAB_CH_AUTO_XFER_NOTIFY, &off, 1u);
        S5_API_LOG(b->api, "[lab] BLE W:autoxfer -> off\n");
    } else if (char_id == LAB_CH_GPS_START_CMD && len >= 1u) {
        if (data[0] == 0x01u) {
            lab_gps_set_enabled_state(&b->gps, 1u, 0u, 1u);
            uint8_t on = 0x01u;
            (void)s5_gatt_notify(&b->gatt, LAB_CH_GPS_NOTIFY, &on, 1u);
            S5_API_LOG(b->api, "[lab] BLE GPS:ON\n");
        } else if (data[0] == 0x02u) {
            lab_gps_set_enabled_state(&b->gps, 0u, 0u, 1u);
            uint8_t off = 0x02u;
            (void)s5_gatt_notify(&b->gatt, LAB_CH_GPS_NOTIFY, &off, 1u);
            S5_API_LOG(b->api, "[lab] BLE GPS:OFF\n");
        } else {
            uint8_t cur = b->gps.enabled ? 0x01u : 0x02u;
            (void)s5_gatt_notify(&b->gatt, LAB_CH_GPS_NOTIFY, &cur, 1u);
        }
        if (b->api && b->api->ui_is_open && b->api->ui_is_open() && b->api->ui_invalidate)
            b->api->ui_invalidate();
    } else if (char_id == LAB_CH_GPS_INFO) {
        if (b->gps.enabled) {
            uint32_t now_ms = (b->api && b->api->tick_ms) ? b->api->tick_ms() : 0u;
            int grc = lab_gps_stage_ble16(&b->gps, data, len, now_ms);
            if (grc == 0 && b->gps.rx_count <= 3u)
                S5_API_LOG(b->api, "[lab] BLE GPS:rx\n");
            else if (grc != 0 && b->gps.drop_count <= 3u)
                S5_API_LOG(b->api, "[lab] BLE GPS:drop\n");
        }
    } else if (char_id == LAB_CH_TIME_INFO) {
        int crc = lab_clk_stage_ble10(&b->clk, data, len);
        if (crc == 0)
            S5_API_LOG(b->api, "[lab] BLE CLK:rx\n");
        else if (crc != -5 && b->clk.drop_count <= 3u)
            S5_API_LOG(b->api, "[lab] BLE CLK:drop\n");
    } else if (char_id == LAB_CH_BLE_CTRL_S && len >= 1u) {
        if (data[0] == 0x02u) b->wpa2_requested = 1u;
    } else if (char_id == LAB_CH_ACTION_MODE && len >= 1u) {
        b->ap_req_pending = 1u;
        b->ap_notified    = 0u;
        uint8_t ok = 0x00u;
        (void)s5_gatt_notify(&b->gatt, LAB_CH_ACTION_MODE_RES, &ok, 1u);
        S5_API_LOG(b->api, "[lab] BLE W:act -> AP\n");
    }
}

static void lab_ble_notify_ap_ready(LabBleState *b) {
    if (!b || !b->ble_connected) return;
    uint8_t one = 0x01u;
    if (s5_gatt_notify(&b->gatt, LAB_CH_AP_STATE, &one, 1u) == 0) {
        b->ap_notified = 1u;
        S5_API_LOG(b->api, "[lab] BLE N:AP_STATE=1\n");
    }
}

static int lab_ble_notify_gps(LabBleState *b, uint8_t code) {
    if (!b || !b->ble_connected) return -1;
    return s5_gatt_notify(&b->gatt, LAB_CH_GPS_NOTIFY, &code, 1u);
}

static int lab_ble_notify_time(LabBleState *b) {
    if (!b || !b->ble_connected) return -1;
    uint8_t ok = 0x01u;
    return s5_gatt_notify(&b->gatt, LAB_CH_TIME_NOTIFY, &ok, 1u);
}

static int lab_ble_gps_cccd_enabled(const LabBleState *b) {
    if (!b) return 0;
    for (uint32_t i = 0u; i < b->gatt.num_chars; ++i) {
        if (b->gatt.chars[i].id == LAB_CH_GPS_NOTIFY)
            return (b->gatt.char_cccd[i] & 0x0001u) ? 1 : 0;
    }
    return 0;
}

/* Advertise from a per-body random static address instead of the MT6630 public address.
 * iOS / macOS cache a peripheral's GATT table per address and our GATT service has no Service
 * Changed characteristic, so a phone that met the old 24-characteristic table keeps using it and
 * never sees characteristics 25..44 (the app then traps on them). Bump LAB_BLE_ADDR_GEN whenever
 * the GATT table changes. The app identifies the camera by the ADV payload, not by this address. */
#define LAB_BLE_ADDR_GEN          0x02u /* 0x02: 44 chars + Service Changed (handles moved) */

static void lab_ble_send_hci_cmd(LabBleState *b, uint16_t opcode, const uint8_t *p, uint8_t plen) {
    uint8_t pkt[4u + 16u];
    if (plen > 16u) return;
    pkt[0] = 0x01u;
    pkt[1] = (uint8_t)(opcode & 0xFFu);
    pkt[2] = (uint8_t)(opcode >> 8);
    pkt[3] = plen;
    for (uint32_t i = 0u; i < plen; ++i) pkt[4u + i] = p[i];
    (void)b->api->bt_hci_send(pkt, 4u + (uint32_t)plen);
}

/* The four commands go one at a time, each after the previous Command Complete: sent as a burst
 * through the s5_net ring, the last one (ADV enable) was lost and the camera went silent. */
#define LAB_RA_WAIT_SR       1u  /* wait for s5netd's LE_Set_Scan_Response_Data (0x2009) */
#define LAB_RA_WAIT_ADV_ON   2u  /* wait for s5netd's own ADV enable (0x200A) */
#define LAB_RA_WAIT_ADV_OFF  3u
#define LAB_RA_WAIT_ADDR     4u
#define LAB_RA_WAIT_PARAMS   5u
#define LAB_RA_WAIT_DONE     6u

static void lab_ble_ra_send(LabBleState *b, uint8_t step) {
    uint8_t off = 0x00u, on = 0x01u;
    if (step == LAB_RA_WAIT_ADV_OFF) {
        lab_ble_send_hci_cmd(b, 0x200Au, &off, 1u);         /* LE_Set_Advertising_Enable(0) */
    } else if (step == LAB_RA_WAIT_ADDR) {
        uint8_t ra[6];                                       /* random static, LSB-first */
        for (uint32_t i = 0u; i < 6u; ++i)
            ra[i] = (uint8_t)(b->pub_mac[5u - i] ^ (uint8_t)(0x5Au + LAB_BLE_ADDR_GEN * (i + 1u)));
        ra[5] |= 0xC0u;
        lab_ble_send_hci_cmd(b, 0x2005u, ra, 6u);            /* LE_Set_Random_Address */
    } else if (step == LAB_RA_WAIT_PARAMS) {
        const uint16_t iv = 160u;                            /* 100 ms in 0.625 ms units */
        uint8_t ap[15];
        for (uint32_t i = 0u; i < 15u; ++i) ap[i] = 0u;
        ap[0] = (uint8_t)(iv & 0xFFu); ap[1] = (uint8_t)(iv >> 8);
        ap[2] = (uint8_t)(iv & 0xFFu); ap[3] = (uint8_t)(iv >> 8);
        ap[4] = 0x00u;                                       /* ADV_IND */
        ap[5] = 0x01u;                                       /* Own_Address_Type = Random */
        ap[13] = 0x07u;                                      /* channels 37/38/39 */
        lab_ble_send_hci_cmd(b, 0x2006u, ap, 15u);           /* LE_Set_Advertising_Parameters */
    } else if (step == LAB_RA_WAIT_DONE) {
        lab_ble_send_hci_cmd(b, 0x200Au, &on, 1u);           /* LE_Set_Advertising_Enable(1) */
    }
    b->ra_step = step;
}

/* Called for every HCI event: advance on the Command Complete we are waiting for */
static void lab_ble_ra_on_hci(LabBleState *b, const uint8_t *pkt, uint32_t len) {
    if (!b->ra_step || len < 7u || pkt[0] != 0x04u || pkt[1] != 0x0Eu) return;
    uint16_t op = (uint16_t)(pkt[4] | (pkt[5] << 8));
    uint8_t  st = pkt[6];
    switch (b->ra_step) {
    case LAB_RA_WAIT_SR:     if (op == 0x2009u) { if (st != 0u) b->ra_step = 0u; else b->ra_step = LAB_RA_WAIT_ADV_ON; } break;
    case LAB_RA_WAIT_ADV_ON: if (op == 0x200Au) { if (st != 0u) b->ra_step = 0u; else lab_ble_ra_send(b, LAB_RA_WAIT_ADV_OFF); } break;
    case LAB_RA_WAIT_ADV_OFF:if (op == 0x200Au) { if (st != 0u) b->ra_step = 0u; else lab_ble_ra_send(b, LAB_RA_WAIT_ADDR); } break;
    case LAB_RA_WAIT_ADDR:   if (op == 0x2005u) { if (st != 0u) b->ra_step = 0u; else lab_ble_ra_send(b, LAB_RA_WAIT_PARAMS); } break;
    case LAB_RA_WAIT_PARAMS: if (op == 0x2006u) { if (st != 0u) b->ra_step = 0u; else lab_ble_ra_send(b, LAB_RA_WAIT_DONE); } break;
    case LAB_RA_WAIT_DONE:   if (op == 0x200Au) b->ra_step = 0u; break;
    default:                 b->ra_step = 0u; break;
    }
}

static void lab_ble_start_adv(LabBleState *b, uint8_t pairing_mode) {
    if (!b || !b->api || !b->api->bt_adv_raw || !b->bt_active) return;
    b->adv_deferred = 0u;
    uint8_t adv[31];
    uint8_t sr[31];
    uint8_t adv_len = s5_lumix_build_adv_ind(adv, pairing_mode, b->pub_mac + 2u);
    uint8_t sr_len  = s5_lumix_build_scan_rsp(sr, "DC-S9", 0x01u); /* modelId=1 -> MC8259 */
    b->adv_pairing = pairing_mode ? 1u : 0u;
    if (b->api->bt_adv_raw(1u, 100u, adv, adv_len, sr, sr_len) == 0) {
        /* Switch to the random address once s5netd's own ADV setup has completed */
        if (b->api->bt_hci_send) b->ra_step = LAB_RA_WAIT_SR;
        S5_API_LOG(b->api, pairing_mode ? "[lab] BLE ADV pairing(0x03)\n" : "[lab] BLE ADV normal(0x00)\n");
    }
}

static void lab_ble_on_conn(void *user_ctx, uint32_t ev, uint32_t arg) {
    LabBleState *b = (LabBleState *)user_ctx;
    (void)arg;
    if (!b) return;
    if (ev == S5_GATT_EV_CONNECTED) {
        b->ble_connected = 1u;
        b->ra_step       = 0u;
        uint32_t gfl = lab_gps_lock(&b->gps);
        if (b->gps.enabled) b->gps.reconnect_armed = 1u;
        lab_gps_unlock(&b->gps, gfl);
        {
            uint32_t cfl = lab_clk_lock(&b->clk);
            b->clk.notify_pending = 0u;
            lab_clk_unlock(&b->clk, cfl);
        }
        S5_API_LOG(b->api, "[lab] BLE conn\n");
    } else if (ev == S5_GATT_EV_DISCONNECTED) {
        b->ble_connected  = 0u;
        b->wpa2_requested = 0u;
        b->ap_notified    = 0u;
        uint32_t gfl = lab_gps_lock(&b->gps);
        b->gps.reconnect_armed = 0u;
        b->gps.notify_pending  = 0u;
        lab_gps_unlock(&b->gps, gfl);
        lab_gps_stage_clear(&b->gps, LAB_GPS_SRC_BLE);
        {
            uint32_t cfl = lab_clk_lock(&b->clk);
            b->clk.notify_pending = 0u;
            lab_clk_unlock(&b->clk, cfl);
        }
        S5_API_LOG(b->api, "[lab] BLE disc\n");
        /* Re-advertise cleanly if BLE bridge is still active */
        if (b->bt_active)
            lab_ble_start_adv(b, b->has_paired_uuid ? 0u : 1u);
    }
    if (b->api && b->api->ui_is_open && b->api->ui_is_open() && b->api->ui_invalidate)
        b->api->ui_invalidate();
}

static void lab_ble_bt_ev_cb(void *ctx, uint32_t ev_type, const void *data, uint32_t len) {
    LabBleState *b = (LabBleState *)ctx;
    if (!b || !b->bt_active) return;

    if (ev_type == S5_BT_EV_STATUS && data && len >= sizeof(S5BtStatus)) {
        const S5BtStatus *st = (const S5BtStatus *)data;
        if (st->ready && !st->advertising && !b->ble_connected) {
            /* Keep b->pub_mac strictly deterministic (from eep_adj) so ADV_IND[27..30]
             * ALWAYS matches PTP 0xC221 j12 before, during, and after MT6630 open! */
            lab_ble_start_adv(b, b->adv_pairing);
        }
        if (b->api && b->api->ui_is_open && b->api->ui_is_open() && b->api->ui_invalidate)
            b->api->ui_invalidate();
    } else if (ev_type == S5_BT_EV_HCI_RX && data && len > 0u) {
        lab_ble_ra_on_hci(b, (const uint8_t *)data, len);
        s5_gatt_on_hci_rx(&b->gatt, (const uint8_t *)data, len);
    }
}

static void lab_ble_init(LabBleState *b, const S5CoreApi *api) {
    s5_gatt_memset(b, 0u, (uint32_t)sizeof(*b));
    b->api      = api;
    b->bt_cb_id = -1;

    /* Derive deterministic per-body BT MAC, 4B XOR key, Wi-Fi SSID/PSK & Serial from eep_adj */
    static const char k_hex[] = "0123456789ABCDEF";
    uint8_t digest[32];
    s5_gatt_memset(digest, 0u, sizeof(digest));
    if (api && api->fw_sha256) {
        api->fw_sha256((const void *)(uintptr_t)0x062E0000u, 128u, digest);
    } else {
        for (uint32_t i = 0u; i < 32u; ++i) digest[i] = (uint8_t)(0x55u + i * 29u);
    }
    b->pub_mac[0] = (digest[0] != 0u) ? digest[0] : 0x10u; /* Guarantee j11 != 0 for 0xC221! */
    b->pub_mac[1] = (digest[1] != 0u) ? digest[1] : 0x22u;
    b->pub_mac[2] = digest[2];
    b->pub_mac[3] = digest[3];
    b->pub_mac[4] = digest[4];
    b->pub_mac[5] = digest[5];

    b->xor_key[0] = digest[6] ^ 0xA5u;
    b->xor_key[1] = digest[7] ^ 0x5Au;
    b->xor_key[2] = digest[8] ^ 0x3Cu;
    b->xor_key[3] = digest[9] ^ 0xC3u;

    /* Per-body Wi-Fi SSID: "LUMIX-S5-XXXX" (13 chars) */
    s5_gatt_memcpy(b->wifi_ssid, "LUMIX-S5-", 9u);
    b->wifi_ssid[9]  = k_hex[(digest[10] >> 4) & 0xFu];
    b->wifi_ssid[10] = k_hex[digest[10] & 0xFu];
    b->wifi_ssid[11] = k_hex[(digest[11] >> 4) & 0xFu];
    b->wifi_ssid[12] = k_hex[digest[11] & 0xFu];
    b->wifi_ssid[13] = '\0';

    /* Per-body Wi-Fi PSK: 8 deterministic decimal digits (easy to enter manually) */
    for (uint32_t i = 0u; i < 8u; ++i)
        b->wifi_psk[i] = (char)('0' + (digest[12u + i] % 10u));
    b->wifi_psk[8] = '\0';

    /* Per-body Camera Serial: "MC8259XXXX" (10 chars, shared across BLE & USB PTP) */
    s5_gatt_memcpy(b->cam_serial, "MC8259", 6u);
    b->cam_serial[6]  = k_hex[(digest[20] >> 4) & 0xFu];
    b->cam_serial[7]  = k_hex[digest[20] & 0xFu];
    b->cam_serial[8]  = k_hex[(digest[21] >> 4) & 0xFu];
    b->cam_serial[9]  = k_hex[digest[21] & 0xFu];
    b->cam_serial[10] = '\0';

    b->auto_xfer_setting = 0x02u;
    lab_gps_init(&b->gps);
    lab_clk_init(&b->clk);
    s5_gatt_init(&b->gatt, "DC-S9", k_lab_gatt_svc_le, k_lab_gatt_chars, LAB_GATT_NUM_CHARS,
                 lab_ble_hci_tx, b, lab_ble_on_read, lab_ble_on_write, lab_ble_on_conn, b);
}

static int lab_ble_set_active_ex(LabBleState *b, int enable, uint8_t pairing_mode, int async_mode) {
    if (!b || !b->api) return -1;
    if (!enable) {
        b->adv_deferred = 0u;
        if (b->bt_active) {
            if (b->api->bt_adv_stop) (void)b->api->bt_adv_stop();
            if (b->api->bt_set_enabled) (void)b->api->bt_set_enabled(0, 0u);
            if (b->bt_cb_id >= 0 && b->api->bt_unregister_cb) {
                (void)b->api->bt_unregister_cb(b->bt_cb_id);
                b->bt_cb_id = -1;
            }
            b->bt_active     = 0u;
            b->ble_connected = 0u;
        }
        b->gatt.connected   = 0u;
        b->gatt.conn_handle = 0xFFFFu;
        b->ap_req_pending   = 0u;
        b->ap_notified      = 0u;
        b->wpa2_requested   = 0u;
        b->ra_step          = 0u;
        uint32_t gfl = lab_gps_lock(&b->gps);
        b->gps.reconnect_armed = 0u;
        b->gps.notify_pending  = 0u;
        lab_gps_unlock(&b->gps, gfl);
        lab_gps_stage_clear(&b->gps, LAB_GPS_SRC_BLE);
        {
            uint32_t cfl = lab_clk_lock(&b->clk);
            b->clk.notify_pending = 0u;
            lab_clk_unlock(&b->clk, cfl);
        }
        if (b->net_held && b->api->net_set_enabled) {
            b->net_held = 0u;
            (void)b->api->net_set_enabled(0);
        }
        return 0;
    }

    int newly_held = 0;
    if (!b->net_held && b->api->net_set_enabled) {
        int nrc = b->api->net_set_enabled(async_mode ? S5_NET_ENABLE_ASYNC : S5_NET_ENABLE_SYNC);
        if (nrc != S5_NET_OK)
            return nrc;
        b->net_held = 1u;
        newly_held  = 1;
    }
    if (b->bt_cb_id < 0 && b->api->bt_register_cb) {
        b->bt_cb_id = b->api->bt_register_cb(lab_ble_bt_ev_cb, b);
        if (b->bt_cb_id < 0) {
            if (newly_held && b->api->net_set_enabled) {
                b->net_held = 0u;
                (void)b->api->net_set_enabled(0);
            }
            return b->bt_cb_id;
        }
    }
    int was_active = (b->bt_active != 0u);
    b->bt_active   = 1u;
    b->adv_pairing = pairing_mode ? 1u : 0u;
    if (!was_active && b->api->bt_set_enabled) {
        uint32_t bt_flags = S5_BT_FLAG_FORCE_WMT | (async_mode ? S5_BT_FLAG_ASYNC_PWR : 0u);
        int brc = b->api->bt_set_enabled(1, bt_flags);
        if (brc != S5_NET_OK) {
            b->bt_active    = 0u;
            b->adv_deferred = 0u;
            if (b->bt_cb_id >= 0 && b->api->bt_unregister_cb) {
                (void)b->api->bt_unregister_cb(b->bt_cb_id);
                b->bt_cb_id = -1;
            }
            if (newly_held && b->api->net_set_enabled) {
                b->net_held = 0u;
                (void)b->api->net_set_enabled(0);
            }
            return brc;
        }
    }
    if (b->ble_connected && b->gatt.conn_handle != 0xFFFFu && b->api->bt_hci_send) {
        /* Drop active peer cleanly so Disconnection Complete re-advertises in requested mode */
        uint8_t disc[7] = {
            0x01u, 0x06u, 0x04u, 0x03u,
            (uint8_t)(b->gatt.conn_handle & 0xFFu),
            (uint8_t)((b->gatt.conn_handle >> 8) & 0xFFu),
            0x13u /* Remote User Terminated Connection */
        };
        (void)b->api->bt_hci_send(disc, 7u);
    } else if (async_mode && !was_active) {
        /* Defer BT_ADV_RAW until s5_net_poll finishes async MT6630 stage 2 & pushes BT_CTRL(1) */
        b->adv_deferred = 1u;
    } else {
        b->adv_deferred = 0u;
        lab_ble_start_adv(b, b->adv_pairing);
    }
    return 0;
}

static int lab_ble_set_active(LabBleState *b, int enable, uint8_t pairing_mode) {
    return lab_ble_set_active_ex(b, enable, pairing_mode, 0);
}

#endif /* S5_LAB_BLE_H */
