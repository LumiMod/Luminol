#ifndef S5_NET_ABI_H
#define S5_NET_ABI_H

#include <stdint.h>

/* ============================================================================
 * Lumix DC-S5 (MC801 V2.9) General-Purpose Cross-CPU Network Layer ABI (s5_net)
 *
 * Bridges CPU0~2 RTOS (S5_DK.BIN + .s5p plugins) and CPU3 ARM Linux 3.18.18
 * (MT6630 Wi-Fi + TCP/IP stack) via:
 *   - Control doorbell : Unused Panasonic ICC Channel 3 (0xC003 <-> /dev/icc3, SGI14)
 *   - High-speed data  : 384 KiB shared-memory dual ring + ZC pools @ 0x87A00000
 *                        (07_postboot3 tail cave: 0B NAND patch, 0B from S5_DK.BIN)
 *
 * Strict Zero-Overhead Guarantee when disabled:
 *   - RTOS  : enabled == 0 -> s5_net_poll() returns immediately; no ICC/SHM traffic.
 *   - Linux : s5netd is launched on-demand by CPU3 Stage-1 s5ldr (/dev/icc2) and
 *             exits cleanly back to 0% CPU when disabled.
 * ============================================================================ */

#define S5_NET_SHM_MAGIC          0x544E3553u /* "S5NT" */
#define S5_NET_SHM_VERSION        2u

#define S5_NET_ICC_CH_LINUX       0xC003u     /* CPU3 /dev/icc3 (s5netd control plane; /dev/icc2 is s5ldr) */
#define S5_NET_ICC_DEV_PATH       "/dev/icc3"
#define S5_NET_ICC_IOCTL_TIMEOUT  0x5C01u     /* libicc.so verified ioctl cmd */

/* 384 KiB Bank-0 RAM right after high_tramp_pool (0x879F7900..0x879FB8FF):
 *   +0x00000..0x00FFF (  4 KiB) : S5NetShmHdr (control + ring indices + ZC slot ownership)
 *   +0x01000..0x01FFF (  4 KiB) : RTOS RX control/legacy scratch (saves 4 KiB S5_DK.BIN .bss)
 *   +0x02000..0x0FFFF ( 56 KiB) : TX Ring (RTOS -> Linux: control + 16B ZC descriptors)
 *   +0x10000..0x1FFFF ( 64 KiB) : RX Ring (Linux -> RTOS: control + 16B ZC descriptors)
 *   +0x20000..0x3FFFF (128 KiB) : Plan A Zero-Copy TX Pool (64 x 2048 B slots)
 *   +0x40000..0x5FFFF (128 KiB) : Plan A Zero-Copy RX Pool (64 x 2048 B slots)
 * Low-VA Cached alias (0x07A20000..0x07A5FFFF) allows full L1/L2 cached RTOS R/W + DMA cache sync! */
#define S5_NET_SHM_PHYS_ADDR      0x87A00000u
#define S5_NET_SHM_SIZE           0x00060000u /* 384 KiB */
#define S5_NET_SHM_HDR_SIZE       0x00001000u /*   4 KiB header */
#define S5_NET_BOOT_MARKER_OFF    0x00000FFCu /* Last 4 B of 4 KiB hdr: written once by s5netd at boot */
#define S5_NET_BOOT_MARKER_MAGIC  0x544E584Cu /* "LXNT" (CPU3 Linux s5netd presence marker) */
#define S5_NET_RTOS_SCRATCH_OFF   0x00001000u /*   4 KiB RTOS RX staging */
#define S5_NET_TX_RING_OFF        0x00002000u /* RTOS -> Linux (56 KiB) */
#define S5_NET_TX_RING_CAP        (56u * 1024u)
#define S5_NET_RX_RING_OFF        0x00010000u /* Linux -> RTOS (64 KiB) */
#define S5_NET_RX_RING_CAP        (64u * 1024u)
#define S5_NET_ZC_TX_POOL_OFF     0x00020000u /* 128 KiB (64 x 2 KiB TX slots) */
#define S5_NET_ZC_RX_POOL_OFF     0x00040000u /* 128 KiB (64 x 2 KiB RX slots) */
#define S5_NET_ZC_SLOT_SIZE       2048u
#define S5_NET_ZC_TX_SLOTS        64u
#define S5_NET_ZC_RX_SLOTS        64u

/* Zero-copy slot ownership states (strict SPSC: producer 0->1->2, consumer 2->0) */
#define S5_NET_ZC_FREE            0u
#define S5_NET_ZC_PRODUCER        1u
#define S5_NET_ZC_INFLIGHT        2u

