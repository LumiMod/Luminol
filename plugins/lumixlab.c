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
 *      - Compact (~256B) GetDeviceInfo (0x1001) fitting LUMIX Lab's 512B single read, with real
 *        op/event/format lists (required by iOS ImageCaptureCore for LUMIX Flow)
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

#define FOURCC_LLAB                 0x42414C4Cu /* "LLAB" */
#define VA_UI_HEARTBEAT_CALL        0x06475E62u /* uiTSK periodic BL 0x06832C1C (~100 Hz) */
#define VA_RTOS_SYSTIM_MS           0x08AB6394u /* 1,000 Hz 1 ms monotonic SYSTIM counter */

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
#define LAB_USB_PID_DCS9            0x2387u /* DC-S9 [USB Mode] = LUMIX Lab */
#define LAB_USB_PID_DCS9_FLOW       0x2384u /* DC-S9 [USB Mode] = LUMIX Flow: the ONLY PID LUMIX Flow accepts
                                             * (Android j23.m: any other PID -> "Incorrect connect mode") */
#define LAB_PTP_EV_BT_SEARCH_RES    0xC221u
#define LAB_PTP_EV_CAM_MODE         0xC222u /* LumixNotifyCameraMode (j10=1 enter, 2 exit) */

#define LAB_TX_USB_SLICE            65536u  /* 64 KiB per USB DMA (exact 1:1 match with Android p6/k.java!) */
#define LAB_TX_STREAM_CHUNK         LAB_TX_USB_SLICE
#define LAB_TX_SD_BURST             65536u  /* Strict 64 KiB direct SD-DMA @ tx+0 (never touches >64 KiB slab!) */
#define VA_FW_FS_READ               0x06432F00u /* uint32_t s5_fw_fs_read(fd, buf, flags, len, z, stat) */
#define LAB_RX_SMALL_CAP            1024u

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
 * Compact Relocatable Plugin State (Zero-FPU; HTTPS server lazily heap-allocated)
 * ============================================================================ */
static const S5CoreApi *s_api            = 0;
static S5KvHandle       s_kv             = S5_KV_INVALID_HANDLE;

static S5HookId         s_hk_pid_a       = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_pid_b       = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_ptp         = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_usb_evt     = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_usb_out     = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_heartbeat   = S5_HOOK_INVALID_ID;
static usb_pid_fn       s_next_pid_a     = 0;
static usb_pid_fn       s_next_pid_b     = 0;
static ptp_msg_fn       s_next_ptp       = 0;
static usb_evt_fn       s_next_usb_evt   = 0;
static usb_out_done_fn  s_next_usb_out   = 0;
static heartbeat_fn     s_next_heartbeat = 0;

/* User switches (persisted in Luminol A/B KV; default OFF = strict zero overhead) */
static int32_t          s_enable_lab     = 0;
static int32_t          s_enable_ble     = 1;
static int32_t          s_enable_ap      = 0;
static int32_t          s_ap_5g          = 1;
static int32_t          s_flow_mode      = 0; /* 1 = enumerate as DC-S9 "LUMIX Flow" USB mode (0x2384) */

static uint8_t          s_deinited       = 0u;
static uint8_t          s_ap_net_held    = 0u;
static uint8_t          s_kv_dirty_pair  = 0u;
static uint8_t          s_has_saved_uuid = 0u;
static uint8_t          s_saved_uuid[16];
static char             s_saved_phone[36];
static uint32_t         s_hb_last_ms     = 0u;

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
/* LUMIX Flow: last FlowState (0x51000021) the app set */
static uint16_t         s_flow_state     = 0u;
/* LUMIX Flow live view: stock opcode in flight, first-chunk flag, frame counter (Pts) */
static uint16_t         s_stock_op       = 0u;
static uint8_t          s_lv_first       = 0u;
static uint32_t         s_lv_frames      = 0u;
static uint8_t          s_c222_armed     = 0u;
static uint32_t         s_c222_fire_ms   = 0u;
static uint8_t          s_ev_deferred    = 0u;
static uint16_t         s_ev_code        = 0u;
static uint32_t         s_ev_j10         = 0u;
static uint32_t         s_ev_j11         = 0u;
static uint32_t         s_ev_j12         = 0u;

/* Telemetry counters (visible in Luminol UI & QEMU verification) */
static uint32_t         s_ptp_cmds       = 0u;

/* USB PTP trace for bring-up (build with -DLAB_FLOW_TRACE=1): every command (opcode, param1,
 * H=plugin / S=stock firmware), every response and a few live view markers are appended to a RAM
 * text buffer from the PTP hook (no SD I/O there) and flushed to A:\FLOW.LOG from the uiTSK
 * heartbeat. Keeps the FIRST lines once full, since the handshake is what matters. */
#ifndef LAB_FLOW_TRACE
#define LAB_FLOW_TRACE          0
#endif
#if LAB_FLOW_TRACE
#define LAB_FLOW_LOG_CAP        8160u
static char             s_flow_log[LAB_FLOW_LOG_CAP];
static uint32_t         s_flow_log_len   = 0u;
static uint8_t          s_flow_log_dirty = 0u;
#endif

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
#if LAB_FLOW_TRACE
static void lab_flow_log_line(char tag, uint16_t code, uint32_t v) {
    static const char hx[] = "0123456789ABCDEF";
    if (s_flow_log_len + 24u > LAB_FLOW_LOG_CAP) return;
    char *m = &s_flow_log[s_flow_log_len];
    m[0] = '['; m[1] = 'l'; m[2] = 'a'; m[3] = 'b'; m[4] = ']'; m[5] = ' '; m[6] = tag; m[7] = ':';
    m[8] = hx[(code >> 12) & 0xFu]; m[9] = hx[(code >> 8) & 0xFu];
    m[10] = hx[(code >> 4) & 0xFu]; m[11] = hx[code & 0xFu];
    m[12] = ' '; m[13] = 'v'; m[14] = '=';
    for (uint32_t i = 0u; i < 8u; ++i) m[15u + i] = hx[(v >> (28u - i * 4u)) & 0xFu];
    m[23] = '\n';
    s_flow_log_len += 24u;
    s_flow_log_dirty = 1u;
}
#else
#define lab_flow_log_line(tag, code, v) ((void)0)
#endif

