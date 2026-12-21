#ifndef S5_DEVLINK_H
#define S5_DEVLINK_H

#include <stdint.h>

/* ============================================================================
 * Luminol DevLink — Zero-SD-Swap USB-C PTP (04DA:2382) Live Loader & Debugger
 *
 * Hooks Panasonic DC-S5 V2.90 09_postboot5.bin (loaded @ 0x07F07000) at ONE
 * single 4-byte Thumb-2 BL callsite:
 *   0x07F6943E: bl 0x07F81578  (stock bytes: 18 f0 9b f8 -> uint32 0xF89BF018)
 *
 * Zero NAND bytes modified, zero overlap with all 49 protected redlines,
 * self-healing via the UI poll ticker if postboot5 finishes DMA-loading late.
 * ============================================================================ */

#define S5_DEVLINK_MAGIC              0x4B4E4C44u /* "DLNK" */
#define S5_DEVLINK_VERSION            2u          /* v2: multi-chunk streaming FILE_WRITE (>256 KiB S5_DK.BIN) */

/* Custom Panasonic-safe USB PTP Vendor Opcodes (zero collision with 0x10xx, 0x91xx..0x98xx) */
#define S5_PTP_OP_DEVLINK_MIN         0x9D01u
#define S5_PTP_OP_PING                0x9D01u /* Data-IN:  S5DevLinkInfo (64 B) */
#define S5_PTP_OP_LEDGER              0x9D02u /* Data-IN:  S5PluginLedger */
#define S5_PTP_OP_LOG_READ            0x9D03u /* Data-IN:  p0=src (0=ring, 1=unified S5_DK.LOG); gated by Global Debug Log */
#define S5_PTP_OP_MEM_READ            0x9D04u /* Data-IN:  p0=addr, p1=len (<=256 KiB, read-only DRAM) */
#define S5_PTP_OP_PUSH_PLUGIN         0x9D05u /* Data-OUT: p0=flags (bit0=persist SD), [name[32]|.s5p] */
#define S5_PTP_OP_UNLOAD_PLUGIN       0x9D06u /* Data-OUT: [name[32]] */
#define S5_PTP_OP_KEY_INJECT          0x9D07u /* Cmd-only: p0=S5_UI_KEY_* (0x100=open, 0x101=close) */
#define S5_PTP_OP_SCREEN_GRAB         0x9D08u /* Data-IN:  p0=byte_off, p1=len, p2=fb_idx(0/1) */
#define S5_PTP_OP_FILE_WRITE          0x9D09u /* Data-OUT: p0=len, p1=stream_flags (0=single, OPEN/CONT/CLOSE/MKDIR), [path[64]|data] or [data] */
#define S5_PTP_OP_SET_PATH            0x9D0Au /* Data-OUT: [path[64]] for subsequent FILE_READ */
#define S5_PTP_OP_FILE_READ           0x9D0Bu /* Data-IN:  p0=offset, p1=len from staged path (unlimited size via FS_SEEK) */
#define S5_PTP_OP_PHYS_KEY            0x9D0Cu /* Cmd-only: p0=bank(0..2) p1=mask p2=hold_ms -> stock key; p0=0xFF,p1=0,p2=0/1 query/abort; resp p0=pending */
#define S5_PTP_OP_DEVLINK_MAX         0x9D0Cu

/* Standard PTP Response Codes */
#define S5_PTP_RC_OK                  0x2001u
#define S5_PTP_RC_GENERAL_ERROR       0x2002u
#define S5_PTP_RC_OP_NOT_SUPPORTED    0x2005u
#define S5_PTP_RC_OBJ_NOT_FOUND       0x2009u
#define S5_PTP_RC_STORE_FULL          0x200Cu
#define S5_PTP_RC_ACCESS_DENIED       0x200Fu
#define S5_PTP_RC_DEVICE_BUSY         0x2019u
#define S5_PTP_RC_INVALID_PARAM       0x201Du

/* Verified DC-S5 V2.90 09_postboot5.bin USB PTP Runtime Addresses */
#define S5_VA_PTP_MSG_CALLSITE        0x07F6943Eu
#define S5_PTP_MSG_CALLSITE_STOCK     0xF89BF018u /* bl 0x07F81578 (18 f0 9b f8) */
#define S5_VA_PTP_MSG_HANDLER         0x07F81578u
#define S5_VA_PTP_SEND_RESP           0x07F78ABCu
#define S5_VA_USB_GET_WORK_BUF        0x07F68F22u
#define S5_VA_USB_MAP_UNCACHED        0x07311CA8u
#define S5_VA_USB_DCACHE_CLEAN        0x07311CA4u
#define S5_VA_RTOS_POST_MSG           0x07748334u
#define S5_VA_PTP_CMD_HDR             0x0C2232C0u
#define S5_VA_PTP_RESP_HDR            0x0C2232E0u
#define S5_VA_PTP_TX_REQ              0x0C223320u
#define S5_VA_PTP_TX_CTX              0x0C223058u
#define S5_VA_PTP_RX_CTX              0x0C223080u