#define S5_NET_ZC_PROTO_TCP       1u
#define S5_NET_ZC_PROTO_UDP       2u

#define S5_NET_MAX_LISTENERS      4u
#define S5_NET_MAX_CONNS          12u
#define S5_NET_MAX_UDP            6u
/* Partition conn_id ownership to eliminate cross-CPU split-brain collisions:
 *   - Inbound (Linux accept)  : 0 .. S5_NET_INBOUND_MAX - 1 (0..7)
 *   - Outbound (RTOS connect) : S5_NET_OUTBOUND_BASE .. S5_NET_MAX_CONNS - 1 (8..11) */
#define S5_NET_INBOUND_MAX        8u
#define S5_NET_OUTBOUND_BASE      8u
#define S5_NET_MAX_FRAME_PAYLOAD  4096u
#define S5_NET_MAX_UDP_PAYLOAD    (S5_NET_MAX_FRAME_PAYLOAD - 8u) /* 4088 B (covers 1472 B MTU & KCP) */

/* UDP open flags */
#define S5_NET_UDP_FLAG_REUSEADDR (1u << 0)
#define S5_NET_UDP_FLAG_BROADCAST (1u << 1)

/* Error codes */
#define S5_NET_OK                 (0)
#define S5_NET_ERR_DISABLED       (-1)
#define S5_NET_ERR_INVAL          (-2)
#define S5_NET_ERR_FULL           (-3)
#define S5_NET_ERR_NOT_FOUND      (-4)
#define S5_NET_ERR_IO             (-5)
#define S5_NET_ERR_AGAIN          (-6)
#define S5_NET_ERR_BUSY           (-7)
#define S5_NET_ERR_NO_DAEMON      (-8) /* CPU3 s5netd absent: plain DEVKIT_BASE firmware detected */

/* ICC doorbell opcodes (16-byte packet sent over /dev/icc3) */
#define S5_NET_ICC_ENABLE         1u
#define S5_NET_ICC_DISABLE        2u
#define S5_NET_ICC_KICK           3u

typedef struct {
    uint32_t magic;    /* S5_NET_SHM_MAGIC */
    uint32_t op;       /* S5_NET_ICC_* */
    uint32_t shm_phys; /* Physical address of S5NetShm (0x87A00000) */
    uint32_t shm_size; /* S5_NET_SHM_SIZE (0x60000 = 384 KiB) */
} S5NetIccDoorbell;