static uint32_t s5_rd_u32le_flow(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void lab_log_ptp_op(uint16_t op, uint32_t p1, int handled) {
    if (!s_api || !s_api->log_str) return;
    if ((op & 0xFF00u) == 0x9D00u) return; /* DevLink */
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
#if LAB_FLOW_TRACE
    if (s_flow_log_len + 24u <= LAB_FLOW_LOG_CAP) {
        for (uint32_t i = 0u; i < 24u; ++i)
            s_flow_log[s_flow_log_len + i] = msg[i];
        s_flow_log_len += 24u;
        s_flow_log_dirty = 1u;
    }
#endif
    if (op == 0x1002u || op == 0x1003u) return; /* keep the 4 KiB ring log quiet */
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
        if (!s_ev_deferred && s_api && s_api->log_str)
            s_api->log_str((ev_code == LAB_PTP_EV_CAM_MODE) ? "[lab] C222 defer\n" : "[lab] C221 defer\n");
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
    if (s_api && s_api->log_str) {
        if (ev_code == LAB_PTP_EV_CAM_MODE)
            s_api->log_str((j10 == 1u) ? "[lab] C222 j10=1\n" : "[lab] C222 j10=2\n");
        else
            s_api->log_str((j10 == 1u) ? "[lab] C221 j10=1\n" : "[lab] C221 j10=2\n");
    }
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

static const uint16_t k_lab_ops[] = {
    /* Stock S5 V2.90 standard ops */
    0x1001u, 0x1002u, 0x1003u, 0x1004u, 0x1005u, 0x1006u, 0x1007u, 0x1008u, 0x1009u, 0x100Au,
    0x100Bu, 0x100Fu, 0x1014u, 0x1015u, 0x1016u, 0x101Bu,
    /* Lumix vendor: session/device, capability, rec/setup, live view, params */
    0x9102u, 0x9103u, 0x9104u, 0x9107u, 0x9108u,
    0x9401u, 0x9402u, 0x9403u, 0x9404u, 0x9405u, 0x9406u, 0x9408u, 0x9409u, 0x940Au, 0x940Bu,
    0x940Cu, 0x9412u, 0x9414u, 0x9415u, 0x9416u, 0x9419u, 0x9706u, 0x9707u,
};
static const uint16_t k_lab_events[] = {
    0x4004u, 0x4005u, 0x4006u, 0x4008u, 0x400Cu, 0xC108u, 0xC109u, 0xC101u, 0xC102u, 0xC103u,
    0xC104u, 0xC106u, 0xC107u, 0xC201u, 0xC202u, 0xC205u, 0xC212u, 0xC221u, 0xC222u,
};
static const uint16_t k_lab_formats[] = { 0x3001u, 0x3006u, 0x300Du, 0x3800u, 0x3801u, 0xB003u };

static uint32_t lab_write_u16_array(uint8_t *dst, const uint16_t *v, uint32_t n) {
    s5_wr_u32le(dst, n);
    for (uint32_t i = 0u; i < n; ++i) s5_wr_u16le(dst + 4u + i * 2u, v[i]);
    return 4u + n * 2u;
}

static uint32_t lab_build_device_info(uint8_t *out) {
    uint32_t p = 0u;
    s5_wr_u16le(out + p, 100u); p += 2u; /* StandardVersion = 1.00 */
    /* LUMIX Lab mode keeps the original compact reply (VendorExtID 6, 5 empty arrays, < 128 B) */
    s5_wr_u32le(out + p, s_flow_mode ? 0x1Cu : 6u); p += 4u; /* Flow: Panasonic (28), as stock */
    s5_wr_u16le(out + p, 100u); p += 2u; /* VendorExtensionVersion */
    p += lab_write_ptp_str(out + p, ""); /* VendorExtensionDesc */
    s5_wr_u16le(out + p, 0u);   p += 2u; /* FunctionalMode */
    /* Non-empty arrays: Apple ImageCaptureCore (LUMIX Flow on iOS) opens the PTP session itself
     * and treats a device advertising no operations as unusable (real-camera FLOW.LOG showed only
     * 1001 + 1002, then "This camera is not supported"). Lists = stock S5 V2.90 09_postboot5 @ 0xAA80C
     * plus the Lumix vendor ops LUMIX Flow / LUMIX Lab use. Total stays ~0x100 B (< 512 B single read). */
    if (s_flow_mode) {
        p += lab_write_u16_array(out + p, k_lab_ops, (uint32_t)(sizeof(k_lab_ops) / sizeof(k_lab_ops[0])));
        p += lab_write_u16_array(out + p, k_lab_events, (uint32_t)(sizeof(k_lab_events) / sizeof(k_lab_events[0])));
        s5_wr_u32le(out + p, 1u); s5_wr_u16le(out + p + 4u, 0x5001u); p += 6u; /* DeviceProps = {BatteryLevel} */
        s5_wr_u32le(out + p, 0u); p += 4u; /* CaptureFormats */
        p += lab_write_u16_array(out + p, k_lab_formats, (uint32_t)(sizeof(k_lab_formats) / sizeof(k_lab_formats[0])));
    } else {
        for (uint32_t i = 0u; i < 5u; ++i) { s5_wr_u32le(out + p, 0u); p += 4u; } /* C2208k.java ignores them */
    }
    p += lab_write_ptp_str(out + p, "Panasonic");
    p += lab_write_ptp_str(out + p, "DC-S9");
    p += lab_write_ptp_str(out + p, s_flow_mode ? "2.1" : "2.0"); /* LUMIX Flow needs DC-S9 >= 2.1 */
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
    /* 0x9116 (LUMIX Flow SetEventTypeFromCamera): the plugin takes the data and answers 2005.
     * OK made the iOS app crash-loop; stock sometimes never answers, which blocks every later
     * command. */
    if (op == 0x9116u && s_flow_mode) return 1;
    /* 0x9408/0x06000070 and 0x9402/0x02000210 stay with stock (2002): empty OK answers made the
     * iOS app crash-loop. */
    if ((op == 0x9402u || op == 0x9403u) && lab_is_style_rec_tag(p1)) return 1;
    /* AF group (LUMIX Flow): the plugin answers with AF Area = 225-area (6) only. For 1-Area (0),
     * Tracking (2) and 0xE the iOS app force-unwraps AF frame sizes that the S5 never sends and
     * traps on the first live view frame; 225-area draws no AF frame. The stock answer can't be
     * patched on the way out (it is not posted from 09_postboot5). */
    if (op == 0x9402u && p1 == 0x02000070u && s_flow_mode) return 1;
    if (op == 0x940Au || op == 0x940Bu) return 1;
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

/* LUMIX Flow GetLutInfo (0x53000011) layout, from the app's parser: u32 tag, u32 len, u8 count,
 * then exactly 41 x { u16 id, char name[256], u16, u16 } (262 B). Entries with an empty name are
 * skipped by the app. LUMIX Lab's 39 x 272 B layout is shorter than what Flow reads, and the iOS
 * app crashed right after this reply. */
#define LAB_FLOW_LUT_ENTRIES 41u
#define LAB_FLOW_LUT_ENTRY_SZ 262u
static uint32_t lab_flow_build_lut_info(uint8_t *out) {
    lab_lut_refresh(&s_lut);
    uint32_t body = 1u + LAB_FLOW_LUT_ENTRIES * LAB_FLOW_LUT_ENTRY_SZ;
    s5_wr_u32le(out + 0u, 0x53000011u);
    s5_wr_u32le(out + 4u, body);
    out[8] = (uint8_t)LAB_FLOW_LUT_ENTRIES;
    uint32_t pos = 9u;
    for (uint32_t i = 0u; i < LAB_FLOW_LUT_ENTRIES; ++i) {
        uint8_t *e = out + pos;
        for (uint32_t z = 0u; z < LAB_FLOW_LUT_ENTRY_SZ; ++z) e[z] = 0u;
        s5_wr_u16le(e + 0u, (uint16_t)i);
        if (i < LAB_LUT_MAX_SLOTS && s_lut.slots[i].used)
            lab_copy_str((char *)(e + 2u), 256u, s_lut.slots[i].name, LAB_LUT_NAME_CAP);
        pos += LAB_FLOW_LUT_ENTRY_SZ;
    }
    return pos;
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
    } else if (s_flow_mode && p1 == 0x12000023u) {
        /* ISO auto: u32 0xFFFFFFFF = AUTO */
        s5_wr_u32le(pay + 0u, 0x12000023u);
        s5_wr_u32le(pay + 4u, 4u);
        s5_wr_u32le(pay + 8u, 0xFFFFFFFFu);
        plen = 12u;
    } else if (s_flow_mode && (p1 == 0x51000020u || p1 == 0x51000021u)) {
        /* FlowState (+ FlowStorageStatus 0 for GetAll) */
        s5_wr_u32le(pay + 0u, 0x51000021u);
        s5_wr_u32le(pay + 4u, 2u);
        s5_wr_u16le(pay + 8u, s_flow_state);
        plen = 10u;
        if (p1 == 0x51000020u) {
            s5_wr_u32le(pay + 10u, 0x51000022u);
            s5_wr_u32le(pay + 14u, 2u);
            s5_wr_u16le(pay + 18u, 0u);
            plen = 20u;
        }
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
    } else if (p1 == 0x53000011u && s_flow_mode) {
        plen = lab_flow_build_lut_info(pay);
    } else if (p1 == 0x53000011u) {
        plen = lab_lut_build_info_list(&s_lut, pay, LAB_TX_STREAM_CHUNK - 12u);
    } else if (s_flow_mode && p1 >= 0x51000040u && p1 <= 0x51000042u) {
        /* Flow volume: u8 values. MaxVolume 15, NowVolume 8 (GetAll carries both) */
        uint32_t o = 0u;
        for (uint32_t t = 0x51000041u; t <= 0x51000042u; ++t) {
            if (p1 != 0x51000040u && p1 != t) continue;
            s5_wr_u32le(pay + o + 0u, t);
            s5_wr_u32le(pay + o + 4u, 1u);
            pay[o + 8u] = (t == 0x51000041u) ? 15u : 8u;
            o += 9u;
        }
        plen = o;
    } else if (p1 == 0x53000016u) {
        plen = lab_lut_build_disp_setting(&s_lut, pay, 1024u);
    } else if (p1 == 0x53000021u) {
        s5_wr_u32le(pay + 0u, 0x53000021u);
        s5_wr_u32le(pay + 4u, 2u);
        s5_wr_u16le(pay + 8u, 0u);
        plen = 10u;
    } else if (p1 == 0x0D800012u) {
        plen = lab_style_build_lv_qual_list(pay, 64u);
        if (s_flow_mode && plen >= 16u) s5_wr_u16le(pay + 14u, 360u); /* Flow: the S5 live view JPEG is 640x360 */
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

    /* trace: what the app wrote (D:<op> v=<u32 after tag+len, or the length>) */
    lab_flow_log_line('D', op, (len >= 12u) ? s5_rd_u32le_flow(pay + 8u) : len);

    if (s_rx_overflow) {
        lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }

    if (op == 0x9116u) {
        lab_reply_now((uint16_t)0x2005u, 0, 0u); /* OperationNotSupported, like stock */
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
            if (s_enable_ble)
                lab_ble_set_active(&s_ble, 1, 1u);
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;
        }
        if (p1 == 0x53000033u && len >= 9u) {
            /* ConnectedDeviceNameNotify: u32 tag, u32 33, u8[33] phoneModelAscii */
            lab_copy_str(s_ble.paired_phone, sizeof(s_ble.paired_phone),
                         (const char *)(pay + 8u), len - 8u);
            s_kv_dirty_pair = 1u;
            /* Pairing & USB handshake succeeded — release /dev/stpbt cleanly! */
            if (s_ble.bt_active)
                lab_ble_set_active(&s_ble, 0, 0u);
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;
        }
        if (p1 >= 0x53000013u && p1 <= 0x53000016u) {
            int rc = lab_lut_handle_set_param(&s_lut, p1, pay, len);
            lab_reply_now((rc == 0) ? S5_PTP_RC_OK : S5_PTP_RC_INVALID_PARAM, 0, 0u);
            return;
        }
        if (p1 == 0x51000021u && len >= 10u) {
            /* LUMIX Flow FlowState: remember it. No 0xC218 LuxFlowChangeInfo: the iOS app crashes on it. */
            s_flow_state     = (uint16_t)(pay[8] | (pay[9] << 8));
            lab_flow_log_line('F', 0x0021u, s_flow_state);
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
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
    /* 0x940B SetSetupInfo (TimeSetting / HomeSetting) */
    lab_reply_now(S5_PTP_RC_OK, 0, 0u);
}

/* ---------------------------------------------------------------------------
 * LUMIX Flow live view frame conversion (stock 0x9706 GetLiveViewData -> Flow layout)
 *
 * S5 frame (captured from a real S5 via macOS ImageCaptureCore):
 *   blocks { u32 tag, u32 len, u8 body[len] }, next = this + 8 + len, tags 0x17000000..05,
 *   body starts with u32 0x00010001; JPEG at absolute offset (0x17000001), size+12 (0x17000002).
 * Flow parser (checked in the app's raw bytecode): same length rule as the S5, LevelInfo read as
 *   fixed 16 bytes, then it REQUIRES AudioLevel(06), Pts(07), RecordStateInfo(08). The S5 has 18
 *   unrelated bytes there instead.
 * Normal path: the whole frame is rebuilt into the plugin's TX buffer, keeping the S5 histogram.
 * Fallback: the header is rewritten in place (empty histogram, 152 B) and zero-padded up to the
 *   JPEG, so the JPEG and the total length stay where the stock firmware put them.
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t       jpg_off, jpg_sz;
    const uint8_t *hist;      /* S5 histogram body after its u32 0x00010001 */
    uint32_t       hist_len;
    uint16_t       rot, lv_a, lv_b;
} LabLvInfo;

#define LAB_LV_HDR_FIXED  140u  /* Flow header size without the histogram body */
#define LAB_LV_HIST_EMPTY 12u   /* flag, int, count = 0 */

static int lab_lv_parse(const uint8_t *p, uint32_t plen, LabLvInfo *f) {
    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < sizeof(*f); ++i) ((uint8_t *)f)[i] = 0u;
    if (plen < 64u || s5_rd_u32le_flow(p) != 0x17000000u) return -1;
    for (uint32_t n = 0u; n < 12u && pos + 12u <= plen; ++n) {
        uint32_t tag = s5_rd_u32le_flow(p + pos);
        uint32_t len = s5_rd_u32le_flow(p + pos + 4u);
        const uint8_t *b = p + pos + 8u;
        if ((tag >> 24) != 0x17u || len > plen - pos - 8u) break;
        if (tag == 0x17000001u && len >= 8u) f->jpg_off = s5_rd_u32le_flow(b + 4u);
        if (tag == 0x17000002u && len >= 8u) f->jpg_sz = s5_rd_u32le_flow(b + 4u);
        if (tag == 0x17000003u && len >= 4u + LAB_LV_HIST_EMPTY && len <= 4u + LAB_LV_HIST_EMPTY + 256u) {
            f->hist = b + 4u; f->hist_len = len - 4u;
        }
        if (tag == 0x17000004u && len >= 6u) f->rot = (uint16_t)(b[4] | (b[5] << 8));
        if (tag == 0x17000005u && len >= 8u) {
            f->lv_a = (uint16_t)(b[4] | (b[5] << 8));
            f->lv_b = (uint16_t)(b[6] | (b[7] << 8));
        }
        pos += 8u + len;
    }
    if (f->jpg_sz < 12u || f->jpg_off > plen || f->jpg_sz - 12u > plen - f->jpg_off) return -2;
    if (p[f->jpg_off] != 0xFFu || p[f->jpg_off + 1u] != 0xD8u) return -3;
    return 0;
}

static uint8_t *lab_lv_put_hdr(uint8_t *o, uint32_t tag, uint32_t body_len) {
    s5_wr_u32le(o + 0u, tag);
    s5_wr_u32le(o + 4u, 4u + body_len); /* len = bytes after the len field (u32 0x00010001 + body) */
    s5_wr_u32le(o + 8u, 0x00010001u);
    return o + 12u;
}

/* Writes the Flow header (LAB_LV_HDR_FIXED + hist_len bytes); hist must not overlap o. */
static uint8_t *lab_lv_write_hdr(uint8_t *o, uint32_t jpg_off, const LabLvInfo *f,
                                 const uint8_t *hist, uint32_t hist_len) {
    o = lab_lv_put_hdr(o, 0x17000000u, 0u);
    o = lab_lv_put_hdr(o, 0x17000001u, 4u); s5_wr_u32le(o, jpg_off);   o += 4u;
    o = lab_lv_put_hdr(o, 0x17000002u, 4u); s5_wr_u32le(o, f->jpg_sz); o += 4u;
    o = lab_lv_put_hdr(o, 0x17000003u, hist_len);
    for (uint32_t i = 0u; i < hist_len; ++i) o[i] = hist[i];
    o += hist_len;
    o = lab_lv_put_hdr(o, 0x17000004u, 2u); s5_wr_u16le(o, f->rot); o += 2u;
    o = lab_lv_put_hdr(o, 0x17000005u, 4u);
    s5_wr_u16le(o + 0u, f->lv_a); s5_wr_u16le(o + 2u, f->lv_b); o += 4u;
    /* Mic levels are 1-based meter blocks (Flow draws level-1); 0 becomes index -1 and the iOS
     * app traps. 1 = lowest, empty meter. */
    o = lab_lv_put_hdr(o, 0x17000006u, 8u);
    for (uint32_t i = 0u; i < 4u; ++i) s5_wr_u16le(o + i * 2u, 1u);
    o += 8u;
    o = lab_lv_put_hdr(o, 0x17000007u, 8u);                     /* Pts, 30 fps steps */
    s5_wr_u32le(o + 0u, s_lv_frames * 33333u); s5_wr_u32le(o + 4u, 0u); o += 8u;
    o = lab_lv_put_hdr(o, 0x17000008u, 2u); s5_wr_u16le(o, 0u); o += 2u; /* RecordState */
    s_lv_frames++;
    return o;
}

/* Full rebuild into dst (separate buffer): new header with the S5 histogram, then the JPEG. */
static int lab_lv_rebuild_into(const uint8_t *src, uint32_t slen, uint8_t *dst, uint32_t cap) {
    LabLvInfo f;
    int rc = lab_lv_parse(src, slen, &f);
    if (rc < 0) return rc;
    if (!f.hist) return -4;
    uint32_t jlen = f.jpg_sz - 12u;
    uint32_t hdr  = (LAB_LV_HDR_FIXED + f.hist_len + 3u) & ~3u;
    if (hdr + jlen > cap) return -5;
    uint8_t *o = lab_lv_write_hdr(dst, hdr, &f, f.hist, f.hist_len);
    while (o < dst + hdr) *o++ = 0u;
    const uint8_t *js = src + f.jpg_off;
    for (uint32_t i = 0u; i < jlen; ++i) o[i] = js[i];
    return (int)(hdr + jlen);
}

/* In-place fallback: header with an empty histogram, padded up to the unchanged JPEG offset. */
static int lab_lv_convert(uint8_t *p, uint32_t plen) {
    LabLvInfo f;
    int rc = lab_lv_parse(p, plen, &f);
    if (rc < 0) return rc;
    if (f.jpg_off < LAB_LV_HDR_FIXED + LAB_LV_HIST_EMPTY) return -6;
    uint8_t hist[LAB_LV_HIST_EMPTY] = { 0u };
    if (f.hist) for (uint32_t i = 0u; i < 4u; ++i) hist[i] = f.hist[i]; /* keep the S5 flag */
    else hist[0] = 1u;
    uint8_t *o = lab_lv_write_hdr(p, f.jpg_off, &f, hist, LAB_LV_HIST_EMPTY);
    while (o < p + f.jpg_off) *o++ = 0u;
    return (int)f.jpg_off;
}

static void lab_lv_flush(const void *buf, uint32_t len) {
    if (s_api && s_api->dcache_clean) s_api->dcache_clean((uint32_t)(uintptr_t)buf, len);
    ((usb_dcache_clean_fn)(uintptr_t)(S5_VA_USB_DCACHE_CLEAN | 1u))();
}

static void lab_lv_fix_req(volatile S5PtpXferReq *req) {
    if (!req || req->buf_va == 0u || req->len < 76u) return;
    uint8_t *buf = (uint8_t *)(uintptr_t)req->buf_va;
    uint32_t len = req->len;
    uint32_t off = 0u;
    if (s5_rd_u32le_flow(buf) != 0x17000000u) {
        if (s5_rd_u32le_flow(buf + 12u) != 0x17000000u) {
            if (s_lv_frames < 4u) lab_flow_log_line('V', 0xFFFFu, s5_rd_u32le_flow(buf));
            return;
        }
        off = 12u; /* buffer starts with the PTP data container header */
    }
    if (off == 12u && req->is_last) {
        uint8_t *tx = (uint8_t *)lab_get_tx_buf();
        if (tx && tx != buf) {
            int n = lab_lv_rebuild_into(buf + 12u, len - 12u, tx + 12u, LAB_TX_USB_SLICE - 12u);
            if (n > 0) {
                for (uint32_t i = 0u; i < 12u; ++i) tx[i] = buf[i];
                s5_wr_u32le(tx, 12u + (uint32_t)n); /* container length */
                lab_lv_flush(tx, 12u + (uint32_t)n);
                req->buf_va = (uint32_t)(uintptr_t)tx;
                req->len    = 12u + (uint32_t)n;
                if (s_lv_frames < 4u) lab_flow_log_line('W', (uint16_t)n, len);
                return;
            }
            if (s_lv_frames < 4u) lab_flow_log_line('X', 0u, (uint32_t)n);
        }
    }
    int rc = lab_lv_convert(buf + off, len - off);
    if (rc > 0) lab_lv_flush(buf, off + (uint32_t)rc);
    if (s_lv_frames < 4u) lab_flow_log_line('V', (uint16_t)off, (uint32_t)rc);
}

/* The stock firmware posts the 0x9706 Bulk-IN data (0x9C039) from these call sites in
 * 09_postboot5 (bl 0x07748334 right after loading 0x0009C039 + &TX_REQ). That message is consumed
 * by the USB TX side, not by the 0x07F6943E dispatcher, so the PTP hook never sees stock data. We
 * hook the posting calls themselves and rewrite the first 0x9706 chunk just before it is queued. */
typedef int (*lab_post7_fn)(uint32_t, void *, uint32_t, uint32_t, uint32_t, uint32_t, void *);
#define LAB_TXPOST_SITES 7u
static const uint32_t k_txpost_site[LAB_TXPOST_SITES] = {
    0x07F78F44u, 0x07F790D8u, 0x07F80866u, 0x07F80C26u, 0x07F81008u, 0x07F82722u, 0x07F82970u,
};
static const uint32_t k_txpost_stock[LAB_TXPOST_SITES] = {
    0xD9F6F7CFu, 0xD92CF7CFu, 0xDD65F7C7u, 0xDB85F7C7u, 0xD994F7C7u, 0xDE07F7C5u, 0xDCE0F7C5u,
};
static lab_post7_fn s_next_txpost[LAB_TXPOST_SITES];
static S5HookId     s_hk_txpost[LAB_TXPOST_SITES] = {
    S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID,
    S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID,
};

static void lab_stock_data_in(void *param) {
    if (!param || !s_flow_mode || s_active_op != 0u || s_stock_op != 0x9706u || !s_lv_first) return;
    s_lv_first = 0u;
    lab_lv_fix_req((volatile S5PtpXferReq *)param);
}

static int lab_txpost_common(uint32_t i, uint32_t a0, void *a1, uint32_t a2, uint32_t a3,
                             uint32_t mid, uint32_t typ, void *param) {
    if (mid == S5_PTP_MSG_TX_DATA_IN) lab_stock_data_in(param);
    lab_post7_fn nx = s_next_txpost[i] ? s_next_txpost[i] : (lab_post7_fn)(uintptr_t)(S5_VA_RTOS_POST_MSG | 1u);
    return nx(a0, a1, a2, a3, mid, typ, param);
}
#define LAB_TXPOST_WRAP(n) \
    static int lab_txpost_##n(uint32_t a0, void *a1, uint32_t a2, uint32_t a3, \
                              uint32_t mid, uint32_t typ, void *param) { \
        return lab_txpost_common(n##u, a0, a1, a2, a3, mid, typ, param); \
    }
LAB_TXPOST_WRAP(0) LAB_TXPOST_WRAP(1) LAB_TXPOST_WRAP(2) LAB_TXPOST_WRAP(3)
LAB_TXPOST_WRAP(4) LAB_TXPOST_WRAP(5) LAB_TXPOST_WRAP(6)
static void *const k_txpost_fn[LAB_TXPOST_SITES] = {
    (void *)lab_txpost_0, (void *)lab_txpost_1, (void *)lab_txpost_2, (void *)lab_txpost_3,
    (void *)lab_txpost_4, (void *)lab_txpost_5, (void *)lab_txpost_6,
};

static void lab_handle_ptp_msg(S5PtpMsg *msg) {
    if (!s_enable_lab || s_deinited || !msg || msg->type != 4u) {
        if (s_next_ptp) s_next_ptp(msg);
        return;
    }

    uint32_t mid = msg->msg_id;
    S5PtpHdr *cmd = lab_cmd_hdr();

#if LAB_FLOW_TRACE
    /* Log every PTP response the camera sends (R:<response code> v=<param1>), whether the plugin
     * or the stock firmware produced it. Header @ 0x0C2232E0 is static RAM. */
    if (mid == S5_PTP_MSG_RESP_DONE) {
        const S5PtpHdr *rsp = lab_resp_hdr();
        if (rsp->type == 3u && !(s_stock_op == 0x9706u && s_lv_frames > 3u))
            lab_flow_log_line('R', rsp->opcode, (rsp->length > 12u) ? rsp->param[0] : 0u);
    } else if (mid != S5_PTP_MSG_CMD && mid != S5_PTP_MSG_DATA_RX_A && mid != S5_PTP_MSG_DATA_RX_B &&
               mid != S5_PTP_MSG_DATA_DONE && mid != S5_PTP_MSG_TX_DATA_IN && mid != S5_PTP_MSG_TX_RESP &&
               mid != S5_PTP_MSG_ARM_DATA_OUT) {
        lab_flow_log_line('M', (uint16_t)mid, mid); /* unexpected queue message (e.g. reset/cancel) */
    }
#endif

    if (s_ev_deferred)
        lab_send_intr_event(s_ev_code, s_ev_j10, s_ev_j11, s_ev_j12);

    /* Stock 0x9706 live view frame on its way out: rewrite the header into Flow's layout */
    if (mid == S5_PTP_MSG_TX_DATA_IN) lab_stock_data_in((void *)(uintptr_t)msg->param);

    /* 1. New PTP Command arrival (0x0009C037) */
    if (mid == S5_PTP_MSG_CMD) {
        uint16_t op = cmd->opcode;
        lab_close_tx_stream(); /* Release any abandoned Bulk-IN file FD before new command */
        if (op != 0x9924u && op != 0x9923u && s_lut.up_pending && (!s_http || !s_http->lut_rx_active))
            lab_lut_cancel_upload(&s_lut);
        int handled = lab_is_handled_opcode(op, cmd->param[0]);
        s_stock_op = handled ? 0u : op;
        s_lv_first = 1u;
        /* 0x9706 comes ~30x per second: log only the first few */
        if (op != 0x9706u || s_lv_frames < 3u)
            lab_log_ptp_op(op, cmd->param[0], handled);
        if (!handled) {
            s_active_op = 0u;
            s_phase     = LAB_PH_IDLE;
            if (s_next_ptp) s_next_ptp(msg);
            return;
        }

        s_ptp_cmds++;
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
            /* LumixGetSetupInfo (0x0800001C LocationInformationSetting -> gps=0) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            s5_wr_u32le(pay + 0u, s_cmd_snap.param[0]);
            s5_wr_u32le(pay + 4u, 2u);
            s5_wr_u16le(pay + 8u, 0u);
            lab_send_data_in_single(10u, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9402u: {
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            if (s_cmd_snap.param[0] == 0x02000070u) {
                uint32_t n = lab_tlv_u16(pay, 0u, 2048u, 0x02000072u, 6u); /* AFArea = Point225 */
                lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
                return;
            }
            uint32_t n = lab_style_handle_get_rec(&s_style, s_cmd_snap.param[0], pay, 2048u);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9415u:
        case 0x9116u: /* SetEventTypeFromCamera: take the data, answer 2005 */
        case 0x940Bu:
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
            s_gal.cur_slot = (s_cmd_snap.param[0] == 2u) ? 1u : 0u;
            s_gal.scanned_slot = 0xFFu;
            lab_reply_now(S5_PTP_RC_OK, 0, 0u);
            return;

        case 0x9912u: { /* LumixGalleryGetListCount (param[1..2] = optional YYYYMMDD filter) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint32_t cnt = lab_gal_count_filtered(&s_gal, s_cmd_snap.param[1], s_cmd_snap.param[2]);
            s5_wr_u32le(pay, cnt);
            lab_send_data_in_single(4u, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9913u: { /* LumixGalleryGetInfoList (601 B/entry; param[3..4] = optional YYYYMMDD) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
            uint32_t n = lab_gal_build_info_list(&s_gal, s_cmd_snap.param[0],
                                                 s_cmd_snap.param[1],
                                                 s_cmd_snap.param[3], s_cmd_snap.param[4],
                                                 0, pay, LAB_TX_STREAM_CHUNK - 12u);
            lab_send_data_in_single(n, S5_PTP_RC_OK, 0, 0u);
            return;
        }
        case 0x9931u: { /* LumixSelectTransferGetInfoList (596 B/entry) */
            if (!pay) { lab_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u); return; }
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
            lab_gal_scan(&s_gal, 0);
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
        int do_c221 = s_fire_c221_next;
        int do_c222 = s_fire_c222_next;
        uint32_t j10 = s_c221_j10;
        uint32_t m10 = s_c222_j10;
        s_fire_c221_next = 0u;
        s_fire_c222_next = 0u;
        s_active_op      = 0u;
        s_phase          = LAB_PH_IDLE;
        if (s_next_ptp) s_next_ptp(msg);
        if (do_c221) lab_send_event_c221(j10);
        if (do_c222) {
            uint32_t hw = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
            if (hw != 0u && m10 == 1u) {
                /* Real HW: delay 0xC222(1) ~450 ms so CameraGalleryActivity finishes
                 * onCreate/registerReceiver (MainActivity.I ignores it if on CameraFragment!) */
                s_c222_fire_ms = hw + 450u;
                s_c222_armed   = 1u;
            } else {
                lab_send_intr_event(LAB_PTP_EV_CAM_MODE, m10, 0u, 0u);
            }
        }
        return;
    }

    if (s_next_ptp) s_next_ptp(msg);
}

/* ============================================================================
 * 09_postboot5 USB PID (0x2387), Model ("DC-S9") & PTP Hook Management
 * ============================================================================ */

static uint32_t lab_spoof_pid(uint32_t pid) {
    if (s_enable_lab && !s_deinited && pid == 0x2382u) {
        uint32_t out = s_flow_mode ? LAB_USB_PID_DCS9_FLOW : LAB_USB_PID_DCS9;
        uint32_t hw = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
        lab_flow_log_line('P', (uint16_t)out, hw); /* USB (re)enumeration marker: PID + ms timestamp */
        (void)hw;
        return out;
    }
    return pid;
}

static uint32_t lab_hook_pid_a(void) {
    return lab_spoof_pid(s_next_pid_a ? s_next_pid_a() : 0x2382u);
}

static uint32_t lab_hook_pid_b(void) {
    return lab_spoof_pid(s_next_pid_b ? s_next_pid_b() : 0x2382u);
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

static void lab_ensure_hooks(void) {
    if (!s_api || s_deinited) return;
    /* Wait until 09_postboot5 is resident in RAM */
    if (s5_mmio_rd32(VA_PB5_PID_CALL_A) == PB5_PID_CALL_A_STOCK && s_hk_pid_a == S5_HOOK_INVALID_ID) {
        (void)s_api->hook_bl(VA_PB5_PID_CALL_A, (void *)lab_hook_pid_a, &s_hk_pid_a, (void **)&s_next_pid_a);
    }
    if (s5_mmio_rd32(VA_PB5_PID_CALL_B) == PB5_PID_CALL_B_STOCK && s_hk_pid_b == S5_HOOK_INVALID_ID) {
        (void)s_api->hook_bl(VA_PB5_PID_CALL_B, (void *)lab_hook_pid_b, &s_hk_pid_b, (void **)&s_next_pid_b);
    }
    /* Chained BL hook on 0x07F6943E: wait until Core DevLink claims stock BL first
     * so s5_devlink_poll_heal() never misses 09_postboot5 reload/dram_sleep wake! */
    uint32_t w_ptp = s5_mmio_rd32(S5_VA_PTP_MSG_CALLSITE);
    if (s_hk_ptp == S5_HOOK_INVALID_ID && w_ptp != 0u && w_ptp != 0xFFFFFFFFu) {
        static uint8_t s_ptp_wait_ticks = 0u;
        if (w_ptp != S5_PTP_MSG_CALLSITE_STOCK || s_ptp_wait_ticks >= 4u) {
            (void)s_api->hook_bl(S5_VA_PTP_MSG_CALLSITE, (void *)lab_handle_ptp_msg, &s_hk_ptp, (void **)&s_next_ptp);
            s_ptp_wait_ticks = 0u;
        } else {
            s_ptp_wait_ticks++;
        }
    }
    if (s5_mmio_rd32(VA_PB5_USB_EVT_CALL) == PB5_USB_EVT_CALL_STOCK && s_hk_usb_evt == S5_HOOK_INVALID_ID) {
        (void)s_api->hook_bl(VA_PB5_USB_EVT_CALL, (void *)lab_hook_usb_evt, &s_hk_usb_evt, (void **)&s_next_usb_evt);
    }
    if (s5_mmio_rd32(VA_PB5_USB_OUT_DONE_CALL) == PB5_USB_OUT_DONE_STOCK && s_hk_usb_out == S5_HOOK_INVALID_ID) {
        (void)s_api->hook_bl(VA_PB5_USB_OUT_DONE_CALL, (void *)lab_hook_usb_out_done, &s_hk_usb_out, (void **)&s_next_usb_out);
    }
    for (uint32_t i = 0u; i < LAB_TXPOST_SITES; ++i) {
        if (s_hk_txpost[i] == S5_HOOK_INVALID_ID && s5_mmio_rd32(k_txpost_site[i]) == k_txpost_stock[i])
            (void)s_api->hook_bl(k_txpost_site[i], k_txpost_fn[i], &s_hk_txpost[i], (void **)&s_next_txpost[i]);
    }
#if LAB_FLOW_TRACE
    {
        static uint32_t s_txpost_logged = 0xFFu;
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < LAB_TXPOST_SITES; ++i) n += (s_hk_txpost[i] != S5_HOOK_INVALID_ID) ? 1u : 0u;
        if (n != s_txpost_logged) { s_txpost_logged = n; lab_flow_log_line('K', (uint16_t)n, 0x9C039u); }
    }
#endif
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
        if (s_api->log_str) s_api->log_str("[lab] KV pair saved!\n");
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
static void lab_hook_heartbeat(void) {
    if (s_next_heartbeat) s_next_heartbeat();
    if ((!s_enable_lab && !s_enable_ap) || s_deinited) return;

    uint32_t hw = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;

    /* Fire delayed 0xC222(j10=1) promptly once ~450 ms elapses after 0x9918(1) */
    if (s_c222_armed && hw != 0u && (int32_t)(hw - s_c222_fire_ms) >= 0) {
        s_c222_armed = 0u;
        lab_send_intr_event(LAB_PTP_EV_CAM_MODE, s_c222_j10, 0u, 0u);
    }

    /* Route C: phone wrote BLE ACTION_MODE -> immediately spin up ap0 + HTTPS :443 */
    if (s_ble.ap_req_pending) {
        s_ble.ap_req_pending = 0u;
        if (!s_enable_ap) {
            if (lab_apply_ap(1) == 0)
                s_enable_ap = 1;
        } else if (!s_http) {
            s_http = lab_http_start(s_api, &s_gal, &s_lut);
        }
    }

    if (hw != 0u && (hw - s_hb_last_ms) < 500u) return;
    s_hb_last_ms = hw;

    lab_persist_pair_if_dirty();
#if LAB_FLOW_TRACE
    if (s_flow_log_dirty && s_phase == LAB_PH_IDLE && s_api && s_api->file_write_all) {
        s_flow_log_dirty = 0u;
        (void)s_api->file_write_all("A:\\FLOW.LOG", s_flow_log, s_flow_log_len);
    }
#endif
    if (s_enable_lab)
        lab_ensure_hooks();

    /* Notify BLE peer once standalone ap0 (192.168.54.1) is ready */
    if (s_enable_ap && s_ble.ble_connected && !s_ble.ap_notified &&
        s_api && s_api->net_get_status) {
        S5NetStatus nst;
        if (s_api->net_get_status(&nst) == 0 && nst.wifi_up)
            lab_ble_notify_ap_ready(&s_ble);
    }
}

/* ============================================================================
 * Teardown (Hot-Unload deinit + Warm-Reboot dram_sleep)
 * ============================================================================ */

static int lab_apply_ap(int enable) {
    if (!s_api || !s_api->net_wifi_ctrl) return -1;
    if (enable) {
        if (!s_ap_net_held && s_api->net_set_enabled) {
            if (s_api->net_set_enabled(1) != S5_NET_OK)
                return -1;
            s_ap_net_held = 1u;
        }
        S5NetWifiCtrlReq req;
        s5_gatt_memset(&req, 0u, (uint32_t)sizeof(req));
        req.mode    = S5_NET_WIFI_MODE_AP;
        req.channel = s_ap_5g ? 36u : 6u;
        if (s_ble.wpa2_requested) req.flags |= S5_NET_WIFI_F_WPA2_ONLY;
        req.ipv4_be = 0x0136A8C0u; /* 192.168.54.1 */
        lab_copy_str(req.ssid, sizeof(req.ssid), s_ble.wifi_ssid, 15u);
        lab_copy_str(req.psk,  sizeof(req.psk),  s_ble.wifi_psk, 11u);
        if (s_api->net_wifi_ctrl(&req) != S5_NET_OK) {
            (void)lab_apply_ap(0);
            return -2;
        }
        if (!s_http) {
            s_http = lab_http_start(s_api, &s_gal, &s_lut);
            if (!s_http) {
                (void)lab_apply_ap(0);
                return -3;
            }
        }
        if (s_enable_ble && !s_ble.bt_active) {
            s_ble.sd2_present = (uint8_t)lab_probe_sd_present('B');
            lab_ble_set_active(&s_ble, 1, s_ble.has_paired_uuid ? 0u : 1u);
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
        /* Also stop BLE when shutting down standalone AP so a single toggle OFF
         * releases s5_net refcount to 0 -> netdevstop -> MT6630 HW power OFF,
         * allowing immediate conflict-free switch to stock Panasonic Wi-Fi!
         * (s_enable_ble remains persisted ON for the next AP start.) */
        lab_ble_set_active(&s_ble, 0, 0u);
        if (s_ap_net_held && s_api->net_set_enabled) {
            s_ap_net_held = 0u;
            (void)s_api->net_set_enabled(0);
        }
        return 0;
    }
}

static void lab_restore_all(void) {
    s_c222_armed    = 0u;
    s_ev_deferred   = 0u;
    lab_close_tx_stream();
    lab_lut_cancel_upload(&s_lut);
    lab_http_stop(&s_http);
    lab_gal_free(&s_gal);
    if (s_enable_ap || s_ap_net_held) {
        (void)lab_apply_ap(0);
        s_enable_ap = 0;
    }
    lab_ble_set_active(&s_ble, 0, 0u);
    lab_apply_model_spoof(0);
    if (s_api && s_api->hook_remove) {
        if (s_hk_heartbeat != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_heartbeat); s_hk_heartbeat = S5_HOOK_INVALID_ID; }
        if (s_hk_usb_out   != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_usb_out);   s_hk_usb_out   = S5_HOOK_INVALID_ID; }
        if (s_hk_usb_evt   != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_usb_evt);   s_hk_usb_evt   = S5_HOOK_INVALID_ID; }
        if (s_hk_ptp       != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_ptp);       s_hk_ptp       = S5_HOOK_INVALID_ID; }
        for (uint32_t i = 0u; i < LAB_TXPOST_SITES; ++i) {
            if (s_hk_txpost[i] != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_txpost[i]); s_hk_txpost[i] = S5_HOOK_INVALID_ID; }
        }
        if (s_hk_pid_b     != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_pid_b);     s_hk_pid_b     = S5_HOOK_INVALID_ID; }
        if (s_hk_pid_a     != S5_HOOK_INVALID_ID) { (void)s_api->hook_remove(s_hk_pid_a);     s_hk_pid_a     = S5_HOOK_INVALID_ID; }
    }
    s_next_heartbeat = 0;
    s_next_usb_out   = 0;
    s_next_usb_evt   = 0;
    s_next_ptp       = 0;
    s_next_pid_a     = 0;
    s_next_pid_b     = 0;
}