/* USB PTP RTOS Queue 0x97 Message IDs */
#define S5_PTP_MSG_CMD                0x0009C037u
#define S5_PTP_MSG_DATA_RX_A          0x0009C038u
#define S5_PTP_MSG_TX_DATA_IN         0x0009C039u
#define S5_PTP_MSG_TX_RESP            0x0009C03Au
#define S5_PTP_MSG_ARM_DATA_OUT       0x0009C03Bu
#define S5_PTP_MSG_DATA_RX_B          0x0009C03Cu
#define S5_PTP_MSG_DATA_DONE          0x0009C05Au
#define S5_PTP_MSG_RESP_DONE          0x0009C05Bu

/* Live OSD Framebuffers (physical 1024-pixel stride, visible 960x640 top-left, [A,B,G,R] byte order) */
#define S5_VA_OSD_FB0                 0x0DA0A800u
#define S5_VA_OSD_FB1                 0x0DD0A800u
#define S5_OSD_FB_WIDTH               960u
#define S5_OSD_FB_HEIGHT              640u
#define S5_OSD_FB_STRIDE              1024u
#define S5_OSD_FB_BYTES               (S5_OSD_FB_STRIDE * S5_OSD_FB_HEIGHT * 4u)

#define S5_DEVLINK_MAX_TX_CHUNK       262144u /* 256 KiB (safely fits in 512 KiB USB work buf) */
#define S5_DEVLINK_PUSH_FLAG_PERSIST  0x00000001u

/* Multi-chunk streaming FILE_WRITE flags (p1 == 0 preserves legacy single-shot OPEN|CLOSE|MKDIR) */
#define S5_DEVLINK_FWR_OPEN           0x00000001u
#define S5_DEVLINK_FWR_CONT           0x00000002u
#define S5_DEVLINK_FWR_CLOSE          0x00000004u
#define S5_DEVLINK_FWR_MKDIR          0x00000008u

/* Hardware-exact PTP container header @ 0x0C2232C0 (cmd) / 0x0C2232E0 (resp) */
typedef struct {
    uint32_t length;
    uint16_t type;     /* 1=Command, 2=Data, 3=Response */
    uint16_t opcode;   /* Operation code or Response code */
    uint32_t trans_id;
    uint32_t param[5];
} S5PtpHdr;

/* Hardware-exact Bulk-IN TX request @ 0x0C223320 */
typedef struct {
    uint8_t  is_last;
    uint8_t  pad[3];
    uint32_t buf_va;
    uint32_t len;
} S5PtpXferReq;

/* Hardware-exact RX/TX completion descriptor passed in msg->param */
typedef struct {
    uint8_t  is_last;
    uint8_t  pad[3];
#ifdef S5_HOST_TEST
    uintptr_t buf_va;
#else
    uint32_t  buf_va;
#endif
    uint32_t len;
} S5PtpRxInfo;

/* Hardware-exact RTOS message passed to 0x07F81578(S5PtpMsg *msg) */
typedef struct {
    uint32_t w0;
    uint32_t w1;
    uint32_t msg_id;
    void    *param;
    uint32_t type;     /* 4 = valid PTP event */
} S5PtpMsg;

/* 64-byte PING response payload returned by 0x9D01 */
typedef struct {
    uint32_t magic;            /* S5_DEVLINK_MAGIC ("DLNK") */
    uint32_t version;          /* S5_DEVLINK_VERSION (1) */
    uint32_t core_abi;         /* S5_DK_ABI_MAJOR (3) */
    uint32_t plugin_abi;       /* S5_PLUGIN_ABI_MAJOR (2) */
    uint32_t plugins_loaded;
    uint32_t plugins_listed;
    uint32_t hooks_active;
    uint32_t arena_used_bytes;
    uint32_t arena_free_bytes;
    uint32_t stage_cap_bytes;
    uint32_t ui_visible;
    uint32_t ptp_hook_heals;
    uint32_t ring_log_seq;
    uint32_t fb0_addr;
    uint32_t fb_width;
    uint32_t fb_height;
} S5DevLinkInfo;

/* Optional mockable transport hooks for L2 QEMU / host tests */
typedef struct {
    S5PtpHdr *cmd_hdr;
    S5PtpHdr *resp_hdr;
    uint8_t  *stage_buf;
    uint32_t  stage_cap;
    void     *(*get_tx_buf)(void);
    void      (*send_data_in)(void *usb_buf, uint32_t total_len);
    void      (*send_resp)(void *usb_buf);
    void      (*arm_data_out)(void);
    void      (*fwd_stock)(S5PtpMsg *msg);
} S5DevLinkTransport;

void s5_devlink_init(void);
void s5_devlink_flush_pre_poweroff(void);
void s5_devlink_shutdown(void);
void s5_devlink_shutdown_poweroff(void);
void s5_devlink_poll_heal(void);
void s5_devlink_set_transport(const S5DevLinkTransport *tr);
void s5_devlink_handle_msg(S5PtpMsg *msg);

#endif /* S5_DEVLINK_H */