/* Shared memory header at offset 0 of S5_NET_SHM_PHYS_ADDR (padded to 4 KiB) */
typedef struct {
    volatile uint32_t magic;        /* S5_NET_SHM_MAGIC */
    volatile uint32_t version;      /* S5_NET_SHM_VERSION */
    volatile uint32_t rtos_enabled; /* 1 when RTOS network layer is enabled */
    volatile uint32_t linux_ready;  /* 1 when Linux s5netd has mapped SHM & entered loop */

    volatile uint32_t wifi_up;      /* 1 when wlan0 has an IPv4 address */
    volatile uint32_t ipv4_be;      /* IPv4 address in network byte order */
    char              if_name[16];  /* e.g. "wlan0" */

    /* SPSC TX Ring (RTOS -> Linux): RTOS updates tx_head, Linux updates tx_tail */
    volatile uint32_t tx_head;
    volatile uint32_t tx_tail;
    uint32_t          tx_cap;       /* S5_NET_TX_RING_CAP */
    uint32_t          tx_pad;

    /* SPSC RX Ring (Linux -> RTOS): Linux updates rx_head, RTOS updates rx_tail */
    volatile uint32_t rx_head;
    volatile uint32_t rx_tail;
    uint32_t          rx_cap;       /* S5_NET_RX_RING_CAP */
    uint32_t          rx_pad;

    /* Diagnostics (separated per-CPU to avoid non-atomic cross-CPU RMW) */
    volatile uint32_t tx_frames;
    volatile uint32_t rx_frames;
    volatile uint32_t tx_bytes;
    volatile uint32_t rx_bytes;
    volatile uint32_t rtos_drops;
    volatile uint32_t linux_drops;
    volatile uint32_t linux_ticks;
    volatile uint32_t entropy_seq;  /* Odd/even seqlock incremented by Linux around entropy[32] writes */
    volatile uint8_t  entropy[32];  /* Hardware /dev/urandom seed from CPU3 Linux */

    /* Plan A: Fixed-Slot Zero-Copy Packet Pool state (still well inside 4 KiB header) */
    volatile uint32_t zc_tx_pkts;
    volatile uint32_t zc_rx_pkts;
    volatile uint8_t  zc_tx_owner[S5_NET_ZC_TX_SLOTS]; /* RTOS: 0->1->2, Linux: 2->0 */
    volatile uint8_t  zc_rx_owner[S5_NET_ZC_RX_SLOTS]; /* Linux: 0->1->2, RTOS: 2->0 */

    /* Actual active SoftAP telemetry published by Linux s5netd (0 = inactive/unknown).
     * Strictly appended inside the 4 KiB header so v2 offsets stay 100% compatible. */
    volatile uint8_t  ap_band;     /* 0 = none, 2 = 2.4 GHz, 5 = 5 GHz */
    volatile uint8_t  ap_channel;  /* Actual active channel (e.g. 6, 36, 149) */
    volatile uint8_t  ap_bw_mhz;   /* 20 / 40 / 80 */
    volatile uint8_t  ap_sec;      /* 0 = open, 1 = WPA2-PSK, 2 = WPA2/WPA3-Trans, 3 = WPA3-SAE */
    volatile uint8_t  ap_state;    /* 0 = idle/off, 1 = starting, 2 = ready, 3 = failed */
    volatile int8_t   ap_err;      /* Last AP startup errno (negative, 0 = ok) */
    uint8_t           ap_pad[2];

    /* Wi-Fi STA (client) telemetry published by Linux s5netd (0 = inactive/unknown).
     * Strictly appended inside the 4 KiB header so all v2 offsets stay 100% compatible. */
    volatile uint8_t  sta_state;     /* S5_NET_STA_* */
    volatile int8_t   sta_err;       /* Last STA error (0=ok, -1=auth, -2=timeout/no_ap, -3=dhcp, -ENODEV) */
    volatile int8_t   sta_rssi;      /* Signal strength in dBm (e.g. -52; 0 if unknown) */
    volatile uint8_t  sta_band;      /* 0 = unknown, 2 = 2.4 GHz, 5 = 5 GHz */
    volatile uint16_t sta_freq_mhz;  /* Operating channel frequency in MHz */
    volatile uint16_t sta_link_mbps; /* Link PHY speed in Mbps (0 if unknown) */
    char              sta_ssid[36];  /* NUL-terminated active/target SSID */

    /* Companion kernel module staging (s5_sae.ko from S5_DK.BIN S5BD trailer) */
    volatile uint32_t asset_sae_phys;   /* Physical DRAM address (High-VA | 0x80000000) of s5_sae.ko, or 0 */
    volatile uint32_t asset_sae_size;   /* Byte size of s5_sae.ko (0 if absent) */
    volatile uint32_t asset_sae_crc32;  /* IEEE 802.3 CRC32 of s5_sae.ko */

    /* Debug log mirror from RTOS Global Settings (0 = OFF / zero overhead, 1 = ON) */
    volatile uint8_t  debug_log;
    uint8_t           debug_pad[3];
} S5NetShmHdr;

_Static_assert(sizeof(S5NetShmHdr) <= S5_NET_SHM_HDR_SIZE - 4u, "S5NetShmHdr overlaps boot marker at +0xFFC");

/* Ring frame header (8 bytes; followed by `len` payload bytes, padded to 4B boundary) */
typedef struct {
    uint16_t type;    /* S5_NET_MSG_* */
    uint16_t len;     /* 0..S5_NET_MAX_FRAME_PAYLOAD */
    int32_t  handle;  /* listener_id or conn_id */
} S5NetFrameHdr;