static void lab_deinit(void) {
    if (s_deinited) return;
    s_deinited = 1u;
    /* NOTE: Core invokes s5_plugin_deinit_all() -> lab_deinit() on both hot-unload
     * and power-off dram_sleep (after SD FS unmount). NEVER flush KV / write SD here;
     * pairing state is already persisted every 500 ms from lab_hook_heartbeat(). */
    lab_restore_all();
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

static void lab_set_enable(void *ctx, int32_t new_val) {
    (void)ctx;
    s_enable_lab = new_val ? 1 : 0;
    lab_ensure_hooks();
    int from_ui = (s_api && s_api->ui_is_open && s_api->ui_is_open()) ? 1 : 0;
    if (from_ui && s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) {
        (void)s_api->kv_set_i32(s_kv, "en_lab", s_enable_lab);
        if (s_api->kv_flush) (void)s_api->kv_flush();
    }
    if (s_enable_lab && s_enable_ble) {
        /* Only open /dev/stpbt on interactive UI toggle (never silently on boot
         * during S5_DEVKIT.CFG restore, which collides with stock ./mtkbt!). */
        if (from_ui && !s_ble.has_paired_uuid)
            lab_ble_set_active(&s_ble, 1, 1u);
    } else {
        lab_ble_set_active(&s_ble, 0, 0u);
    }
    if (from_ui) {
        s_api->ui_invalidate();
        s_api->ui_toast(s_enable_lab ? "LUMIX Lab已开(重插USB生效)" : "已恢复原厂USB/DevLink", 1600u);
    }
}

static void lab_set_ble(void *ctx, int32_t new_val) {
    (void)ctx;
    s_enable_ble = new_val ? 1 : 0;
    int from_ui = (s_api && s_api->ui_is_open && s_api->ui_is_open()) ? 1 : 0;
    if (s_enable_lab && s_enable_ble) {
        if (from_ui)
            lab_ble_set_active(&s_ble, 1, s_ble.has_paired_uuid ? 0u : 1u);
    } else {
        lab_ble_set_active(&s_ble, 0, 0u);
    }
    if (from_ui)
        s_api->ui_invalidate();
}

static void lab_set_flow_mode(void *ctx, int32_t new_val) {
    (void)ctx;
    s_flow_mode = new_val ? 1 : 0;
    lab_flow_log_line('T', (uint16_t)s_flow_mode, (uint32_t)new_val); /* trace: Flow toggle */
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        if (s_kv != S5_KV_INVALID_HANDLE && s_api->kv_set_i32) {
            (void)s_api->kv_set_i32(s_kv, "en_flow", s_flow_mode);
            if (s_api->kv_flush) (void)s_api->kv_flush();
        }
        if (s_api->ui_toast)
            s_api->ui_toast(s_flow_mode ? "LUMIX Flow模式(重插USB生效)" : "LUMIX Lab模式(重插USB生效)", 1600u);
        s_api->ui_invalidate();
    }
}