/* RTOS -> Linux ring message types */
#define S5_NET_MSG_LISTEN_REQ     0x0001u /* payload: S5NetListenReq */
#define S5_NET_MSG_LISTEN_CLOSE   0x0002u /* payload: empty */
#define S5_NET_MSG_CONNECT_REQ    0x0003u /* payload: S5NetConnectReq */
#define S5_NET_MSG_SEND_DATA      0x0004u /* payload: raw bytes */
#define S5_NET_MSG_CLOSE_CONN     0x0005u /* payload: empty */
#define S5_NET_MSG_QUERY_WIFI     0x0006u /* payload: empty */
#define S5_NET_MSG_WIFI_CTRL      0x0007u /* payload: S5NetWifiCtrlReq (standalone AP control) */
#define S5_NET_MSG_UDP_OPEN       0x0010u /* payload: S5NetUdpOpenReq */
#define S5_NET_MSG_UDP_SEND       0x0011u /* payload: S5NetUdpDgramHdr + raw datagram */
#define S5_NET_MSG_UDP_CLOSE      0x0012u /* payload: empty */
/* 0x0020..0x002F reserved for s5_bt_abi.h (Bluetooth HCI/Scan/Adv) */
#define S5_NET_MSG_ZC_TX          0x0030u /* payload: S5NetZcDesc (16B zero-copy TX descriptor) */
#define S5_NET_MSG_SEND_PHYS      0x0031u /* payload: S5NetSendPhysDesc (24B Plan B zero-copy) */
#define S5_NET_MSG_C3_EXEC_REQ    0x0032u /* payload: ASCII bash command (1..1024 B), handle = seq */
#define S5_NET_MSG_C3_EXEC_ABORT  0x0033u /* payload: empty, handle = seq (kills running c3_sh) */
#define S5_NET_MSG_RECV_PHYS      0x0034u /* payload: S5NetRecvPhysDesc (16B Plan B zero-copy RX) */
#define S5_NET_MSG_BUDP_OPEN      0x0035u /* payload: S5NetBudpOpenReq (4B reliable Bulk-UDP open) */
#define S5_NET_MSG_BUDP_TX        0x0036u /* payload: S5NetBudpXfer (24B Bulk-UDP phys DRAM TX) */
#define S5_NET_MSG_BUDP_RX        0x0037u /* payload: S5NetBudpXfer (24B Bulk-UDP phys DRAM RX) */
#define S5_NET_MSG_BUDP_CLOSE     0x0038u /* payload: empty */

/* Linux -> RTOS ring message types */
#define S5_NET_MSG_WIFI_STATUS    0x8001u /* payload: S5NetWifiStatusPayload */
#define S5_NET_MSG_LISTEN_ACK     0x8002u /* payload: int32_t rc */
#define S5_NET_MSG_ACCEPT_EV      0x8003u /* payload: S5NetAcceptEv */
#define S5_NET_MSG_CONNECT_ACK    0x8004u /* payload: int32_t rc */
#define S5_NET_MSG_RECV_DATA      0x8005u /* payload: raw bytes */
#define S5_NET_MSG_CONN_CLOSED    0x8006u /* payload: int32_t reason */
#define S5_NET_MSG_WIFI_SCAN_RES  0x8007u /* payload: S5NetWifiScanResult */
#define S5_NET_MSG_DEBUG_LOG      0x8008u /* payload: ASCII log text (emitted only when hdr->debug_log != 0) */
#define S5_NET_MSG_UDP_ACK        0x8010u /* payload: S5NetUdpAck (rc + bound_port) */
#define S5_NET_MSG_UDP_RECV       0x8011u /* payload: S5NetUdpDgramHdr + raw datagram */
/* 0x8020..0x802F reserved for s5_bt_abi.h */
#define S5_NET_MSG_ZC_RX          0x8030u /* payload: S5NetZcDesc (16B zero-copy RX descriptor) */
#define S5_NET_MSG_SEND_PHYS_DONE 0x8031u /* payload: S5NetSendPhysDone (8B completion) */
#define S5_NET_MSG_C3_EXEC_OUT    0x8032u /* payload: stdout/stderr chunk, handle = seq */
#define S5_NET_MSG_C3_EXEC_DONE   0x8033u /* payload: int32_t exit_code (4B), handle = seq */
#define S5_NET_MSG_RECV_PHYS_DONE 0x8034u /* payload: S5NetRecvPhysDone (8B zero-copy RX done) */
#define S5_NET_MSG_BUDP_OPEN_ACK  0x8035u /* payload: S5NetUdpAck (rc + bound_port) */
#define S5_NET_MSG_BUDP_TX_DONE   0x8036u /* payload: S5NetBudpDone (24B Bulk-UDP TX done) */
#define S5_NET_MSG_BUDP_RX_DONE   0x8037u /* payload: S5NetBudpDone (24B Bulk-UDP RX done) */
#define S5_NET_MSG_BUDP_CLOSED    0x8038u /* payload: int32_t reason */

/* Standalone Wi-Fi AP & STA control modes (does NOT start stock lighttpd/mtkbt) */
#define S5_NET_WIFI_MODE_STOP     0u
#define S5_NET_WIFI_MODE_AP       1u
#define S5_NET_WIFI_MODE_STA      2u /* Connect wlan0 to external AP (wpa_supplicant + dhcpcd) */
#define S5_NET_WIFI_MODE_SCAN     3u /* Trigger wlan0 active Wi-Fi scan */
#define S5_NET_WIFI_MODE_PERF     4u /* Unified Wi-Fi Perf Mode (S5_NET_WIFI_F_HIGH_SPEED: 0=Stock, 1=High Speed) */

/* STA connection states (S5NetShmHdr.sta_state) */
#define S5_NET_STA_IDLE           0u
#define S5_NET_STA_SCANNING       1u
#define S5_NET_STA_CONNECTING     2u
#define S5_NET_STA_DHCP           3u
#define S5_NET_STA_CONNECTED      4u
#define S5_NET_STA_FAILED         5u

/* STA security classification (S5NetWifiScanEntry.sec) */
#define S5_NET_WIFI_SEC_OPEN      0u
#define S5_NET_WIFI_SEC_WEP       1u
#define S5_NET_WIFI_SEC_WPA2      2u
#define S5_NET_WIFI_SEC_WPA3      3u

#define S5_NET_WIFI_SCAN_MAX      16u

typedef struct {
    char     ssid[33];    /* NUL-terminated SSID (1..32 chars) */
    int8_t   rssi;        /* Signal level in dBm (e.g. -55) */
    uint8_t  sec;         /* S5_NET_WIFI_SEC_* */
    uint8_t  band;        /* 2 = 2.4 GHz, 5 = 5 GHz */
    uint16_t freq_mhz;    /* Frequency in MHz (e.g. 2437, 5180) */
    uint8_t  pad[2];
} S5NetWifiScanEntry;

typedef struct {
    uint8_t            count;       /* 0..S5_NET_WIFI_SCAN_MAX */
    uint8_t            status;      /* 0 = ok, 1 = busy, 2 = error */
    uint8_t            reserved[2];
    S5NetWifiScanEntry entries[S5_NET_WIFI_SCAN_MAX];
} S5NetWifiScanResult;

typedef struct {
    uint8_t  sta_state;
    int8_t   sta_err;
    int8_t   sta_rssi;
    uint8_t  sta_band;
    uint16_t sta_freq_mhz;
    uint16_t sta_link_mbps;
    char     sta_ssid[36];
} S5NetStaInfo;

/* S5NetWifiCtrlReq.flags */
#define S5_NET_WIFI_F_WPA2_ONLY   (1u << 0)  /* Force WPA2-PSK (ieee80211w=0) instead of auto WPA3-SAE */
#define S5_NET_WIFI_F_HIGH_SPEED  (1u << 3)  /* Unified High-Speed profile (CAM + SDIO 49.5M + s5_perf + AC_VI) */

typedef struct {
    uint8_t  mode;          /* S5_NET_WIFI_MODE_* */
    uint8_t  channel;       /* AP: 1..11 (2.4G) or 36..161 (5G); STA: 0=auto(prefer 5G), 2=2.4G, 5=5G */
    uint16_t flags;         /* S5_NET_WIFI_F_* (0 = auto WPA3-SAE if installed, else WPA2) */
    uint32_t ipv4_be;       /* AP IPv4 in network byte order (0 = 192.168.54.1) */
    char     ssid[32];      /* NUL-terminated ASCII SSID (1..31 chars) */
    char     psk[64];       /* NUL-terminated WPA2-PSK (8..63 chars; empty = open) */
} S5NetWifiCtrlReq;

typedef struct {
    int32_t  rc;            /* 0 = OK, negative = error */
    uint16_t bound_port;    /* Actual bound local UDP port (host byte order) */
    uint16_t reserved;
} S5NetUdpAck;

/* Plan B: Physical-address large-buffer zero-copy TX (up to 2 MiB, strict DRAM whitelist) */
#define S5_NET_SEND_PHYS_MAX_LEN  (2u * 1024u * 1024u)
#define S5_NET_SEND_PHYS_F_HDR    (1u << 0) /* Prepend 8B {token, offset} header per UDP chunk */