static void lab_set_ap(void *ctx, int32_t new_val) {
    (void)ctx;
    int want = new_val ? 1 : 0;
    int rc = lab_apply_ap(want);
    if (want && rc != 0) {
        s_enable_ap = 0;
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            s_api->ui_invalidate();
            s_api->ui_toast("热点启动失败(需NET底座)", 1800u);
        }
        return;
    }
    s_enable_ap = want;
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (s_enable_ap) {
            char msg[48];
            uint32_t mp = 0u;
            msg[0] = '\0';
            lab_append_str(msg, &mp, sizeof(msg), s_ap_5g ? "5G热点: " : "2.4G热点: ");
            lab_append_str(msg, &mp, sizeof(msg), s_ble.wifi_ssid);
            s_api->ui_toast(msg, 1800u);
        } else {
            s_api->ui_toast("独立热点已关闭", 1800u);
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
    s_ap_5g = new_val ? 1 : 0;
    int ap_ok = 1;
    if (s_enable_ap && lab_apply_ap(1) != 0) {
        s_enable_ap = 0;
        ap_ok = 0;
    }
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (!ap_ok)
            s_api->ui_toast("频段切换失败，热点已关闭", 1800u);
        else
            s_api->ui_toast(s_ap_5g ? "已切至5GHz VHT80 (ch36)" : "已切至2.4GHz (ch6)", 1600u);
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
    if (!s_enable_lab && !s_enable_ap) {
        lab_append_str(buf, &p, cap, "关闭 (PID 0x2382 DevLink)");
        return;
    }
    if (s_enable_lab)
        lab_append_str(buf, &p, cap, "DC-S9 2387");
    if (s_enable_ap) {
        S5NetStatus nst;
        if (s_api && s_api->net_get_status && s_api->net_get_status(&nst) == 0 && nst.wifi_up)
            lab_append_str(buf, &p, cap, s_enable_lab ? " | AP:443就绪" : "AP:443 192.168.54.1");
        else
            lab_append_str(buf, &p, cap, s_enable_lab ? " | AP启动中" : "AP启动中...");
    } else if (s_ble.paired_phone[0]) {
        lab_append_str(buf, &p, cap, " | ");
        lab_append_str(buf, &p, cap, s_ble.paired_phone);
    } else if (s_ble.bt_active) {
        S5BtStatus bst;
        if (s_api && s_api->bt_get_status && s_api->bt_get_status(&bst) == 0) {
            if (bst.ready && bst.advertising) {
                lab_append_str(buf, &p, cap, " | BLE广播中");
            } else if (bst.ready) {
                lab_append_str(buf, &p, cap, " | BLE就绪");
            } else if (bst.last_err != 0) {
                lab_append_str(buf, &p, cap, " | BLE失败");
            } else {
                lab_append_str(buf, &p, cap, " | 启动MT6630...");
            }
        } else {
            lab_append_str(buf, &p, cap, " | BLE配对中");
        }
    } else {
        lab_append_str(buf, &p, cap, " | 未配对");
    }
}