typedef struct {
    uint32_t phys_addr;     /* Bank-0/Bank-1 safe DRAM phys addr (32B aligned) */
    uint32_t len;           /* 1..S5_NET_SEND_PHYS_MAX_LEN */
    uint32_t token;         /* Caller completion token echoed in SEND_PHYS_DONE */
    uint32_t peer_ipv4_be;  /* UDP peer IPv4 (network byte order; 0 for TCP) */
    uint16_t peer_port;     /* UDP peer port (host byte order; 0 for TCP) */
    uint16_t chunk_mtu;     /* UDP chunk payload bytes (e.g. 1440; 0 -> 1440; TCP ignores) */
    uint8_t  proto;         /* S5_NET_ZC_PROTO_TCP or S5_NET_ZC_PROTO_UDP */
    uint8_t  flags;         /* S5_NET_SEND_PHYS_F_* */
    uint16_t reserved;
} S5NetSendPhysDesc;

typedef struct {
    uint32_t token;
    int32_t  bytes_or_err;  /* >=0 bytes transmitted, <0 error */
    uint8_t  proto;         /* S5_NET_ZC_PROTO_TCP or S5_NET_ZC_PROTO_UDP */
    uint8_t  reserved[3];
} S5NetSendPhysDone;

/* Symmetric Plan B zero-copy RX (CPU3 -> RTOS physical DRAM via WBWA /proc/s5_dma) */
typedef struct {
    uint32_t phys_addr;     /* Bank-0/Bank-1 safe writable DRAM phys addr (64B aligned) */
    uint32_t max_len;       /* 1..S5_NET_SEND_PHYS_MAX_LEN */
    uint32_t token;         /* Caller completion token echoed in RECV_PHYS_DONE */
    uint32_t flags;         /* Reserved, 0 */
} S5NetRecvPhysDesc;

typedef struct {
    uint32_t token;
    int32_t  bytes_or_err;  /* >=0 bytes received into DRAM, <0 error */
} S5NetRecvPhysDone;

/* Reliable Bulk-UDP (BUDP) Zero-Copy Physical DRAM Transport (S5NetSvc v3):
 *   - Hardware-paced 100%-lossless sliding-window UDP + sparse 256-bit bitmap SACK
 *     running natively on CPU3 Linux (sendmmsg/recvmmsg + WBWA /proc/s5_dma).
 *   - Reaches ~8.5 MiB/s (71+ Mbps) on 5 GHz VHT80 High-Speed mode with 0% packet loss.
 *   - Wire format (1472 B max UDP payload = 1500 B IPv4 MTU, zero fragmentation):
 *       Data pkt : { uint32_t xfer_id, uint32_t seq, uint32_t dlen } + payload[<=1460 B]
 *       SACK pkt : { uint32_t magic("SACK"), uint32_t xfer_id, uint32_t base, uint32_t mask[8] } */
#define S5_NET_MAX_BUDP           2u
#define S5_NET_BUDP_MAX_LEN       (1024u * 1024u) /* 1 MiB per transfer (double-buffer for streaming) */
#define S5_NET_BUDP_HDR_SZ        12u
#define S5_NET_BUDP_PAY_SZ        1460u
#define S5_NET_BUDP_SACK_MAGIC    0x4B434153u     /* "SACK" little-endian */
#define S5_NET_BUDP_SACK_SZ       44u
#define S5_NET_BUDP_WIN           256u            /* 256 pkts (~374 KiB sliding window) */
#define S5_NET_BUDP_F_AC_VI       (1u << 0)       /* Request WMM AC_VI (DSCP CS5 / SO_PRIORITY 5) */
#define S5_NET_BUDP_F_REUSEADDR   (1u << 1)       /* SO_REUSEADDR on bind */

typedef struct {
    uint16_t local_port;    /* 0 = OS ephemeral port */
    uint16_t flags;         /* S5_NET_BUDP_F_* */
} S5NetBudpOpenReq;

typedef struct {
    uint32_t phys_addr;     /* RTOS VA or Bus PA (32B aligned TX, 64B aligned RX, Bank-0/1 whitelist) */
    uint32_t len;           /* Exact transfer byte count (1..S5_NET_BUDP_MAX_LEN) */
    uint32_t peer_ipv4_be;  /* Peer IPv4 (network byte order; RX: 0 = accept any peer) */
    uint16_t peer_port;     /* Peer UDP port (host byte order; RX: 0 = learn from first pkt) */
    uint16_t flags;         /* Reserved, 0 */
    uint32_t token;         /* Caller transfer ID (also transmitted on wire as xfer_id) */
    uint32_t timeout_ms;    /* Stall timeout in ms (0 = default 10000 ms, clamped 500..60000) */
} S5NetBudpXfer;

typedef struct {
    uint32_t token;         /* Echoed caller token / xfer_id */
    int32_t  bytes_or_err;  /* >= 0 exact bytes transferred (100% lossless), < 0 negative errno */
    uint32_t elapsed_ms;    /* CPU3 wall-clock transfer duration in ms */
    uint32_t rtx_pkts;      /* TX: retransmitted pkts; RX: duplicate/out-of-window pkts ignored */
    uint32_t peer_ipv4_be;  /* Peer IPv4 (network byte order) */
    uint16_t peer_port;     /* Peer UDP port (host byte order) */
    uint16_t reserved;
} S5NetBudpDone;

typedef struct {
    uint16_t slot_id;      /* 0..63 index into TX or RX zero-copy pool */
    uint16_t len;          /* 0..S5_NET_ZC_SLOT_SIZE (2048) */
    uint8_t  proto;        /* S5_NET_ZC_PROTO_TCP or S5_NET_ZC_PROTO_UDP */
    uint8_t  flags;        /* reserved, 0 */
    uint16_t peer_port;    /* UDP peer port (host byte order; 0 for TCP) */
    uint32_t peer_ipv4_be; /* UDP peer IPv4 (network byte order; 0 for TCP) */
    uint32_t reserved;     /* reserved, 0 (16-byte aligned descriptor) */
} S5NetZcDesc;

typedef struct {
    uint16_t local_port; /* 0 = ephemeral OS port */
    uint16_t flags;      /* S5_NET_UDP_FLAG_* */
} S5NetUdpOpenReq;

typedef struct {
    uint32_t peer_ipv4_be; /* network byte order */
    uint16_t peer_port;    /* host byte order */
    uint16_t flags;        /* reserved, 0 */
} S5NetUdpDgramHdr;

typedef struct {
    uint16_t port;
    uint16_t backlog;
} S5NetListenReq;

typedef struct {
    uint32_t ipv4_be;
    uint16_t port;
    uint16_t reserved;
} S5NetConnectReq;

typedef struct {
    uint8_t  wifi_up;
    uint8_t  reserved[3];
    uint32_t ipv4_be;
    char     if_name[16];
} S5NetWifiStatusPayload;

typedef struct {
    int32_t  listener_id;
    uint32_t peer_ipv4_be;
    uint16_t peer_port;
    uint16_t reserved;
} S5NetAcceptEv;

/* Public status snapshot returned by api->net_get_status() */
typedef struct {
    uint8_t  enabled;       /* 1 if RTOS network layer enabled */
    uint8_t  linux_ready;   /* 1 if Linux s5netd acknowledged SHM */
    uint8_t  wifi_up;       /* 1 if wlan0 has valid IPv4 */
    uint8_t  active_conns;  /* active TCP connection count */
    uint32_t ipv4_be;       /* network byte order (e.g. 192.168.54.1) */
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    char     if_name[16];
} S5NetStatus;

/* Event types delivered to plugin callbacks */
#define S5_NET_EV_CONNECTED       1u
#define S5_NET_EV_DATA            2u
#define S5_NET_EV_CLOSED          3u
#define S5_NET_EV_TICK            4u /* Fired per poll tick ONLY for active TCP/UDP sockets when enabled */
#define S5_NET_EV_UDP_RECV        5u /* Datagram received on UDP socket with sender IP & port */
#define S5_NET_EV_PHYS_DONE       6u /* Plan B SEND_PHYS completed (data = S5NetSendPhysDone *) */
#define S5_NET_EV_RECV_PHYS_DONE  7u /* Plan B RECV_PHYS completed (data = S5NetRecvPhysDone *) */
#define S5_NET_EV_BUDP_OPENED    10u /* BUDP channel bound & ready (call s5_net_budp_get_port) */
#define S5_NET_EV_BUDP_TX_DONE   11u /* BUDP phys DRAM TX done (done != NULL) */
#define S5_NET_EV_BUDP_RX_DONE   12u /* BUDP phys DRAM RX done (done != NULL, D-cache cleaned) */
#define S5_NET_EV_BUDP_CLOSED    13u /* BUDP channel closed or open failed */

typedef void (*s5_net_accept_cb)(void *ctx, int32_t listener_id, int32_t conn_id,
                                 uint32_t peer_ipv4_be, uint16_t peer_port);
typedef void (*s5_net_event_cb)(void *ctx, int32_t conn_id, uint32_t ev_type,
                                const uint8_t *data, uint32_t len);