static void lab_fmt_telemetry(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!buf || cap < 8u) return;
    uint32_t p = 0u;
    buf[0] = '\0';
    lab_append_str(buf, &p, cap, "PTP:");
    lab_append_u32(buf, &p, cap, s_ptp_cmds);
    lab_append_str(buf, &p, cap, " HTTPS:");
    lab_append_u32(buf, &p, cap, s_http ? s_http->req_count : 0u);
    lab_append_str(buf, &p, cap, " LUT:");
    lab_append_u32(buf, &p, cap, s_lut.uploads_ok);
    lab_append_str(buf, &p, cap, " 图:");
    lab_append_u32(buf, &p, cap, s_gal.files_sent);
}

static void lab_do_clear_pair(void) {
    s_ble.has_paired_uuid = 0u;
    s_ble.paired_phone[0] = '\0';
    for (uint32_t i = 0u; i < 16u; ++i) s_ble.paired_uuid[i] = 0u;
    s_has_saved_uuid = 0u;
    s_saved_phone[0] = '\0';
    for (uint32_t i = 0u; i < 16u; ++i) s_saved_uuid[i] = 0u;
    if (s_api && s_kv != S5_KV_INVALID_HANDLE && s_api->kv_del) {
        (void)s_api->kv_del(s_kv, "pair_uuid");
        (void)s_api->kv_del(s_kv, "pair_name");
        if (s_api->kv_flush) (void)s_api->kv_flush();
    }
    if (s_enable_lab && s_enable_ble)
        lab_ble_set_active(&s_ble, 1, 1u);
    if (s_api) {
        s_api->ui_invalidate();
        s_api->ui_toast("已清除配对，进入BLE配对广播", 1600u);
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
            .title       = "清除已配对手机",
            .message     = "将删除已保存的配对信息，\n下次需通过蓝牙重新配对。",
            .btn_left    = "取消",
            .btn_right   = "清除",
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

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR ||
        api->struct_size < sizeof(S5CoreApi)) return -1;
    s_api            = api;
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
    s_hk_heartbeat   = S5_HOOK_INVALID_ID;
    s_next_pid_a     = 0;
    s_next_pid_b     = 0;
    s_next_ptp       = 0;
    s_next_usb_evt   = 0;
    s_next_usb_out   = 0;
    s_next_heartbeat = 0;
    s_enable_ap      = 0;
    s_ap_net_held    = 0u;
    s_hb_last_ms     = 0u;
    s_fire_c221_next = 0u;
    s_fire_c222_next = 0u;
    s_c222_armed     = 0u;
    s_ev_deferred    = 0u;

    lab_ble_init(&s_ble, api);
    s_ble.sd2_present = (uint8_t)lab_probe_sd_present('B');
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
            int32_t flow_kv = 0;
            if (api->kv_get_i32 && api->kv_get_i32(s_kv, "en_flow", &flow_kv) == 0)
                s_flow_mode = flow_kv ? 1 : 0;
            int32_t en_kv = 0;
            if (api->kv_get_i32 && api->kv_get_i32(s_kv, "en_lab", &en_kv) == 0) {
                s_enable_lab = en_kv ? 1 : 0;
            } else if (s_ble.has_paired_uuid) {
                /* Preserve enabled state across hot-push for already-paired cameras */
                s_enable_lab = 1;
            }
        }
    }

    if (api->register_deinit) (void)api->register_deinit(lab_deinit);
    if (api->hook_bl)
        (void)api->hook_bl(VA_UI_HEARTBEAT_CALL, (void *)lab_hook_heartbeat,
                           &s_hk_heartbeat, (void **)&s_next_heartbeat);

    lab_ensure_hooks();

    S5UiHandle l1 = api->ui_add_l1_tab("LUMIX Lab", FOURCC_LLAB);
    if (l1 < 0) {
        lab_deinit();
        return -10;
    }

    static const S5UiItemSpec items[9] = {
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 1u, .kind = S5_UI_TOGGLE,
            /* Persisted directly via "en_lab" KV (single source of truth; avoids UI_FLAG_PERSIST race) */
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "LUMIX Lab USB-C",
            .ctx = &s_enable_lab, .get_val = lab_get_i32, .set_val = lab_set_enable,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 9u, .kind = S5_UI_TOGGLE,
            /* Persisted directly via "en_flow" KV, like "en_lab" */
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "LUMIX Flow模式 (USB)",
            .ctx = &s_flow_mode, .get_val = lab_get_i32, .set_val = lab_set_flow_mode,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 2u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "BLE自动配对广播",
            .ctx = &s_enable_ble, .get_val = lab_get_i32, .set_val = lab_set_ble,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 6u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "独立热点 (ap0)",
            .ctx = &s_enable_ap, .get_val = lab_get_i32, .set_val = lab_set_ap,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 7u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "5GHz高速热点 (ac)",
            .ctx = &s_ap_5g, .get_val = lab_get_i32, .set_val = lab_set_ap_5g,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 8u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "热点名称/密码",
            .format_val = lab_fmt_wifi_creds,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "连接与配对状态",
            .format_val = lab_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 4u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "传输遥测",
            .format_val = lab_fmt_telemetry,
        },
        {
            .plugin_fourcc = FOURCC_LLAB, .item_id = 5u, .kind = S5_UI_ACTION,
            .label = "清除已配对手机",
            .on_action = lab_act_clear_pair,
        },
    };
    for (uint32_t i = 0u; i < 9u; ++i) {
        if (api->ui_register_item(l1, &items[i]) < 0) {
            lab_deinit();
            return -11;
        }
    }

    /* Do NOT auto-open /dev/stpbt at boot (prevents fighting stock ./mtkbt
     * during boot and triggering Panasonic's ~50s BT watchdog System Error!).
     * BLE opens on demand when the user toggles it ON or when Android sends
     * 0x9415(0x53000032 PairingOperation). */
    if (api->trace_push) api->trace_push('X');
    if (api->log_str) api->log_str("[lumixlab] init ok (USB-C + BLE + 5GHz AP)\n");
    return 0;
}