typedef void (*s5_net_udp_cb)(void *ctx, int32_t udp_id, uint32_t ev_type,
                              uint32_t peer_ipv4_be, uint16_t peer_port,
                              const uint8_t *data, uint32_t len);
typedef void (*s5_net_budp_cb)(void *ctx, int32_t budp_id, uint32_t ev_type,
                               const S5NetBudpDone *done);
typedef void (*s5_net_wifi_scan_cb)(void *ctx, const S5NetWifiScanResult *res);
typedef void (*s5_net_c3_exec_cb)(void *ctx, uint32_t seq, int is_done, int32_t exit_code,
                                  const uint8_t *data, uint32_t len);

/* Core runtime API (implemented in sdk/src/s5_net.c) */
void s5_net_init(void);
void s5_net_prepare_shutdown(void);
void s5_net_shutdown(void);
void s5_net_shutdown_poweroff(void);
void s5_net_release_owner(int32_t owner_slot);
int  s5_net_set_enabled(int enable);
int  s5_net_is_enabled(void);
int  s5_net_get_status(S5NetStatus *out);
int  s5_net_get_sta_info(S5NetStaInfo *out);
void s5_net_set_wifi_scan_cb(s5_net_wifi_scan_cb cb, void *ctx);
/* Listener authentication flags for s5_net_tcp_listen_ex() */
#define S5_NET_LISTEN_F_NO_AUTH      (1u << 0) /* Explicit Core-only exemption (plugins use net_is_auth_exempt_name) */
#define S5_NET_LISTEN_F_REQUIRE_AUTH (1u << 1) /* Force LATH auth gate even for Core callers */

int  s5_net_get_entropy(uint8_t out32[32]);
int  s5_net_tcp_listen(uint16_t port, s5_net_accept_cb on_accept, s5_net_event_cb on_event, void *ctx);
int  s5_net_tcp_listen_ex(uint16_t port, uint32_t flags,
                          s5_net_accept_cb on_accept, s5_net_event_cb on_event, void *ctx);
int  s5_net_tcp_unlisten(int32_t listener_id);
int  s5_net_tcp_connect(uint32_t ipv4_be, uint16_t port, s5_net_event_cb on_event, void *ctx);
int  s5_net_tcp_send(int32_t conn_id, const void *data, uint32_t len);
int  s5_net_tcp_close(int32_t conn_id);
int  s5_net_udp_open(uint16_t local_port, uint32_t flags, s5_net_udp_cb on_event, void *ctx);
int  s5_net_udp_sendto(int32_t udp_id, uint32_t peer_ipv4_be, uint16_t peer_port,
                       const void *data, uint32_t len);
int   s5_net_udp_close(int32_t udp_id);
uint16_t s5_net_udp_get_port(int32_t udp_id);
int   s5_net_wifi_ctrl(const S5NetWifiCtrlReq *req);
int   s5_net_send_phys(int32_t handle, const S5NetSendPhysDesc *desc);
int   s5_net_recv_phys(int32_t conn_id, const S5NetRecvPhysDesc *desc);
int      s5_net_budp_open(uint16_t local_port, uint16_t flags, s5_net_budp_cb on_event, void *ctx);
int      s5_net_budp_send_phys(int32_t budp_id, const S5NetBudpXfer *xfer);
int      s5_net_budp_recv_phys(int32_t budp_id, const S5NetBudpXfer *xfer);
int      s5_net_budp_close(int32_t budp_id);
uint16_t s5_net_budp_get_port(int32_t budp_id);
int   s5_net_c3_exec(const char *cmd, s5_net_c3_exec_cb cb, void *ctx, uint32_t *out_seq);
void  s5_net_c3_exec_abort(uint32_t seq);
/* Plan A: Fixed-Slot Zero-Copy Packet Pool API (64 x 2 KiB TX + 64 x 2 KiB RX) */
void *s5_net_zc_tx_alloc(int32_t *out_slot);
void  s5_net_zc_tx_free(int32_t slot_id);
int   s5_net_zc_tx_send_tcp(int32_t slot_id, int32_t conn_id, uint32_t len);
int   s5_net_zc_tx_send_udp(int32_t slot_id, int32_t udp_id, uint32_t peer_ipv4_be,
                            uint16_t peer_port, uint32_t len);
int   s5_net_zc_rx_retain(const void *buf);
void  s5_net_zc_rx_release(int32_t slot_id);
int   s5_net_poll(void);

#ifdef S5_HOST_TEST
void s5_net_host_set_shm(void *shm_base);
#endif

#endif /* S5_NET_ABI_H */
