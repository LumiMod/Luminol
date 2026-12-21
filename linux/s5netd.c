/* ============================================================================
 * s5netd — Ultra-Minimal CPU3 Linux Network Bridge for Panasonic Lumix DC-S5
 *
 * Bundled inside A:\S5_DK.BIN (S5BD trailer) and launched on-demand by CPU3
 * Stage-1 /usr/pvc/bin/s5ldr (/dev/icc2).
 * Zero glibc dependency (compiled via arm-none-eabi-gcc + raw ARM EABI syscalls).
 *
 * Lifecycle & Strict Zero-Overhead Guarantee:
 *   - Control doorbell runs on /dev/icc3 (0xC003); SHM at 0x87A00000 (384 KiB).
 *   - On startup, if SHM already has magic=="S5NT" & rtos_enabled==1, immediately
 *     enters active session (zero race under s5ldr); otherwise polls /dev/icc3 up
 *     to 5 s for S5_NET_ICC_ENABLE before exiting cleanly.
 *   - Before setting linux_ready=1, stages optional companion s5_sae.ko from DRAM
 *     into /tmp/s5_sae.ko after strict whitelist + ELF + CRC32 verification.
 *   - On S5_NET_ICC_DISABLE (or rtos_enabled == 0): tears down Wi-Fi/BT/sockets,
 *     unloads s5_sae.ko, unlinks /tmp/s5_sae.ko, unmaps SHM, and exits 0 so s5ldr
 *     reaps it, deletes /tmp/s5_c3, and returns to 0% CPU sleep.
 * ============================================================================ */

#include <stdint.h>
#include "arm_nolibc.h"
#include "s5_cpu3_abi.h"
#include "s5_net_abi.h"

#define LISTEN_INVALID_FD (-1)
#define CONN_INVALID_FD   (-1)
#define CONN_TX_BUF_CAP   32768u

#ifndef MSG_PEEK
#define MSG_PEEK          0x0002
#endif

/* Pure CPU3 Linux benchmark modes intercepted on Bench Server port 2224:
 *   11 = CPU3_RX (PC -> CPU3 sink), 12 = CPU3_TX (CPU3 -> PC blast), 13 = CPU3_PING.
 * Bypasses RTOS SHM & 60 Hz poll to isolate MT6630 SDIO + CPU3 TCP/IP ceiling. */
#define S5_BENCH_PORT           2224u
#define S5_BENCH_REQ_MAGIC      0x4D423553u /* "S5BM" */
#define S5_BENCH_RSP_MAGIC      0x52423553u /* "S5BR" */
#define S5_BENCH_ST_PROBE       1u
#define S5_BENCH_MODE_CPU3_RX     11u
#define S5_BENCH_MODE_CPU3_TX     12u
#define S5_BENCH_MODE_CPU3_PING   13u
#define S5_BENCH_MODE_CPU3_DIAG   14u
#define S5_BENCH_MODE_CPU3_UDP_RX  15u
#define S5_BENCH_MODE_CPU3_UDP_TX  16u
#define S5_BENCH_MODE_CPU3_BUDP_RX 17u
#define S5_BENCH_MODE_CPU3_BUDP_TX 18u
#define S5_BENCH_MAX_BYTES         (256u * 1024u * 1024u)
#define S5_BENCH_UDP_PKT_SZ        1472u
#define S5_BUDP_PAY_SZ             1464u /* 8B hdr {seq, len} + 1464B = 1472B */
#define S5_BUDP_SACK_MAGIC         0x4B434153u /* "SACK" */
#define S5_BUDP_WIN                256u

typedef struct {
    int      fd;
    uint16_t port;
    uint8_t  active;
    uint8_t  pad;
} ListenSlot;

typedef struct {
    int               fd;
    uint8_t           active;
    uint8_t           connecting;
    uint8_t           phys_active;
    uint8_t           phys_q_valid;
    uint8_t           phys_done_cnt;
    uint8_t           rx_eof;
    uint8_t           close_pending;
    uint8_t           owner_lid;
    uint8_t           bench_state;
    uint8_t           bench_pad[3];
    uint32_t          bench_target;
    uint32_t          bench_done;
    uint32_t          bench_t0_ms;
    uint32_t          bench_pkts;
    uint32_t          peer_ipv4_be;
    int32_t           close_reason;
    uint32_t          tx_stall_ms;
    uint32_t          tx_off;
    uint32_t          tx_len;
    void             *phys_mmap;
    uint32_t          phys_map_len;
    const uint8_t    *phys_src;
    uint32_t          phys_len;
    uint32_t          phys_off;
    uint32_t          phys_token;
    S5NetSendPhysDesc phys_q;
    uint32_t          phys_done_tok[2];
    int32_t           phys_done_rc[2];
    uint8_t           rx_phys_active;
    uint8_t           rx_phys_done_cnt;
    uint8_t           rx_phys_stage_len;
    uint8_t           rx_phys_pad;
    uint32_t          rx_phys_pa;
    uint32_t          rx_phys_len;
    uint32_t          rx_phys_off;
    uint32_t          rx_phys_tok;
    uint32_t          rx_phys_done_tok[2];
    int32_t           rx_phys_done_rc[2];
    uint8_t           rx_phys_stage[64];
    uint8_t           tx_buf[CONN_TX_BUF_CAP];
} ConnSlot;

static uint8_t s_inbound_cursor = 0u;

static volatile int          s_sigterm      = 0;
static volatile S5NetShmHdr *s_active_hdr   = 0;
static volatile S5NetShmHdr *s_teardown_hdr = 0;

static void on_sigterm(int sig) { (void)sig; s_sigterm = 1; }

static inline int s5netd_should_stop(void) {
    if (s_sigterm) return 1;
    volatile S5NetShmHdr *h = s_active_hdr;
    if (h && (h->rtos_enabled == 0u || h->magic != S5_NET_SHM_MAGIC)) return 1;
    return 0;
}

#define S5_DMA_CACHE_BUF_CAP  1081344u /* 1056 KiB bounce buffer for /proc/s5_dma */
static int      s_proc_dma_fd   = -1;  /* /proc/s5_dma MT_DEVICE_CACHED + DCIMVAC helper */
static int      s_mem_fd        = -1;  /* Active /dev/mem fd for pipelined SEND_PHYS promotion */
static uint8_t  s_dma_buf_busy  = 0u;
static uint8_t *s_dma_cache_buf = 0;   /* Lazily mmap'd on first DMA; munmap'd on session exit */

typedef struct {
    int      fd;
    uint16_t local_port;
    uint8_t  active;
    uint8_t  pad;
} UdpSlot;

static ListenSlot s_listeners[S5_NET_MAX_LISTENERS];
static ConnSlot   s_conns[S5_NET_MAX_CONNS];
static UdpSlot    s_udps[S5_NET_MAX_UDP];
static uint8_t    s_frame_tmp[S5_NET_MAX_FRAME_PAYLOAD] __attribute__((aligned(4)));
static uint8_t    s_bench_buf[65536] __attribute__((aligned(64)));
static uint8_t  s_zc_rx_cursor = 0u;
static uint32_t s_last_io_ms   = 0u;
static int      s_bench_udp_fd        = -1;
static int32_t  s_bench_udp_cid       = -1;
static uint32_t s_bench_udp_peer_ip   = 0u;
static uint16_t s_bench_udp_peer_port = 0u;
static uint32_t s_bench_udp_last_ms   = 0u;
static uint32_t s_budp_total_pkts     = 0u;
static uint32_t s_budp_base           = 0u;
static uint32_t s_budp_next           = 0u;
static uint32_t s_budp_since_sack     = 0u;
static uint32_t s_budp_last_sack_ms   = 0u;
static uint32_t s_budp_rtx_cnt        = 0u;
static uint32_t s_budp_mask[8];
static uint16_t s_budp_tx_ms[S5_BUDP_WIN];
#define S5_UDP_MMSG_BATCH 32u
static struct linux_mmsghdr     s_udp_mmsg[S5_UDP_MMSG_BATCH];
static struct linux_iovec       s_udp_iov[S5_UDP_MMSG_BATCH];
static struct linux_sockaddr_in s_udp_mpeer[S5_UDP_MMSG_BATCH];
static uint8_t                  s_bench_udp_connected = 0u;

/* Generic Reliable Bulk-UDP (BUDP) Channels (S5NetSvc v3) */
typedef struct {
    int            fd;
    uint16_t       local_port;
    uint16_t       flags;
    uint8_t        active;
    uint8_t        mode;         /* 0 = idle, 1 = TX active, 2 = RX active */
    uint8_t        done_pending;
    uint8_t        done_is_rx;
    uint8_t       *buf;          /* Lazily mmap'd 1 MiB staging buffer (0 B idle RAM) */
    uint32_t       phys_addr;
    uint32_t       len;
    uint32_t       token;
    uint32_t       peer_ipv4_be;
    uint16_t       peer_port;
    uint16_t       pad;
    uint32_t       timeout_ms;
    uint32_t       t0_ms;
    uint32_t       last_io_ms;
    uint32_t       last_sack_ms;
    uint32_t       total_pkts;
    uint32_t       base;
    uint32_t       next;
    uint32_t       since_sack;
    uint32_t       rtx_cnt;
    uint32_t       mask[8];
    uint16_t       tx_ms[S5_NET_BUDP_WIN];
    S5NetBudpDone  pending_done;
} BudpSlot;

static BudpSlot                 s_budps[S5_NET_MAX_BUDP];
static struct linux_iovec       s_budp_tx_iov[S5_UDP_MMSG_BATCH][2];
static uint32_t                 s_budp_tx_hdr[S5_UDP_MMSG_BATCH][3];

static void budp_close_all(void);

static void bench_udp_close(void) {
    if (s_bench_udp_fd >= 0) (void)sys_close(s_bench_udp_fd);
    s_bench_udp_fd        = -1;
    s_bench_udp_cid       = -1;
    s_bench_udp_peer_ip   = 0u;
    s_bench_udp_peer_port = 0u;
    s_bench_udp_last_ms   = 0u;
    s_bench_udp_connected = 0u;
    s_budp_total_pkts     = 0u;
    s_budp_base           = 0u;
    s_budp_next           = 0u;
    s_budp_since_sack     = 0u;
    s_budp_last_sack_ms   = 0u;
    s_budp_rtx_cnt        = 0u;
    for (uint32_t k = 0u; k < 8u; ++k) s_budp_mask[k] = 0u;
}

/* Single-slot non-blocking CPU3 Linux shell runner (only reachable via authenticated RTOS netssh) */
typedef struct {
    int32_t  pid;
    int      pipe_fd;
    int32_t  req_seq;
    uint32_t t0_ms;
    int32_t  done_rc;
    uint8_t  active;
    uint8_t  done_pending;
    uint8_t  pad[2];
} C3ShSlot;

static C3ShSlot s_c3sh = { -1, -1, 0, 0u, 0, 0u, 0u, { 0u, 0u } };

static void *k_memset(void *dst, int c, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = (uint8_t)c;
    return dst;
}

static void *k_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)dst;
        const uint32_t *sw = (const uint32_t *)src;
        uint32_t words = n >> 2;
        for (uint32_t w = 0u; w < words; ++w) dw[w] = sw[w];
        uint32_t done = words << 2;
        d += done; s += done; n -= done;
    }
    while (n--) *d++ = *s++;
    return dst;
}

static void k_strncpy(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0u;
    if (cap == 0u) return;
    while (i + 1u < cap && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int k_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static inline void dmb_sy(void) {
    __asm__ volatile("dmb sy" ::: "memory");
}

static inline void s5netd_bump_teardown_ticks(void) {
    volatile S5NetShmHdr *h = s_teardown_hdr;
    if (h) {
        h->linux_ticks = h->linux_ticks + 1u;
        dmb_sy();
    }
}

static int zc_rx_has_free(volatile uint8_t *shm) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    dmb_sy();
    for (uint32_t n = 0u; n < S5_NET_ZC_RX_SLOTS; ++n) {
        uint32_t s = ((uint32_t)s_zc_rx_cursor + n) & (S5_NET_ZC_RX_SLOTS - 1u);
        if (hdr->zc_rx_owner[s] == S5_NET_ZC_FREE) return 1;
    }
    return 0;
}

static int zc_rx_alloc(volatile uint8_t *shm) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    dmb_sy();
    for (uint32_t n = 0u; n < S5_NET_ZC_RX_SLOTS; ++n) {
        uint32_t s = ((uint32_t)s_zc_rx_cursor + n) & (S5_NET_ZC_RX_SLOTS - 1u);
        if (hdr->zc_rx_owner[s] == S5_NET_ZC_FREE) {
            hdr->zc_rx_owner[s] = S5_NET_ZC_PRODUCER;
            s_zc_rx_cursor = (uint8_t)((s + 1u) & (S5_NET_ZC_RX_SLOTS - 1u));
            return (int)s;
        }
    }
    return -1;
}

static void set_nonblock(int fd) {
    int fl = sys_fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)sys_fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* ========================= SHARED RING HELPERS =========================== */

static void *k_memmove(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

static uint32_t ring_used(uint32_t head, uint32_t tail, uint32_t cap) {
    if (head >= cap || tail >= cap) return 0u;
    return (head >= tail) ? (head - tail) : (cap - tail + head);
}

static uint32_t ring_free(uint32_t head, uint32_t tail, uint32_t cap) {
    if (cap == 0u || head >= cap || tail >= cap) return 0u;
    return (cap - 1u) - ring_used(head, tail, cap);
}

static void copy_from_ring_seg(uint8_t *dst, const volatile uint8_t *src, uint32_t len) {
    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)(void *)dst;
        const volatile uint32_t *sw = (const volatile uint32_t *)(const void *)src;
        uint32_t words = len >> 2;
        for (uint32_t w = 0u; w < words; ++w) dw[w] = sw[w];
        i = words << 2;
    }
    for (; i < len; ++i) dst[i] = src[i];
}

static void copy_to_ring_seg(volatile uint8_t *dst, const uint8_t *src, uint32_t len) {
    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
        volatile uint32_t *dw = (volatile uint32_t *)(void *)dst;
        const uint32_t *sw = (const uint32_t *)(const void *)src;
        uint32_t words = len >> 2;
        for (uint32_t w = 0u; w < words; ++w) dw[w] = sw[w];
        i = words << 2;
    }
    for (; i < len; ++i) dst[i] = src[i];
}

static void ring_read_bytes(const volatile uint8_t *buf, uint32_t cap, uint32_t pos,
                            uint8_t *dst, uint32_t len) {
    if (len == 0u) return;
    uint32_t first = cap - pos;
    if (first > len) first = len;
    copy_from_ring_seg(dst, buf + pos, first);
    if (len > first)
        copy_from_ring_seg(dst + first, buf, len - first);
}

static void ring_write_bytes(volatile uint8_t *buf, uint32_t cap, uint32_t pos,
                             const uint8_t *src, uint32_t len) {
    if (len == 0u) return;
    uint32_t first = cap - pos;
    if (first > len) first = len;
    copy_to_ring_seg(buf + pos, src, first);
    if (len > first)
        copy_to_ring_seg(buf, src + first, len - first);
}

/* Push a Linux -> RTOS frame into RX ring */
static int shm_push_rx(volatile uint8_t *shm, uint16_t type, int32_t handle,
                       const void *payload, uint16_t len) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    volatile uint8_t *rx_buf = shm + S5_NET_RX_RING_OFF;
    uint32_t cap = hdr->rx_cap;
    if (cap == 0u || cap > S5_NET_RX_RING_CAP) return -1;

    uint32_t pad_len = (len + 3u) & ~3u;
    uint32_t total = (uint32_t)sizeof(S5NetFrameHdr) + pad_len;

    uint32_t head = hdr->rx_head;
    uint32_t tail = hdr->rx_tail;
    dmb_sy();
    if (head >= cap || tail >= cap || ring_free(head, tail, cap) < total) {
        hdr->linux_drops++;
        return -1;
    }

    S5NetFrameHdr fh;
    fh.type = type;
    fh.len = len;
    fh.handle = handle;

    uint32_t pos = head;
    ring_write_bytes(rx_buf, cap, pos, (const uint8_t *)&fh, (uint32_t)sizeof(fh));
    pos = (pos + (uint32_t)sizeof(fh)) % cap;
    if (len > 0u && payload) {
        ring_write_bytes(rx_buf, cap, pos, (const uint8_t *)payload, len);
        pos = (pos + len) % cap;
    }
    if (pad_len > len) {
        uint8_t zeros[4] = { 0u, 0u, 0u, 0u };
        ring_write_bytes(rx_buf, cap, pos, zeros, pad_len - len);
        pos = (pos + (pad_len - len)) % cap;
    }
    dmb_sy();
    hdr->rx_head = pos;
    hdr->rx_frames++;
    hdr->rx_bytes += len;
    dmb_sy();
    return 0;
}

/* Peek header (and optional leading payload bytes) of next RTOS -> Linux frame without consuming it */
static int shm_peek_tx_hdr(volatile uint8_t *shm, S5NetFrameHdr *out_hdr,
                           void *out_pay_prefix, uint32_t pay_prefix_len) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    volatile uint8_t *tx_buf = shm + S5_NET_TX_RING_OFF;
    uint32_t cap = hdr->tx_cap;
    if (cap == 0u || cap > S5_NET_TX_RING_CAP) return 0;
    uint32_t head = hdr->tx_head;
    uint32_t tail = hdr->tx_tail;
    dmb_sy();
    if (head >= cap || tail >= cap) return 0;
    uint32_t avail = ring_used(head, tail, cap);
    if (avail < (uint32_t)sizeof(S5NetFrameHdr)) return 0;
    ring_read_bytes(tx_buf, cap, tail, (uint8_t *)out_hdr, (uint32_t)sizeof(*out_hdr));
    if (out_pay_prefix && pay_prefix_len > 0u) {
        if (avail < (uint32_t)sizeof(S5NetFrameHdr) + pay_prefix_len || out_hdr->len < pay_prefix_len)
            return 0;
        uint32_t pos = (tail + (uint32_t)sizeof(S5NetFrameHdr)) % cap;
        ring_read_bytes(tx_buf, cap, pos, (uint8_t *)out_pay_prefix, pay_prefix_len);
    }
    return 1;
}

/* Pop a RTOS -> Linux frame from TX ring; returns 1 if popped, 0 if empty */
static int shm_pop_tx(volatile uint8_t *shm, S5NetFrameHdr *out_hdr, uint8_t *out_payload) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    volatile uint8_t *tx_buf = shm + S5_NET_TX_RING_OFF;
    uint32_t cap = hdr->tx_cap;
    if (cap == 0u || cap > S5_NET_TX_RING_CAP) return 0;

    uint32_t head = hdr->tx_head;
    uint32_t tail = hdr->tx_tail;
    dmb_sy();
    if (head >= cap || tail >= cap) {
        hdr->tx_tail = 0u;
        hdr->linux_drops++;
        dmb_sy();
        return 0;
    }
    uint32_t avail = ring_used(head, tail, cap);
    if (avail < (uint32_t)sizeof(S5NetFrameHdr)) return 0;

    S5NetFrameHdr fh;
    ring_read_bytes(tx_buf, cap, tail, (uint8_t *)&fh, (uint32_t)sizeof(fh));
    if (fh.len > S5_NET_MAX_FRAME_PAYLOAD) {
        /* Corrupt ring framing -> resync tail to head */
        hdr->tx_tail = head;
        hdr->linux_drops++;
        dmb_sy();
        return 0;
    }
    uint32_t pad_len = (fh.len + 3u) & ~3u;
    uint32_t total = (uint32_t)sizeof(fh) + pad_len;
    if (avail < total) return 0;

    uint32_t pos = (tail + (uint32_t)sizeof(fh)) % cap;
    if (fh.len > 0u)
        ring_read_bytes(tx_buf, cap, pos, out_payload, fh.len);
    pos = (tail + total) % cap;
    dmb_sy();
    hdr->tx_tail = pos;
    dmb_sy();
    *out_hdr = fh;
    return 1;
}

#include "s5netd_bt.h"

/* ========================= WI-FI STATUS PROBE ============================ */

static void probe_wifi_status(volatile uint8_t *shm, int force_push);
static void tune_tcp_sysctls(int high_speed);

#include "s5netd_wifi.h"

static void probe_wifi_status(volatile uint8_t *shm, int force_push) {
    static const char *const IFACES_STA[4] = { "wlan0", "ap0", "p2p0", "eth0" };
    static const char *const IFACES_AP[4]  = { "ap0", "wlan0", "p2p0", "eth0" };
    const char *const *ifaces = s_wifi_ap_owned ? IFACES_AP : IFACES_STA;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;

    uint8_t  found_up = 0u;
    uint32_t found_ip = 0u;
    const char *found_if = "";

    int s = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s >= 0) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            struct linux_ifreq ifr;
            k_memset(&ifr, 0, sizeof(ifr));
            k_strncpy(ifr.ifr_name, ifaces[i], sizeof(ifr.ifr_name));
            if (sys_ioctl(s, SIOCGIFFLAGS, &ifr) < 0) continue;
            uint16_t flags = (uint16_t)ifr.ifr_data[0] | ((uint16_t)ifr.ifr_data[1] << 8);
            if (!(flags & IFF_UP)) continue;

            k_memset(&ifr, 0, sizeof(ifr));
            k_strncpy(ifr.ifr_name, ifaces[i], sizeof(ifr.ifr_name));
            if (sys_ioctl(s, SIOCGIFADDR, &ifr) < 0) continue;
            /* struct sockaddr_in starts at ifr_data[0]; sin_addr at +4 */
            uint32_t ip = 0u;
            k_memcpy(&ip, &ifr.ifr_data[4], 4u);
            if (ip != 0u) {
                found_up = 1u;
                found_ip = ip;
                found_if = ifaces[i];
                break;
            }
        }
        (void)sys_close(s);
    }

    int changed = (hdr->wifi_up != (uint32_t)found_up) || (hdr->ipv4_be != found_ip);
    hdr->wifi_up = found_up;
    hdr->ipv4_be = found_ip;
    k_strncpy(hdr->if_name, found_if, sizeof(hdr->if_name));
    dmb_sy();

    if (changed || force_push) {
        S5NetWifiStatusPayload p;
        k_memset(&p, 0, sizeof(p));
        p.wifi_up = found_up;
        p.ipv4_be = found_ip;
        k_strncpy(p.if_name, found_if, sizeof(p.if_name));
        (void)shm_push_rx(shm, S5_NET_MSG_WIFI_STATUS, 0, &p, (uint16_t)sizeof(p));
    }
}

/* ========================= SOCKET MANAGEMENT ============================= */

static void close_all_sockets(void) {
    bench_udp_close();
    budp_close_all();
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        if (s_listeners[i].active && s_listeners[i].fd >= 0)
            (void)sys_close(s_listeners[i].fd);
        s_listeners[i].fd = LISTEN_INVALID_FD;
        s_listeners[i].active = 0u;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        if (s_conns[i].phys_active && s_conns[i].phys_mmap) {
            (void)sys_munmap(s_conns[i].phys_mmap, s_conns[i].phys_map_len);
            s_conns[i].phys_mmap = 0;
        }
        s_conns[i].phys_active = 0u;
        s_conns[i].phys_q_valid = 0u;
        s_conns[i].phys_src = 0;
        s_conns[i].rx_phys_active = 0u;
        s_conns[i].rx_phys_done_cnt = 0u;
        s_conns[i].rx_phys_stage_len = 0u;
        if (s_conns[i].active && s_conns[i].fd >= 0)
            (void)sys_close(s_conns[i].fd);
        s_conns[i].fd = CONN_INVALID_FD;
        s_conns[i].active = 0u;
        s_conns[i].connecting = 0u;
        s_conns[i].bench_state = 0u;
        s_conns[i].bench_target = 0u;
        s_conns[i].bench_done = 0u;
        s_conns[i].bench_t0_ms = 0u;
        s_conns[i].bench_pkts = 0u;
        s_conns[i].tx_off = 0u;
        s_conns[i].tx_len = 0u;
    }
    s_dma_buf_busy = 0u;
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        if (s_udps[i].active && s_udps[i].fd >= 0)
            (void)sys_close(s_udps[i].fd);
        s_udps[i].fd = -1;
        s_udps[i].active = 0u;
        s_udps[i].local_port = 0u;
    }
}

static void conn_try_flush_phys_done(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    if (!shm) return;
    while (c->phys_done_cnt > 0u) {
        S5NetSendPhysDone done;
        k_memset(&done, 0, sizeof(done));
        done.token = c->phys_done_tok[0];
        done.bytes_or_err = c->phys_done_rc[0];
        done.proto = S5_NET_ZC_PROTO_TCP;
        if (shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, (int32_t)cid, &done, (uint16_t)sizeof(done)) != 0)
            break;
        if (c->phys_done_cnt > 1u) {
            c->phys_done_tok[0] = c->phys_done_tok[1];
            c->phys_done_rc[0]  = c->phys_done_rc[1];
        }
        c->phys_done_cnt--;
    }
}

static void conn_queue_phys_done(volatile uint8_t *shm, uint32_t cid, uint32_t tok, int32_t bytes_or_err) {
    ConnSlot *c = &s_conns[cid];
    if (!shm) return;
    conn_try_flush_phys_done(shm, cid);
    if (c->phys_done_cnt == 0u) {
        S5NetSendPhysDone done;
        k_memset(&done, 0, sizeof(done));
        done.token = tok;
        done.bytes_or_err = bytes_or_err;
        done.proto = S5_NET_ZC_PROTO_TCP;
        if (shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, (int32_t)cid, &done, (uint16_t)sizeof(done)) == 0)
            return;
    }
    if (c->phys_done_cnt < 2u) {
        uint8_t idx = c->phys_done_cnt++;
        c->phys_done_tok[idx] = tok;
        c->phys_done_rc[idx]  = bytes_or_err;
    }
}

static void conn_finish_phys(volatile uint8_t *shm, uint32_t cid, int32_t bytes_or_err) {
    ConnSlot *c = &s_conns[cid];
    if (!c->phys_active) return;
    if (s_dma_cache_buf && c->phys_src == s_dma_cache_buf) s_dma_buf_busy = 0u;
    if (c->phys_mmap) {
        (void)sys_munmap(c->phys_mmap, c->phys_map_len);
        c->phys_mmap = 0;
    }
    uint32_t tok = c->phys_token;
    c->phys_active = 0u;
    c->phys_src = 0;
    c->phys_len = 0u;
    c->phys_off = 0u;
    c->phys_map_len = 0u;
    if (shm) {
        conn_queue_phys_done(shm, cid, tok, bytes_or_err);
    }
}

static void set_tcp_keepalive(int fd) {
    int one = 1;
    int idle = 15;
    int intvl = 5;
    int cnt = 3;
    /* Strictly shorter than RTOS 15s Plan-B DMA watchdog so CPU3 never accesses
     * a freed/reused RTOS physical buffer after RTOS watchdog expiration! */
    int uto = 9000;
    (void)sys_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)sys_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    (void)sys_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    (void)sys_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    (void)sys_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    (void)sys_setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &uto, sizeof(uto));
}

static void apply_tcp_quickack(int fd) {
    if (fd >= 0) {
        int one = 1;
        (void)sys_setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
    }
}

/* Promote bulk TX sockets to IEEE 802.11e WMM AC_VI (DSCP CS5 / UP=5: TXOP=3.008ms,
 * CWmin=7, AIFSN=2) for +26% MT6630 airtime efficiency without starving AC_BE control traffic
 * (protected by s5_sae.ko Tc1MinRsv=6). */
static void apply_wmm_ac_vi(int fd) {
    if (fd >= 0) {
        int tos  = 0xA0;
        int prio = 5;
        (void)sys_setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
        (void)sys_setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));
    }
}

static void conn_try_flush_rx_phys_done(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    if (!shm) return;
    while (c->rx_phys_done_cnt > 0u) {
        S5NetRecvPhysDone done;
        done.token        = c->rx_phys_done_tok[0];
        done.bytes_or_err = c->rx_phys_done_rc[0];
        if (shm_push_rx(shm, S5_NET_MSG_RECV_PHYS_DONE, (int32_t)cid, &done, (uint16_t)sizeof(done)) != 0)
            break;
        if (c->rx_phys_done_cnt > 1u) {
            c->rx_phys_done_tok[0] = c->rx_phys_done_tok[1];
            c->rx_phys_done_rc[0]  = c->rx_phys_done_rc[1];
        }
        c->rx_phys_done_cnt--;
    }
}

static void conn_queue_rx_phys_done(volatile uint8_t *shm, uint32_t cid, uint32_t tok, int32_t bytes_or_err) {
    ConnSlot *c = &s_conns[cid];
    if (!shm) return;
    conn_try_flush_rx_phys_done(shm, cid);
    if (c->rx_phys_done_cnt == 0u) {
        S5NetRecvPhysDone done;
        done.token        = tok;
        done.bytes_or_err = bytes_or_err;
        if (shm_push_rx(shm, S5_NET_MSG_RECV_PHYS_DONE, (int32_t)cid, &done, (uint16_t)sizeof(done)) == 0)
            return;
    }
    if (c->rx_phys_done_cnt < 2u) {
        uint8_t idx = c->rx_phys_done_cnt++;
        c->rx_phys_done_tok[idx] = tok;
        c->rx_phys_done_rc[idx]  = bytes_or_err;
    }
}

static void conn_try_flush_closed(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    if (!c->close_pending || !shm) return;
    int32_t r = c->close_reason;
    if (shm_push_rx(shm, S5_NET_MSG_CONN_CLOSED, (int32_t)cid, &r, (uint16_t)sizeof(r)) == 0)
        c->close_pending = 0u;
}

static int conn_flush_rx_phys_stage(int mem_fd, ConnSlot *c);

static void conn_close_slot(volatile uint8_t *shm, uint32_t cid, int notify, int32_t reason) {
    if (cid >= S5_NET_MAX_CONNS || !s_conns[cid].active) return;
    /* ALWAYS notify RTOS of aborted Plan B DMA (even on RTOS-initiated CLOSE_CONN where notify=0)
     * so RTOS never deadlocks dma_inflight or leaks double-buffered DMA slabs! */
    int32_t abort_rc = (reason < 0) ? reason : -32;
    if (s_conns[cid].phys_active)
        conn_finish_phys(shm, cid, abort_rc);
    if (s_conns[cid].phys_q_valid) {
        uint32_t qtok = s_conns[cid].phys_q.token;
        s_conns[cid].phys_q_valid = 0u;
        conn_queue_phys_done(shm, cid, qtok, abort_rc);
    }
    if (s_conns[cid].rx_phys_active) {
        int wrc = conn_flush_rx_phys_stage(s_mem_fd, &s_conns[cid]);
        uint32_t rtok = s_conns[cid].rx_phys_tok;
        int32_t rrc;
        if (wrc < 0) rrc = wrc;
        else if (s_conns[cid].rx_phys_off > 0u) rrc = (int32_t)s_conns[cid].rx_phys_off;
        else rrc = (reason < 0) ? reason : (notify ? 0 : -32);
        s_conns[cid].rx_phys_active = 0u;
        s_conns[cid].rx_phys_stage_len = 0u;
        conn_queue_rx_phys_done(shm, cid, rtok, rrc);
    }
    if (s_bench_udp_cid == (int32_t)cid) bench_udp_close();
    if (s_conns[cid].fd >= 0) (void)sys_close(s_conns[cid].fd);
    s_conns[cid].fd = CONN_INVALID_FD;
    s_conns[cid].active = 0u;
    s_conns[cid].connecting = 0u;
    s_conns[cid].bench_state = 0u;
    s_conns[cid].bench_target = 0u;
    s_conns[cid].bench_done = 0u;
    s_conns[cid].bench_t0_ms = 0u;
    s_conns[cid].bench_pkts = 0u;
    s_conns[cid].rx_eof = 0u;
    s_conns[cid].tx_stall_ms = 0u;
    s_conns[cid].tx_off = 0u;
    s_conns[cid].tx_len = 0u;
    if (notify && shm) {
        if (shm_push_rx(shm, S5_NET_MSG_CONN_CLOSED, (int32_t)cid, &reason, (uint16_t)sizeof(reason)) != 0) {
            s_conns[cid].close_reason  = reason;
            s_conns[cid].close_pending = 1u;
        }
    }
}

static void refresh_entropy(volatile uint8_t *shm) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    int fd = sys_open("/dev/urandom", O_RDONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        uint8_t tmp[32];
        int32_t got = 0;
        while (got < 32) {
            int32_t n = sys_read(fd, tmp + got, (uint32_t)(32 - got));
            if (n > 0) got += n;
            else if (n != -EINTR) break;
        }
        (void)sys_close(fd);
        if (got == 32) {
            for (uint32_t i = 0u; i < 32u; ++i) hdr->entropy[i] = tmp[i];
            dmb_sy();
            hdr->entropy_seq++;
            dmb_sy();
        }
    }
}

static int conn_start_phys_tcp(int mem_fd, uint32_t cid, const S5NetSendPhysDesc *d) {
    ConnSlot *c = &s_conns[cid];
    /* Fast path (TCP): true WBWA cached Bank-0/1 copy via /proc/s5_dma
     * (__arm_ioremap(MT_DEVICE_CACHED) + DCIMVAC + __copy_to_user -> s_dma_cache_buf).
     * Eliminates ~80% of CPU3 copy load and mmap/munmap TLB shootdowns! */
    if (!s_dma_buf_busy && d->len <= S5_DMA_CACHE_BUF_CAP) {
        if (s_proc_dma_fd < 0) s_proc_dma_fd = sys_open("/proc/s5_dma", O_WRONLY | O_CLOEXEC, 0);
        if (s_proc_dma_fd >= 0 && !s_dma_cache_buf) {
            void *ab = sys_mmap_anon(S5_DMA_CACHE_BUF_CAP);
            if (ab != MAP_FAILED) s_dma_cache_buf = (uint8_t *)ab;
        }
        if (s_proc_dma_fd >= 0 && s_dma_cache_buf) {
            uint32_t dma_req[3] = { d->phys_addr, d->len, (uint32_t)(uintptr_t)s_dma_cache_buf };
            if (sys_write(s_proc_dma_fd, dma_req, 12u) == 12) {
                s_dma_buf_busy  = 1u;
                c->phys_mmap    = 0;
                c->phys_map_len = 0u;
                c->phys_src     = s_dma_cache_buf;
                c->phys_len     = d->len;
                c->phys_off     = 0u;
                c->phys_token   = d->token;
                c->phys_active  = 1u;
                return 0;
            } else {
                (void)sys_close(s_proc_dma_fd);
                s_proc_dma_fd = -1;
            }
        }
    }
    if (mem_fd < 0) return -12;
    uint32_t page_phys = d->phys_addr & ~4095u;
    uint32_t page_off  = d->phys_addr - page_phys;
    uint32_t map_len   = (page_off + d->len + 4095u) & ~4095u;
    void *v = sys_mmap_phys(map_len, PROT_READ, MAP_SHARED, mem_fd, page_phys);
    if (v == MAP_FAILED) return -12;
    dmb_sy();
    c->phys_mmap    = v;
    c->phys_map_len = map_len;
    c->phys_src     = (const uint8_t *)v + page_off;
    c->phys_len     = d->len;
    c->phys_off     = 0u;
    c->phys_token   = d->token;
    c->phys_active  = 1u;
    return 0;
}

static void conn_flush_tx(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    if (!c->active || c->fd < 0 || c->connecting) return;
    if (c->tx_len > 0u) {
        while (c->tx_off < c->tx_len) {
            int32_t n = sys_send(c->fd, c->tx_buf + c->tx_off, c->tx_len - c->tx_off, MSG_NOSIGNAL);
            if (n > 0) {
                c->tx_off += (uint32_t)n;
            } else if (n == -EAGAIN || n == -EINTR) {
                break;
            } else {
                conn_close_slot(shm, cid, 1, n);
                return;
            }
        }
        if (c->tx_off >= c->tx_len) {
            c->tx_off = 0u;
            c->tx_len = 0u;
        } else if (c->tx_off > 0u) {
            uint32_t rem = c->tx_len - c->tx_off;
            k_memmove(c->tx_buf, c->tx_buf + c->tx_off, rem);
            c->tx_off = 0u;
            c->tx_len = rem;
        }
    }
    /* Non-blocking Plan B zero-copy SEND_PHYS stream flush with instant 2-slot pipelining
     * (promotes queued phys_q immediately on completion with zero RTOS tick stall!). */
    for (int hop = 0; hop < 2 && c->active && c->tx_len == 0u && c->phys_active && !c->connecting; ++hop) {
        while (c->phys_off < c->phys_len) {
            int sflags = MSG_NOSIGNAL | (c->phys_q_valid ? MSG_MORE : 0);
            int32_t n = sys_send(c->fd, c->phys_src + c->phys_off, c->phys_len - c->phys_off, sflags);
            if (n > 0) {
                c->phys_off += (uint32_t)n;
                s_last_io_ms = sys_mono_ms();
            } else if (n == -EAGAIN || n == -EINTR) {
                return; /* Wait for next POLLOUT without blocking event loop! */
            } else {
                conn_close_slot(shm, cid, 1, n);
                return;
            }
        }
        conn_finish_phys(shm, cid, (int32_t)c->phys_off);
        if (c->phys_q_valid) {
            S5NetSendPhysDesc next = c->phys_q;
            c->phys_q_valid = 0u;
            int prc = conn_start_phys_tcp(s_mem_fd, cid, &next);
            if (prc < 0) {
                conn_queue_phys_done(shm, cid, next.token, prc);
                break;
            }
        }
    }
    if (c->active && c->tx_len == 0u && !c->phys_active && !c->phys_q_valid) {
        c->tx_stall_ms = 0u;
        if (c->rx_eof) {
            /* Half-closed peer finished receiving all queued response bytes: now close cleanly */
            conn_close_slot(shm, cid, 1, 0);
        }
    }
}

static int phys_range_allowed(uint32_t pa, uint32_t len, int is_write) {
    if (len == 0u || len > S5_NET_SEND_PHYS_MAX_LEN) return 0;
    if (is_write) {
        if ((pa & 63u) != 0u) return 0;
    } else {
        if ((pa & 31u) != 0u) return 0;
    }
    uint32_t end = pa + len;
    if (end <= pa) return 0;
    /* Red Line #3: NEVER touch 20_osdover (0x0F000000..0x0F9FFFFF -> phys 0x8F000000..0x8F9FFFFF) */
    if (pa < 0x8FA00000u && end > 0x8F000000u) return 0;
    /* Strict physical bus DRAM whitelist (MN2WS0310 / pvc03v):
     *   - 0x87A60000..0x87EE6FFF : PB3 heap fallback cave (strictly after s5_net SHM)
     *   - 0x88A67000..0x8EFFFFFF : Bank-0 RTOS data / OSD (READ-ONLY)
     *   - 0x8FA00000..0xBFFFFFFF : Bank-0 above 20_osdover (writes strictly >= 0x8FC00000 s5_heap)
     *   - 0xC0000000..0xFFFDFFFF : Bank-1 High DRAM
     * Hard-rejects MMIO, Linux RAM, EEPROM, 03_program/05_pb1/07_pb3/09_pb5, s5_net SHM, and 20_osdover. */
    if (pa >= 0x87A60000u && end <= 0x87EE7000u) return 1;
    if (!is_write) {
        if (pa >= 0x88A67000u && end <= 0x8F000000u) return 1;
        if (pa >= 0x8FA00000u && end <= 0xC0000000u) return 1;
    } else {
        if (pa >= 0x8FC00000u && end <= 0xC0000000u) return 1;
    }
    if (pa >= 0xC0000000u && end <= 0xFFFE0000u) return 1;
    return 0;
}

static void handle_send_phys(volatile uint8_t *shm, int mem_fd, int32_t handle,
                             const S5NetSendPhysDesc *d) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    S5NetSendPhysDone done;
    k_memset(&done, 0, sizeof(done));
    done.token = d->token;
    done.proto = d->proto;
    done.bytes_or_err = -22; /* -EINVAL */

    int valid_tcp_slot = (d->proto == S5_NET_ZC_PROTO_TCP &&
                          handle >= 0 && (uint32_t)handle < S5_NET_MAX_CONNS) ? 1 : 0;

    if (!phys_range_allowed(d->phys_addr, d->len, 0) || mem_fd < 0) {
        if (valid_tcp_slot) conn_queue_phys_done(shm, (uint32_t)handle, d->token, -22);
        else (void)shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, handle, &done, (uint16_t)sizeof(done));
        return;
    }

    if (d->proto == S5_NET_ZC_PROTO_TCP) {
        if (!valid_tcp_slot || !s_conns[handle].active || s_conns[handle].fd < 0) {
            done.bytes_or_err = -9; /* -EBADF */
            if (valid_tcp_slot) conn_queue_phys_done(shm, (uint32_t)handle, d->token, -9);
            else (void)shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, handle, &done, (uint16_t)sizeof(done));
            return;
        }
    } else if (d->proto == S5_NET_ZC_PROTO_UDP) {
        if (handle < 0 || (uint32_t)handle >= S5_NET_MAX_UDP ||
            !s_udps[handle].active || s_udps[handle].fd < 0 || d->peer_port == 0u) {
            done.bytes_or_err = -9;
            (void)shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, handle, &done, (uint16_t)sizeof(done));
            return;
        }
    } else {
        (void)shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, handle, &done, (uint16_t)sizeof(done));
        return;
    }

    /* TCP path: up to 2 in-flight SEND_PHYS descriptors (1 active + 1 queued) for
     * bubble-free double-buffered streaming via /proc/s5_dma (or /dev/mem fallback). */
    if (d->proto == S5_NET_ZC_PROTO_TCP) {
        ConnSlot *c = &s_conns[handle];
        if (s_wifi_high_speed) apply_wmm_ac_vi(c->fd);
        if (c->phys_active) {
            if (!c->phys_q_valid) {
                c->phys_q = *d;
                c->phys_q_valid = 1u;
                return;
            }
            conn_queue_phys_done(shm, (uint32_t)handle, d->token, -16); /* -EBUSY */
            return;
        }
        int prc = conn_start_phys_tcp(mem_fd, (uint32_t)handle, d);
        if (prc < 0) {
            conn_queue_phys_done(shm, (uint32_t)handle, d->token, prc);
            return;
        }
        conn_flush_tx(shm, (uint32_t)handle);
        return;
    }

    uint32_t page_phys = d->phys_addr & ~4095u;
    uint32_t page_off  = d->phys_addr - page_phys;
    uint32_t map_len   = (page_off + d->len + 4095u) & ~4095u;
    void *v = sys_mmap_phys(map_len, PROT_READ, MAP_SHARED, mem_fd, page_phys);
    if (v == MAP_FAILED) {
        done.bytes_or_err = -12; /* -ENOMEM */
        (void)shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, handle, &done, (uint16_t)sizeof(done));
        return;
    }

    const uint8_t *src = (const uint8_t *)v + page_off;
    dmb_sy();

    {
        /* Chunked UDP TX (optional 8B {token, offset} header per datagram) */
        if (s_wifi_high_speed) apply_wmm_ac_vi(s_udps[handle].fd);
        uint32_t mtu = d->chunk_mtu;
        if (mtu == 0u) mtu = 1440u;
        if (mtu > 1464u) mtu = 1464u;
        struct linux_sockaddr_in sa;
        k_memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port   = htons16(d->peer_port);
        sa.sin_addr   = d->peer_ipv4_be;

        uint32_t off = 0u;
        int32_t err = 0;
        while (off < d->len) {
            if (hdr->rtos_enabled == 0u) { err = -4; break; }
            uint32_t chunk = d->len - off;
            if (chunk > mtu) chunk = mtu;

            const uint8_t *tx_ptr = src + off;
            uint32_t tx_len = chunk;
            uint8_t pkt[1472];
            if (d->flags & S5_NET_SEND_PHYS_F_HDR) {
                uint32_t hdr8[2] = { d->token, off };
                k_memcpy(pkt, hdr8, 8u);
                k_memcpy(pkt + 8u, src + off, chunk);
                tx_ptr = pkt;
                tx_len = 8u + chunk;
            }
            int retries = 0;
            for (;;) {
                int32_t n = sys_sendto(s_udps[handle].fd, tx_ptr, tx_len,
                                       MSG_NOSIGNAL | MSG_DONTWAIT, &sa, sizeof(sa));
                if (n >= 0) break;
                if ((n == -EAGAIN || n == -EINTR) && retries < 20) {
                    retries++;
                    sys_sleep_ms(1u);
                } else {
                    err = n;
                    break;
                }
            }
            if (err < 0) break;
            off += chunk;
        }
        done.bytes_or_err = (err < 0) ? err : (int32_t)off;
    }

    (void)sys_munmap(v, map_len);
    (void)shm_push_rx(shm, S5_NET_MSG_SEND_PHYS_DONE, handle, &done, (uint16_t)sizeof(done));
}

/* Read RTOS physical DRAM into CPU3 user buffer via /proc/s5_dma (dir=0 WBWA+DCCIMVAC)
 * with safe uncached /dev/mem fallback. */
static int s5_dma_read_phys(int mem_fd, uint32_t pa, uint8_t *dst, uint32_t len) {
    if (len == 0u) return 0;
    if ((pa & 31u) == 0u) {
        if (s_proc_dma_fd < 0) s_proc_dma_fd = sys_open("/proc/s5_dma", O_WRONLY | O_CLOEXEC, 0);
        if (s_proc_dma_fd >= 0) {
            uint32_t req[3] = { pa, len, (uint32_t)(uintptr_t)dst };
            if (sys_write(s_proc_dma_fd, req, 12u) == 12) return 0;
            (void)sys_close(s_proc_dma_fd);
            s_proc_dma_fd = -1;
        }
    }
    if (mem_fd < 0) return -19;
    uint32_t page_phys = pa & ~4095u;
    uint32_t page_off  = pa - page_phys;
    uint32_t map_len   = (page_off + len + 4095u) & ~4095u;
    void *v = sys_mmap_phys(map_len, PROT_READ, MAP_SHARED, mem_fd, page_phys);
    if (v == MAP_FAILED) return -12;
    dmb_sy();
    k_memcpy(dst, (const uint8_t *)v + page_off, len);
    (void)sys_munmap(v, map_len);
    return 0;
}

/* Write CPU3 user buffer into RTOS physical DRAM via bidirectional /proc/s5_dma (dir=1 WBWA+DCCIMVAC)
 * with safe uncached /dev/mem fallback. */
static int s5_dma_write_phys(int mem_fd, uint32_t pa, const uint8_t *src, uint32_t len) {
    if (len == 0u) return 0;
    if ((pa & 63u) == 0u) {
        if (s_proc_dma_fd < 0) s_proc_dma_fd = sys_open("/proc/s5_dma", O_WRONLY | O_CLOEXEC, 0);
        if (s_proc_dma_fd >= 0) {
            uint32_t req[4] = { pa, len, (uint32_t)(uintptr_t)src, 1u };
            if (sys_write(s_proc_dma_fd, req, 16u) == 16) return 0;
            (void)sys_close(s_proc_dma_fd);
            s_proc_dma_fd = -1;
        }
    }
    if (mem_fd < 0) return -19;
    uint32_t page_phys = pa & ~4095u;
    uint32_t page_off  = pa - page_phys;
    uint32_t map_len   = (page_off + len + 4095u) & ~4095u;
    void *v = sys_mmap_phys(map_len, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, page_phys);
    if (v == MAP_FAILED) return -12;
    k_memcpy((uint8_t *)v + page_off, src, len);
    dmb_sy();
    (void)sys_munmap(v, map_len);
    return 0;
}

static int conn_flush_rx_phys_stage(int mem_fd, ConnSlot *c) {
    if (c->rx_phys_stage_len == 0u) return 0;
    int wrc = s5_dma_write_phys(mem_fd, c->rx_phys_pa + c->rx_phys_off,
                                c->rx_phys_stage, (uint32_t)c->rx_phys_stage_len);
    if (wrc < 0) return wrc;
    c->rx_phys_off += (uint32_t)c->rx_phys_stage_len;
    c->rx_phys_stage_len = 0u;
    return 0;
}

static void handle_recv_phys(volatile uint8_t *shm, int32_t cid, const S5NetRecvPhysDesc *d) {
    S5NetRecvPhysDone done;
    done.token        = d->token;
    done.bytes_or_err = -22;
    if (cid < 0 || (uint32_t)cid >= S5_NET_MAX_CONNS) {
        (void)shm_push_rx(shm, S5_NET_MSG_RECV_PHYS_DONE, cid, &done, (uint16_t)sizeof(done));
        return;
    }
    ConnSlot *c = &s_conns[cid];
    if (!c->active || c->fd < 0) {
        conn_queue_rx_phys_done(shm, (uint32_t)cid, d->token, -9); /* -EBADF */
        return;
    }
    if (!phys_range_allowed(d->phys_addr, d->max_len, 1)) {
        conn_queue_rx_phys_done(shm, (uint32_t)cid, d->token, -22);
        return;
    }
    if (c->rx_phys_active || c->rx_phys_done_cnt >= 2u || c->bench_state >= S5_BENCH_MODE_CPU3_RX) {
        conn_queue_rx_phys_done(shm, (uint32_t)cid, d->token, -16); /* -EBUSY */
        return;
    }
    if (c->rx_eof) {
        conn_queue_rx_phys_done(shm, (uint32_t)cid, d->token, 0);
        return;
    }
    c->rx_phys_pa        = d->phys_addr;
    c->rx_phys_len       = d->max_len;
    c->rx_phys_off       = 0u;
    c->rx_phys_stage_len = 0u;
    c->rx_phys_tok       = d->token;
    c->rx_phys_active    = 1u;
}

static void conn_drain_rx_phys(volatile uint8_t *shm, int mem_fd, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    if (!c->active || !c->rx_phys_active) return;
    for (int b = 0; b < 16 && c->active && c->rx_phys_active; ++b) {
        uint32_t stg  = (uint32_t)c->rx_phys_stage_len;
        uint32_t rem  = c->rx_phys_len - (c->rx_phys_off + stg);
        uint32_t max_rd = (uint32_t)sizeof(s_bench_buf) - stg;
        uint32_t want = (rem > max_rd) ? max_rd : rem;
        if (stg > 0u) k_memcpy(s_bench_buf, c->rx_phys_stage, stg);
        int32_t nr = sys_read(c->fd, s_bench_buf + stg, want);
        if (nr > 0) {
            s_last_io_ms = sys_mono_ms();
            uint32_t avail = stg + (uint32_t)nr;
            uint32_t final_done = (c->rx_phys_off + avail >= c->rx_phys_len) ? 1u : 0u;
            uint32_t flush_len  = final_done ? avail : (avail & ~63u);
            if (flush_len > 0u) {
                int wrc = s5_dma_write_phys(mem_fd, c->rx_phys_pa + c->rx_phys_off, s_bench_buf, flush_len);
                if (wrc < 0) {
                    uint32_t tok = c->rx_phys_tok;
                    c->rx_phys_active = 0u;
                    c->rx_phys_stage_len = 0u;
                    conn_queue_rx_phys_done(shm, cid, tok, wrc);
                    return;
                }
                c->rx_phys_off += flush_len;
            }
            uint32_t tail = avail - flush_len;
            if (tail > 0u) k_memcpy(c->rx_phys_stage, s_bench_buf + flush_len, tail);
            c->rx_phys_stage_len = (uint8_t)tail;
            if (final_done) {
                uint32_t tok = c->rx_phys_tok;
                int32_t got  = (int32_t)c->rx_phys_off;
                c->rx_phys_active = 0u;
                c->rx_phys_stage_len = 0u;
                conn_queue_rx_phys_done(shm, cid, tok, got);
                return;
            }
            if ((uint32_t)nr < want) break;
        } else if (nr == 0) {
            int wrc = conn_flush_rx_phys_stage(mem_fd, c);
            uint32_t tok = c->rx_phys_tok;
            int32_t got  = (wrc < 0) ? wrc : (int32_t)c->rx_phys_off;
            c->rx_phys_active = 0u;
            c->rx_phys_stage_len = 0u;
            conn_queue_rx_phys_done(shm, cid, tok, got);
            if (c->tx_len > 0u || c->phys_active) c->rx_eof = 1u;
            else conn_close_slot(shm, cid, 1, 0);
            return;
        } else {
            if (nr != -EAGAIN && nr != -EINTR) {
                (void)conn_flush_rx_phys_stage(mem_fd, c);
                uint32_t tok = c->rx_phys_tok;
                c->rx_phys_active = 0u;
                c->rx_phys_stage_len = 0u;
                conn_queue_rx_phys_done(shm, cid, tok, nr);
                conn_close_slot(shm, cid, 1, nr);
            }
            break;
        }
    }
}

/* ==================== RELIABLE BULK-UDP (BUDP) ENGINE ==================== */

static uint32_t s_budp_sack_rx[S5_UDP_MMSG_BATCH][11];

static void budp_try_flush_done(volatile uint8_t *shm, uint32_t bid) {
    BudpSlot *b = &s_budps[bid];
    if (!b->done_pending || !shm) return;
    uint16_t mtype = b->done_is_rx ? S5_NET_MSG_BUDP_RX_DONE : S5_NET_MSG_BUDP_TX_DONE;
    if (shm_push_rx(shm, mtype, (int32_t)bid, &b->pending_done, (uint16_t)sizeof(b->pending_done)) == 0)
        b->done_pending = 0u;
}

static void budp_emit_done(volatile uint8_t *shm, uint32_t bid, int is_rx,
                           int32_t bytes_or_err, uint32_t elapsed_ms, uint32_t rtx_pkts) {
    BudpSlot *b = &s_budps[bid];
    S5NetBudpDone done;
    k_memset(&done, 0, sizeof(done));
    done.token        = b->token;
    done.bytes_or_err = bytes_or_err;
    done.elapsed_ms   = elapsed_ms;
    done.rtx_pkts     = rtx_pkts;
    done.peer_ipv4_be = b->peer_ipv4_be;
    done.peer_port    = b->peer_port;
    b->mode           = 0u;
    if (!shm) return;
    uint16_t mtype = is_rx ? S5_NET_MSG_BUDP_RX_DONE : S5_NET_MSG_BUDP_TX_DONE;
    if (shm_push_rx(shm, mtype, (int32_t)bid, &done, (uint16_t)sizeof(done)) != 0) {
        b->pending_done = done;
        b->done_is_rx   = is_rx ? 1u : 0u;
        b->done_pending = 1u;
    }
}

static void budp_close_slot(volatile uint8_t *shm, uint32_t bid, int notify, int32_t reason) {
    if (bid >= S5_NET_MAX_BUDP) return;
    BudpSlot *b = &s_budps[bid];
    /* ALWAYS emit aborted BUDP_*_DONE when closing mid-transfer so RTOS can safely drain & free DMA slabs */
    if (b->mode != 0u && shm) {
        int32_t abort_rc = (reason < 0) ? reason : -32;
        budp_emit_done(shm, bid, (b->mode == 2u) ? 1 : 0, abort_rc, 0u, b->rtx_cnt);
    }
    if (b->fd >= 0) (void)sys_close(b->fd);
    if (b->buf) {
        (void)sys_munmap(b->buf, S5_NET_BUDP_MAX_LEN);
        b->buf = 0;
    }
    b->fd           = -1;
    b->local_port   = 0u;
    b->flags        = 0u;
    b->active       = 0u;
    b->mode         = 0u;
    if (!shm)
        b->done_pending = 0u;
    if (notify && shm)
        (void)shm_push_rx(shm, S5_NET_MSG_BUDP_CLOSED, (int32_t)bid, &reason, (uint16_t)sizeof(reason));
}

static void budp_close_all(void) {
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i)
        budp_close_slot(0, i, 0, 0);
}

static void budp_slot_send_sack(BudpSlot *b, int count) {
    if (!b || !b->active || b->fd < 0 || b->peer_ipv4_be == 0u || b->peer_port == 0u) return;
    uint32_t sack[11];
    sack[0] = S5_NET_BUDP_SACK_MAGIC;
    sack[1] = b->token;
    sack[2] = b->base;
    for (uint32_t k = 0u; k < 8u; ++k) sack[3u + k] = b->mask[k];
    struct linux_sockaddr_in dst;
    k_memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = htons16(b->peer_port);
    dst.sin_addr   = b->peer_ipv4_be;
    for (int i = 0; i < count; ++i)
        (void)sys_sendto(b->fd, sack, (uint32_t)sizeof(sack), MSG_NOSIGNAL | MSG_DONTWAIT, &dst, sizeof(dst));
    b->since_sack   = 0u;
    b->last_sack_ms = sys_mono_ms();
}

static void budp_tx_step(volatile uint8_t *shm, uint32_t bid) {
    BudpSlot *b = &s_budps[bid];
    if (!b->active || b->mode != 1u || b->fd < 0 || !b->buf) return;

    /* 1. Drain all queued 44-byte SACKs matching b->token */
    uint32_t now = sys_mono_ms();
    int got_sack = 0;
    for (int sb = 0; sb < 4; ++sb) {
        for (uint32_t k = 0u; k < S5_UDP_MMSG_BATCH; ++k) {
            s_udp_iov[k].iov_base               = s_budp_sack_rx[k];
            s_udp_iov[k].iov_len                = sizeof(s_budp_sack_rx[k]);
            s_udp_mmsg[k].msg_hdr.msg_name      = &s_udp_mpeer[k];
            s_udp_mmsg[k].msg_hdr.msg_namelen   = sizeof(s_udp_mpeer[k]);
            s_udp_mmsg[k].msg_hdr.msg_iov       = &s_udp_iov[k];
            s_udp_mmsg[k].msg_hdr.msg_iovlen    = 1u;
            s_udp_mmsg[k].msg_hdr.msg_control   = 0;
            s_udp_mmsg[k].msg_hdr.msg_controllen = 0u;
            s_udp_mmsg[k].msg_hdr.msg_flags     = 0;
            s_udp_mmsg[k].msg_len               = 0u;
        }
        int32_t nr = sys_recvmmsg(b->fd, s_udp_mmsg, S5_UDP_MMSG_BATCH, MSG_DONTWAIT, 0);
        if (nr <= 0) break;
        for (int32_t i = 0; i < nr; ++i) {
            if (s_udp_mmsg[i].msg_len >= S5_NET_BUDP_SACK_SZ &&
                s_udp_mpeer[i].sin_addr == b->peer_ipv4_be &&
                htons16(s_udp_mpeer[i].sin_port) == b->peer_port &&
                s_budp_sack_rx[i][0] == S5_NET_BUDP_SACK_MAGIC &&
                s_budp_sack_rx[i][1] == b->token) {
                uint32_t nb = s_budp_sack_rx[i][2];
                if (nb > b->total_pkts) nb = b->total_pkts;
                if (nb > b->base) {
                    b->base = nb;
                    for (uint32_t k = 0u; k < 8u; ++k) b->mask[k] = s_budp_sack_rx[i][3u + k];
                    if (b->next < b->base) b->next = b->base;
                    got_sack = 1;
                } else if (nb == b->base) {
                    for (uint32_t k = 0u; k < 8u; ++k) b->mask[k] |= s_budp_sack_rx[i][3u + k];
                    got_sack = 1;
                }
            }
        }
        if (nr < (int32_t)S5_UDP_MMSG_BATCH) break;
    }
    if (got_sack) {
        b->last_io_ms   = now;
        b->last_sack_ms = now;
        s_last_io_ms    = now;
    }

    if (b->base >= b->total_pkts) {
        uint32_t dt = (uint32_t)(now - b->t0_ms);
        budp_emit_done(shm, bid, 0, (int32_t)b->len, dt ? dt : 1u, b->rtx_cnt);
        return;
    }

    struct linux_sockaddr_in dst;
    k_memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = htons16(b->peer_port);
    dst.sin_addr   = b->peer_ipv4_be;

    /* 2. Selective retransmit of missing packets older than 25 ms (40 ms RTO) via 2-iovec zero-copy */
    int rto_due = (b->next > b->base && (uint32_t)(now - b->last_sack_ms) >= 40u) ? 1 : 0;
    if (got_sack || rto_due) {
        uint32_t lim = b->next;
        if (lim > b->base + S5_NET_BUDP_WIN) lim = b->base + S5_NET_BUDP_WIN;
        uint32_t rtx_cnt = 0u;
        uint32_t rtx_seqs[S5_UDP_MMSG_BATCH];
        for (uint32_t seq = b->base; seq < lim && rtx_cnt < S5_UDP_MMSG_BATCH; ++seq) {
            uint32_t d = seq - b->base;
            if ((b->mask[d >> 5] & (1u << (d & 31u))) != 0u) continue;
            uint16_t age = (uint16_t)((uint16_t)now - b->tx_ms[seq & (S5_NET_BUDP_WIN - 1u)]);
            if (!rto_due && age < 25u) continue;
            if (rto_due && age < 40u) continue;
            uint32_t off = seq * S5_NET_BUDP_PAY_SZ;
            uint32_t dlen = b->len - off;
            if (dlen > S5_NET_BUDP_PAY_SZ) dlen = S5_NET_BUDP_PAY_SZ;
            s_budp_tx_hdr[rtx_cnt][0] = b->token;
            s_budp_tx_hdr[rtx_cnt][1] = seq;
            s_budp_tx_hdr[rtx_cnt][2] = dlen;
            s_budp_tx_iov[rtx_cnt][0].iov_base = s_budp_tx_hdr[rtx_cnt];
            s_budp_tx_iov[rtx_cnt][0].iov_len  = S5_NET_BUDP_HDR_SZ;
            s_budp_tx_iov[rtx_cnt][1].iov_base = b->buf + off;
            s_budp_tx_iov[rtx_cnt][1].iov_len  = dlen;
            s_udp_mmsg[rtx_cnt].msg_hdr.msg_name       = &dst;
            s_udp_mmsg[rtx_cnt].msg_hdr.msg_namelen    = sizeof(dst);
            s_udp_mmsg[rtx_cnt].msg_hdr.msg_iov        = s_budp_tx_iov[rtx_cnt];
            s_udp_mmsg[rtx_cnt].msg_hdr.msg_iovlen     = 2u;
            s_udp_mmsg[rtx_cnt].msg_hdr.msg_control    = 0;
            s_udp_mmsg[rtx_cnt].msg_hdr.msg_controllen = 0u;
            s_udp_mmsg[rtx_cnt].msg_hdr.msg_flags      = 0;
            s_udp_mmsg[rtx_cnt].msg_len                = 0u;
            rtx_seqs[rtx_cnt] = seq;
            rtx_cnt++;
        }
        if (rtx_cnt > 0u) {
            int32_t ns = sys_sendmmsg(b->fd, s_udp_mmsg, rtx_cnt, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (ns > 0) {
                for (int32_t k = 0; k < ns; ++k)
                    b->tx_ms[rtx_seqs[k] & (S5_NET_BUDP_WIN - 1u)] = (uint16_t)now;
                b->rtx_cnt += (uint32_t)ns;
                s_last_io_ms = now;
            }
            if (rto_due) b->last_sack_ms = now;
        }
    }

    /* 3. Transmit fresh window packets via 32-pkt 2-iovec scatter-gather sendmmsg (zero payload memcpy) */
    for (int round = 0; round < 4; ++round) {
        uint32_t wend = b->base + S5_NET_BUDP_WIN;
        if (wend > b->total_pkts) wend = b->total_pkts;
        if (b->next >= wend) break;
        uint32_t batch = wend - b->next;
        if (batch > S5_UDP_MMSG_BATCH) batch = S5_UDP_MMSG_BATCH;
        for (uint32_t k = 0u; k < batch; ++k) {
            uint32_t seq  = b->next + k;
            uint32_t off  = seq * S5_NET_BUDP_PAY_SZ;
            uint32_t dlen = b->len - off;
            if (dlen > S5_NET_BUDP_PAY_SZ) dlen = S5_NET_BUDP_PAY_SZ;
            s_budp_tx_hdr[k][0] = b->token;
            s_budp_tx_hdr[k][1] = seq;
            s_budp_tx_hdr[k][2] = dlen;
            s_budp_tx_iov[k][0].iov_base = s_budp_tx_hdr[k];
            s_budp_tx_iov[k][0].iov_len  = S5_NET_BUDP_HDR_SZ;
            s_budp_tx_iov[k][1].iov_base = b->buf + off;
            s_budp_tx_iov[k][1].iov_len  = dlen;
            s_udp_mmsg[k].msg_hdr.msg_name       = &dst;
            s_udp_mmsg[k].msg_hdr.msg_namelen    = sizeof(dst);
            s_udp_mmsg[k].msg_hdr.msg_iov        = s_budp_tx_iov[k];
            s_udp_mmsg[k].msg_hdr.msg_iovlen     = 2u;
            s_udp_mmsg[k].msg_hdr.msg_control    = 0;
            s_udp_mmsg[k].msg_hdr.msg_controllen = 0u;
            s_udp_mmsg[k].msg_hdr.msg_flags      = 0;
            s_udp_mmsg[k].msg_len                = 0u;
        }
        int32_t ns = sys_sendmmsg(b->fd, s_udp_mmsg, batch, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (ns > 0) {
            uint32_t tnow = sys_mono_ms();
            for (int32_t k = 0; k < ns; ++k) {
                uint32_t seq = b->next++;
                b->tx_ms[seq & (S5_NET_BUDP_WIN - 1u)] = (uint16_t)tnow;
            }
            s_last_io_ms = tnow;
            if ((uint32_t)ns < batch) break;
        } else {
            break;
        }
    }
}

static void budp_rx_drain(volatile uint8_t *shm, int mem_fd, uint32_t bid) {
    BudpSlot *b = &s_budps[bid];
    if (!b->active || b->mode != 2u || b->fd < 0 || !b->buf) return;

    int rx_any = 0;
    for (int round = 0; round < 4 && b->mode == 2u; ++round) {
        for (uint32_t k = 0u; k < S5_UDP_MMSG_BATCH; ++k) {
            s_udp_iov[k].iov_base                = s_bench_buf + k * S5_BENCH_UDP_PKT_SZ;
            s_udp_iov[k].iov_len                 = S5_BENCH_UDP_PKT_SZ;
            s_udp_mmsg[k].msg_hdr.msg_name       = &s_udp_mpeer[k];
            s_udp_mmsg[k].msg_hdr.msg_namelen    = sizeof(s_udp_mpeer[k]);
            s_udp_mmsg[k].msg_hdr.msg_iov        = &s_udp_iov[k];
            s_udp_mmsg[k].msg_hdr.msg_iovlen     = 1u;
            s_udp_mmsg[k].msg_hdr.msg_control    = 0;
            s_udp_mmsg[k].msg_hdr.msg_controllen = 0u;
            s_udp_mmsg[k].msg_hdr.msg_flags      = 0;
            s_udp_mmsg[k].msg_len                = 0u;
        }
        int32_t nr = sys_recvmmsg(b->fd, s_udp_mmsg, S5_UDP_MMSG_BATCH, MSG_DONTWAIT, 0);
        if (nr <= 0) break;
        for (int32_t i = 0; i < nr; ++i) {
            uint32_t mlen = s_udp_mmsg[i].msg_len;
            if (mlen < S5_NET_BUDP_HDR_SZ) continue;
            if (b->peer_ipv4_be != 0u && s_udp_mpeer[i].sin_addr != b->peer_ipv4_be) continue;
            const uint8_t *pkt = s_bench_buf + (uint32_t)i * S5_BENCH_UDP_PKT_SZ;
            uint32_t xid, seq, dlen;
            k_memcpy(&xid,  pkt + 0u, 4u);
            k_memcpy(&seq,  pkt + 4u, 4u);
            k_memcpy(&dlen, pkt + 8u, 4u);
            if (xid != b->token) continue;
            if (dlen > S5_NET_BUDP_PAY_SZ || dlen > mlen - S5_NET_BUDP_HDR_SZ) continue;
            rx_any = 1;
            if (b->peer_ipv4_be == 0u) b->peer_ipv4_be = s_udp_mpeer[i].sin_addr;
            if (b->peer_port == 0u)    b->peer_port    = htons16(s_udp_mpeer[i].sin_port);
            if (seq >= b->base && seq < b->base + S5_NET_BUDP_WIN && seq < b->total_pkts) {
                uint32_t off = seq * S5_NET_BUDP_PAY_SZ;
                uint32_t expect = b->len - off;
                if (expect > S5_NET_BUDP_PAY_SZ) expect = S5_NET_BUDP_PAY_SZ;
                if (dlen != expect) continue;
                uint32_t d = seq - b->base;
                uint32_t w = d >> 5;
                uint32_t bit = 1u << (d & 31u);
                if ((b->mask[w] & bit) == 0u) {
                    b->mask[w] |= bit;
                    k_memcpy(b->buf + off, pkt + S5_NET_BUDP_HDR_SZ, dlen);
                    while (b->base < b->total_pkts && (b->mask[0] & 1u) != 0u) {
                        for (uint32_t k = 0u; k < 7u; ++k)
                            b->mask[k] = (b->mask[k] >> 1) | ((b->mask[k + 1u] & 1u) << 31);
                        b->mask[7] >>= 1;
                        b->base++;
                    }
                } else {
                    b->rtx_cnt++;
                }
            } else {
                b->rtx_cnt++;
            }
            b->since_sack++;
            if (b->base >= b->total_pkts) break;
        }
        if (b->base >= b->total_pkts) {
            uint32_t now = sys_mono_ms();
            b->last_io_ms = now;
            s_last_io_ms  = now;
            int wrc = s5_dma_write_phys(mem_fd, b->phys_addr, b->buf, b->len);
            if (wrc == 0)
                budp_slot_send_sack(b, 3);
            uint32_t dt = (uint32_t)(now - b->t0_ms);
            budp_emit_done(shm, bid, 1, (wrc < 0) ? wrc : (int32_t)b->len, dt ? dt : 1u, b->rtx_cnt);
            return;
        }
        if (b->since_sack >= 64u) budp_slot_send_sack(b, 1);
        if (nr < (int32_t)S5_UDP_MMSG_BATCH) break;
    }
    if (rx_any) {
        uint32_t now = sys_mono_ms();
        b->last_io_ms = now;
        s_last_io_ms  = now;
        if (b->since_sack > 0u && (uint32_t)(now - b->last_sack_ms) >= 6u)
            budp_slot_send_sack(b, 1);
    }
}

static void budp_tick(volatile uint8_t *shm, uint32_t now_ms) {
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
        BudpSlot *b = &s_budps[i];
        if (!b->active || b->mode == 0u) continue;
        if ((uint32_t)(now_ms - b->last_io_ms) >= b->timeout_ms) {
            uint32_t dt = (uint32_t)(now_ms - b->t0_ms);
            budp_emit_done(shm, i, (b->mode == 2u) ? 1 : 0, -110, dt ? dt : 1u, b->rtx_cnt);
            continue;
        }
        if (b->mode == 1u && (uint32_t)(now_ms - b->last_sack_ms) >= 40u) {
            budp_tx_step(shm, i);
        } else if (b->mode == 2u && b->peer_port != 0u &&
                   (uint32_t)(now_ms - b->last_sack_ms) >= 10u) {
            budp_slot_send_sack(b, 1);
        }
    }
}

static void handle_budp_open(volatile uint8_t *shm, int32_t bid, const S5NetBudpOpenReq *req) {
    S5NetUdpAck ack;
    k_memset(&ack, 0, sizeof(ack));
    ack.rc = -22;
    if (bid < 0 || (uint32_t)bid >= S5_NET_MAX_BUDP) {
        (void)shm_push_rx(shm, S5_NET_MSG_BUDP_OPEN_ACK, bid, &ack, (uint16_t)sizeof(ack));
        return;
    }
    budp_close_slot(0, (uint32_t)bid, 0, 0);
    int fd = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        int one = 1, buf_sz = 2097152;
        if (req->flags & S5_NET_BUDP_F_REUSEADDR)
            (void)sys_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        (void)sys_setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        (void)sys_setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
        if ((req->flags & S5_NET_BUDP_F_AC_VI) || s_wifi_high_speed)
            apply_wmm_ac_vi(fd);
        set_nonblock(fd);
        struct linux_sockaddr_in sa;
        k_memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port   = htons16(req->local_port);
        sa.sin_addr   = 0u;
        if (sys_bind(fd, &sa, sizeof(sa)) == 0) {
            uint16_t bport = req->local_port;
            struct linux_sockaddr_in bsa;
            uint32_t blen = sizeof(bsa);
            k_memset(&bsa, 0, sizeof(bsa));
            if (sys_getsockname(fd, &bsa, &blen) == 0)
                bport = htons16(bsa.sin_port);
            s_budps[bid].fd         = fd;
            s_budps[bid].local_port = bport;
            s_budps[bid].flags      = req->flags;
            s_budps[bid].active     = 1u;
            ack.rc                  = 0;
            ack.bound_port          = bport;
        } else {
            (void)sys_close(fd);
            ack.rc = -98; /* -EADDRINUSE */
        }
    } else {
        ack.rc = fd;
    }
    (void)shm_push_rx(shm, S5_NET_MSG_BUDP_OPEN_ACK, bid, &ack, (uint16_t)sizeof(ack));
}

static void handle_budp_xfer(volatile uint8_t *shm, int mem_fd, int32_t bid,
                             const S5NetBudpXfer *x, int is_rx) {
    if (bid < 0 || (uint32_t)bid >= S5_NET_MAX_BUDP || !s_budps[bid].active || s_budps[bid].fd < 0) {
        S5NetBudpDone done;
        k_memset(&done, 0, sizeof(done));
        done.token        = x->token;
        done.bytes_or_err = -9; /* -EBADF */
        (void)shm_push_rx(shm, is_rx ? S5_NET_MSG_BUDP_RX_DONE : S5_NET_MSG_BUDP_TX_DONE,
                          bid, &done, (uint16_t)sizeof(done));
        return;
    }
    BudpSlot *b = &s_budps[bid];
    if (b->mode != 0u || b->done_pending) {
        S5NetBudpDone done;
        k_memset(&done, 0, sizeof(done));
        done.token        = x->token;
        done.bytes_or_err = -16; /* -EBUSY */
        (void)shm_push_rx(shm, is_rx ? S5_NET_MSG_BUDP_RX_DONE : S5_NET_MSG_BUDP_TX_DONE,
                          bid, &done, (uint16_t)sizeof(done));
        return;
    }
    if (x->len == 0u || x->len > S5_NET_BUDP_MAX_LEN ||
        !phys_range_allowed(x->phys_addr, x->len, is_rx) ||
        (!is_rx && (x->peer_ipv4_be == 0u || x->peer_port == 0u))) {
        b->token = x->token;
        budp_emit_done(shm, (uint32_t)bid, is_rx, -22, 0u, 0u);
        return;
    }
    if (!b->buf) {
        void *ab = sys_mmap_anon(S5_NET_BUDP_MAX_LEN);
        if (ab == MAP_FAILED) {
            b->token = x->token;
            budp_emit_done(shm, (uint32_t)bid, is_rx, -12, 0u, 0u);
            return;
        }
        b->buf = (uint8_t *)ab;
    }
    if ((b->flags & S5_NET_BUDP_F_AC_VI) || s_wifi_high_speed)
        apply_wmm_ac_vi(b->fd);

    if (!is_rx) {
        int rrc = s5_dma_read_phys(mem_fd, x->phys_addr, b->buf, x->len);
        if (rrc < 0) {
            b->token = x->token;
            budp_emit_done(shm, (uint32_t)bid, 0, rrc, 0u, 0u);
            return;
        }
    }
    /* Do NOT blindly discard queued UDP packets here: back-to-back pipelined chunks
     * may already have packets for x->token in the socket buffer, while stale packets
     * from earlier tokens are already filtered strictly by xid == b->token. */
    uint32_t now = sys_mono_ms();
    uint32_t tmo = x->timeout_ms ? x->timeout_ms : 10000u;
    if (tmo < 500u) tmo = 500u;
    if (tmo > 60000u) tmo = 60000u;
    b->phys_addr    = x->phys_addr;
    b->len          = x->len;
    b->token        = x->token;
    b->peer_ipv4_be = x->peer_ipv4_be;
    b->peer_port    = x->peer_port;
    b->timeout_ms   = tmo;
    b->t0_ms        = now;
    b->last_io_ms   = now;
    b->last_sack_ms = now;
    b->total_pkts   = (x->len + S5_NET_BUDP_PAY_SZ - 1u) / S5_NET_BUDP_PAY_SZ;
    b->base         = 0u;
    b->next         = 0u;
    b->since_sack   = 0u;
    b->rtx_cnt      = 0u;
    for (uint32_t k = 0u; k < 8u; ++k) b->mask[k] = 0u;
    b->mode         = is_rx ? 2u : 1u;
    s_last_io_ms    = now;
    if (!is_rx) budp_tx_step(shm, (uint32_t)bid);
}

static void c3sh_emit_done(volatile uint8_t *shm, int32_t seq, int32_t exit_code) {
    if (!shm) {
        s_c3sh.done_pending = 0u;
        return;
    }
    if (shm_push_rx(shm, S5_NET_MSG_C3_EXEC_DONE, seq, &exit_code, 4u) != 0) {
        s_c3sh.req_seq      = seq;
        s_c3sh.done_rc      = exit_code;
        s_c3sh.done_pending = 1u;
    } else {
        s_c3sh.done_pending = 0u;
    }
}

static void c3sh_kill_and_reset(volatile uint8_t *shm, int notify, int32_t exit_code) {
    if (s_c3sh.pipe_fd >= 0) {
        (void)sys_close(s_c3sh.pipe_fd);
        s_c3sh.pipe_fd = -1;
    }
    if (s_c3sh.pid > 0) {
        int32_t wst = 0;
        int32_t r = sys_wait4(s_c3sh.pid, &wst, WNOHANG, 0);
        if (r == 0) {
            /* Kill entire session/process group so grandchild processes never leak */
            (void)sys_kill(-s_c3sh.pid, SIGKILL);
            (void)sys_kill(s_c3sh.pid, SIGKILL);
            for (int w = 0; w < 20; ++w) {
                r = sys_wait4(s_c3sh.pid, &wst, WNOHANG, 0);
                if (r != 0) break;
                sys_sleep_ms(5u);
            }
        }
        if (r > 0 && exit_code == -9999) {
            if ((wst & 0x7F) == 0) exit_code = (wst >> 8) & 0xFF;
            else exit_code = 128 + (wst & 0x7F);
        }
        s_c3sh.pid = -1;
    }
    if (exit_code == -9999) exit_code = 0;
    int32_t seq = s_c3sh.req_seq;
    s_c3sh.active = 0u;
    if (notify && shm) {
        c3sh_emit_done(shm, seq, exit_code);
    } else {
        s_c3sh.done_pending = 0u;
    }
}

static void c3sh_try_flush_done(volatile uint8_t *shm) {
    if (!s_c3sh.done_pending || !shm) return;
    int32_t rc = s_c3sh.done_rc;
    if (shm_push_rx(shm, S5_NET_MSG_C3_EXEC_DONE, s_c3sh.req_seq, &rc, 4u) == 0)
        s_c3sh.done_pending = 0u;
}

static void c3sh_start(volatile uint8_t *shm, int32_t seq, const uint8_t *cmd_bytes, uint16_t cmd_len) {
    c3sh_kill_and_reset(0, 0, 0);
    if (!cmd_bytes || cmd_len == 0u || cmd_len >= 1024u) {
        c3sh_emit_done(shm, seq, 22);
        return;
    }
    char cmd[1024];
    k_memcpy(cmd, cmd_bytes, cmd_len);
    cmd[cmd_len] = '\0';

    /* Keep write end BLOCKING so child stdout/stderr never hits EAGAIN on large output;
     * mark ONLY parent read end pfd[0] O_NONBLOCK after pipe2(). */
    int pfd[2] = { -1, -1 };
    if (sys_pipe2(pfd, O_CLOEXEC) < 0) {
        c3sh_emit_done(shm, seq, 126);
        return;
    }
    (void)sys_fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    int32_t pid = sys_fork();
    if (pid < 0) {
        (void)sys_close(pfd[0]);
        (void)sys_close(pfd[1]);
        c3sh_emit_done(shm, seq, 126);
        return;
    }
    if (pid == 0) {
        (void)sys_setsid();
        int devnull = sys_open("/dev/null", O_RDONLY, 0);
        if (devnull >= 0) {
            if (devnull != 0) { (void)sys_dup2(devnull, 0); (void)sys_close(devnull); }
        }
        (void)sys_dup2(pfd[1], 1);
        (void)sys_dup2(pfd[1], 2);
        for (int fd = 3; fd < 64; ++fd) (void)sys_close(fd);
        char *argv[4] = { "/bin/bash", "-c", cmd, 0 };
        char *envp[3] = { "PATH=/usr/pvc/bin:/sbin:/usr/sbin:/bin:/usr/bin", "HOME=/tmp", 0 };
        (void)sys_execve("/bin/bash", argv, envp);
        argv[0] = "/bin/sh";
        (void)sys_execve("/bin/sh", argv, envp);
        sys_exit(127);
    }
    (void)sys_close(pfd[1]);
    s_c3sh.pid          = pid;
    s_c3sh.pipe_fd      = pfd[0];
    s_c3sh.req_seq      = seq;
    s_c3sh.t0_ms        = sys_mono_ms();
    s_c3sh.active       = 1u;
    s_c3sh.done_pending = 0u;
    s_last_io_ms        = s_c3sh.t0_ms;
}

static uint32_t c3sh_rx_ring_free(volatile uint8_t *shm) {
    volatile S5NetShmHdr *hdr = (volatile S5NetShmHdr *)shm;
    uint32_t rx_cap = hdr->rx_cap;
    if (rx_cap == 0u || rx_cap > S5_NET_RX_RING_CAP) return 0u;
    return ring_free(hdr->rx_head, hdr->rx_tail, rx_cap);
}

static void c3sh_drain_pipe(volatile uint8_t *shm) {
    if (!s_c3sh.active || s_c3sh.pipe_fd < 0) return;
    uint8_t tmp[2048];
    for (int burst = 0; burst < 4 && s_c3sh.active; ++burst) {
        /* Preserve 4 KiB control headroom before reading from pipe so chunks are NEVER dropped */
        if (c3sh_rx_ring_free(shm) < 4096u + (uint32_t)sizeof(S5NetFrameHdr) + (uint32_t)sizeof(tmp))
            break;
        int32_t n = sys_read(s_c3sh.pipe_fd, tmp, (uint32_t)sizeof(tmp));
        if (n > 0) {
            s_last_io_ms = sys_mono_ms();
            (void)shm_push_rx(shm, S5_NET_MSG_C3_EXEC_OUT, s_c3sh.req_seq, tmp, (uint16_t)n);
            if ((uint32_t)n < (uint32_t)sizeof(tmp)) break;
        } else if (n == 0) {
            c3sh_kill_and_reset(shm, 1, -9999);
            break;
        } else {
            if (n != -EAGAIN && n != -EINTR)
                c3sh_kill_and_reset(shm, 1, -9999);
            break;
        }
    }
}

static void c3sh_tick_timeout(volatile uint8_t *shm) {
    if (!s_c3sh.active) return;
    uint32_t now = sys_mono_ms();
    if ((uint32_t)(now - s_c3sh.t0_ms) >= 15000u) {
        static const char k_to[] = "\n[c3_sh timeout 15s]\n";
        (void)shm_push_rx(shm, S5_NET_MSG_C3_EXEC_OUT, s_c3sh.req_seq, k_to, (uint16_t)(sizeof(k_to) - 1u));
        c3sh_kill_and_reset(shm, 1, 124);
    }
}

static void handle_rtos_frame(volatile uint8_t *shm, int mem_fd,
                              const S5NetFrameHdr *fh, const uint8_t *payload) {
    if (fh->type == S5_NET_MSG_LISTEN_REQ && fh->len >= sizeof(S5NetListenReq)) {
        int32_t lid = fh->handle;
        int32_t rc = -1;
        S5NetListenReq req;
        k_memcpy(&req, payload, sizeof(req));
        if (lid >= 0 && (uint32_t)lid < S5_NET_MAX_LISTENERS) {
            if (s_listeners[lid].active && s_listeners[lid].fd >= 0) {
                (void)sys_close(s_listeners[lid].fd);
                s_listeners[lid].active = 0u;
            }
            int fd = sys_socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                int one = 1;
                (void)sys_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                set_nonblock(fd);
                struct linux_sockaddr_in sa;
                k_memset(&sa, 0, sizeof(sa));
                sa.sin_family = AF_INET;
                sa.sin_port = htons16(req.port);
                uint32_t bind_ip = 0u; /* INADDR_ANY unless optional trailing bind_ipv4_be provided */
                if (fh->len >= sizeof(S5NetListenReq) + 4u)
                    k_memcpy(&bind_ip, payload + sizeof(S5NetListenReq), 4u);
                sa.sin_addr = bind_ip;
                if (sys_bind(fd, &sa, sizeof(sa)) == 0 &&
                    sys_listen(fd, req.backlog ? req.backlog : 4) == 0) {
                    s_listeners[lid].fd = fd;
                    s_listeners[lid].port = req.port;
                    s_listeners[lid].active = 1u;
                    rc = 0;
                } else {
                    (void)sys_close(fd);
                }
            }
        }
        (void)shm_push_rx(shm, S5_NET_MSG_LISTEN_ACK, lid, &rc, (uint16_t)sizeof(rc));
    } else if (fh->type == S5_NET_MSG_LISTEN_CLOSE) {
        int32_t lid = fh->handle;
        if (lid >= 0 && (uint32_t)lid < S5_NET_MAX_LISTENERS && s_listeners[lid].active) {
            if (s_listeners[lid].fd >= 0) (void)sys_close(s_listeners[lid].fd);
            s_listeners[lid].fd = LISTEN_INVALID_FD;
            s_listeners[lid].active = 0u;
        }
    } else if (fh->type == S5_NET_MSG_CONNECT_REQ && fh->len >= sizeof(S5NetConnectReq)) {
        int32_t cid = fh->handle;
        int32_t rc = -1;
        S5NetConnectReq req;
        k_memcpy(&req, payload, sizeof(req));
        if (cid >= (int32_t)S5_NET_OUTBOUND_BASE && (uint32_t)cid < S5_NET_MAX_CONNS) {
            conn_close_slot(shm, (uint32_t)cid, 0, 0);
            s_conns[cid].close_pending     = 0u;
            s_conns[cid].rx_eof            = 0u;
            s_conns[cid].tx_len            = 0u;
            s_conns[cid].tx_off            = 0u;
            s_conns[cid].tx_stall_ms       = 0u;
            s_conns[cid].bench_state       = 0u;
            s_conns[cid].rx_phys_active    = 0u;
            s_conns[cid].rx_phys_stage_len = 0u;
            s_conns[cid].peer_ipv4_be      = req.ipv4_be;
            int fd = sys_socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                set_tcp_keepalive(fd);
                int rcvbuf = 262144;
                int sndbuf = 262144;
                (void)sys_setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
                (void)sys_setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
                set_nonblock(fd);
                struct linux_sockaddr_in sa;
                k_memset(&sa, 0, sizeof(sa));
                sa.sin_family = AF_INET;
                sa.sin_port = htons16(req.port);
                sa.sin_addr = req.ipv4_be;
                int32_t cr = sys_connect(fd, &sa, sizeof(sa));
                if (cr == 0 || cr == -EINPROGRESS) {
                    s_conns[cid].fd = fd;
                    s_conns[cid].active = 1u;
                    s_conns[cid].connecting = (cr == -EINPROGRESS) ? 1u : 0u;
                    if (cr == 0) {
                        rc = 0;
                        (void)shm_push_rx(shm, S5_NET_MSG_CONNECT_ACK, cid, &rc, (uint16_t)sizeof(rc));
                    }
                    return;
                }
                (void)sys_close(fd);
            }
        }
        (void)shm_push_rx(shm, S5_NET_MSG_CONNECT_ACK, cid, &rc, (uint16_t)sizeof(rc));
    } else if (fh->type == S5_NET_MSG_SEND_DATA) {
        int32_t cid = fh->handle;
        if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS && s_conns[cid].active) {
            ConnSlot *c = &s_conns[cid];
            uint32_t off = 0u;
            if (c->tx_len == 0u && !c->connecting && !c->phys_active) {
                while (off < fh->len) {
                    int32_t n = sys_send(c->fd, payload + off, fh->len - off, MSG_NOSIGNAL);
                    if (n > 0) off += (uint32_t)n;
                    else if (n == -EAGAIN || n == -EINTR) break;
                    else { conn_close_slot(shm, (uint32_t)cid, 1, n); return; }
                }
            }
            if (off < fh->len) {
                uint32_t rem = fh->len - off;
                if (c->tx_len + rem <= CONN_TX_BUF_CAP) {
                    k_memcpy(c->tx_buf + c->tx_len, payload + off, rem);
                    c->tx_len += rem;
                } else {
                    conn_close_slot(shm, (uint32_t)cid, 1, -12);
                }
            }
        }
    } else if (fh->type == S5_NET_MSG_CLOSE_CONN) {
        int32_t cid = fh->handle;
        if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS) {
            conn_close_slot(shm, (uint32_t)cid, 0, 0);
            s_conns[cid].close_pending = 0u;
        }
    } else if (fh->type == S5_NET_MSG_QUERY_WIFI) {
        probe_wifi_status(shm, 1);
    } else if (fh->type == S5_NET_MSG_WIFI_CTRL && fh->len >= sizeof(S5NetWifiCtrlReq)) {
        /* Coalesce consecutive full mode transitions (STOP/AP/STA) so rapid UI toggles don't
         * run obsolete starts, but NEVER drop a preceding STOP/AP/STA before SCAN/STA_PS/SDIO_HS! */
        S5NetWifiCtrlReq req;
        k_memcpy(&req, payload, sizeof(req));
        req.ssid[sizeof(req.ssid) - 1u] = '\0';
        req.psk[sizeof(req.psk) - 1u]   = '\0';
        if (req.mode == S5_NET_WIFI_MODE_STOP || req.mode == S5_NET_WIFI_MODE_AP ||
            req.mode == S5_NET_WIFI_MODE_STA) {
            S5NetFrameHdr next_fh;
            uint8_t next_mode = 0xFFu;
            if (shm_peek_tx_hdr(shm, &next_fh, &next_mode, 1u) &&
                next_fh.type == S5_NET_MSG_WIFI_CTRL &&
                (next_mode == S5_NET_WIFI_MODE_STOP || next_mode == S5_NET_WIFI_MODE_AP ||
                 next_mode == S5_NET_WIFI_MODE_STA)) {
                return;
            }
        }
        wifi_ctrl_handle(shm, &req);
    } else if (fh->type == S5_NET_MSG_UDP_OPEN && fh->len >= sizeof(S5NetUdpOpenReq)) {
        int32_t uid = fh->handle;
        S5NetUdpAck ack;
        k_memset(&ack, 0, sizeof(ack));
        ack.rc = -1;
        S5NetUdpOpenReq req;
        k_memcpy(&req, payload, sizeof(req));
        if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP) {
            if (s_udps[uid].active && s_udps[uid].fd >= 0) {
                (void)sys_close(s_udps[uid].fd);
                s_udps[uid].active = 0u;
                s_udps[uid].fd = -1;
            }
            int fd = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                int one = 1;
                if (req.flags & S5_NET_UDP_FLAG_REUSEADDR)
                    (void)sys_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                if (req.flags & S5_NET_UDP_FLAG_BROADCAST)
                    (void)sys_setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
                set_nonblock(fd);
                struct linux_sockaddr_in sa;
                k_memset(&sa, 0, sizeof(sa));
                sa.sin_family = AF_INET;
                sa.sin_port = htons16(req.local_port); /* 0 = ephemeral OS port */
                sa.sin_addr = 0u;                      /* INADDR_ANY */
                if (sys_bind(fd, &sa, sizeof(sa)) == 0) {
                    uint16_t bound_port = req.local_port;
                    struct linux_sockaddr_in bound_sa;
                    uint32_t blen = sizeof(bound_sa);
                    k_memset(&bound_sa, 0, sizeof(bound_sa));
                    if (sys_getsockname(fd, &bound_sa, &blen) == 0)
                        bound_port = htons16(bound_sa.sin_port);
                    s_udps[uid].fd = fd;
                    s_udps[uid].local_port = bound_port;
                    s_udps[uid].active = 1u;
                    ack.rc = 0;
                    ack.bound_port = bound_port;
                } else {
                    (void)sys_close(fd);
                }
            }
        }
        (void)shm_push_rx(shm, S5_NET_MSG_UDP_ACK, uid, &ack, (uint16_t)sizeof(ack));
    } else if (fh->type == S5_NET_MSG_UDP_SEND && fh->len >= sizeof(S5NetUdpDgramHdr)) {
        int32_t uid = fh->handle;
        if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP && s_udps[uid].active && s_udps[uid].fd >= 0) {
            S5NetUdpDgramHdr dh;
            k_memcpy(&dh, payload, sizeof(dh));
            uint32_t dlen = fh->len - (uint32_t)sizeof(dh);
            struct linux_sockaddr_in sa;
            k_memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port = htons16(dh.peer_port);
            sa.sin_addr = dh.peer_ipv4_be;
            (void)sys_sendto(s_udps[uid].fd, payload + sizeof(dh), dlen,
                             MSG_NOSIGNAL | MSG_DONTWAIT, &sa, sizeof(sa));
        }
    } else if (fh->type == S5_NET_MSG_ZC_TX && fh->len >= sizeof(S5NetZcDesc)) {
        S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
        S5NetZcDesc d;
        k_memcpy(&d, payload, sizeof(d));
        if (d.slot_id < S5_NET_ZC_TX_SLOTS && d.len <= S5_NET_ZC_SLOT_SIZE) {
            const uint8_t *slot_ptr = (const uint8_t *)(void *)(shm + S5_NET_ZC_TX_POOL_OFF +
                                                                (uint32_t)d.slot_id * S5_NET_ZC_SLOT_SIZE);
            dmb_sy();
            if (d.proto == S5_NET_ZC_PROTO_UDP) {
                int32_t uid = fh->handle;
                if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP && s_udps[uid].active && s_udps[uid].fd >= 0) {
                    struct linux_sockaddr_in sa;
                    k_memset(&sa, 0, sizeof(sa));
                    sa.sin_family = AF_INET;
                    sa.sin_port   = htons16(d.peer_port);
                    sa.sin_addr   = d.peer_ipv4_be;
                    (void)sys_sendto(s_udps[uid].fd, slot_ptr, d.len,
                                     MSG_NOSIGNAL | MSG_DONTWAIT, &sa, sizeof(sa));
                }
            } else if (d.proto == S5_NET_ZC_PROTO_TCP) {
                int32_t cid = fh->handle;
                if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS && s_conns[cid].active) {
                    ConnSlot *c = &s_conns[cid];
                    uint32_t off = 0u;
                    int send_flags = MSG_NOSIGNAL;
                    S5NetFrameHdr nxt;
                    if (shm_peek_tx_hdr(shm, &nxt, 0, 0u) && nxt.handle == cid &&
                        (nxt.type == S5_NET_MSG_ZC_TX || nxt.type == S5_NET_MSG_SEND_DATA)) {
                        send_flags |= MSG_MORE;
                    }
                    if (c->tx_len == 0u && !c->connecting && !c->phys_active) {
                        while (off < d.len) {
                            int32_t n = sys_send(c->fd, slot_ptr + off, d.len - off, send_flags);
                            if (n > 0) off += (uint32_t)n;
                            else if (n == -EAGAIN || n == -EINTR) break;
                            else { conn_close_slot(shm, (uint32_t)cid, 1, n); off = d.len; break; }
                        }
                    }
                    if (off < d.len && c->active) {
                        uint32_t rem = d.len - off;
                        if (c->tx_len + rem <= CONN_TX_BUF_CAP) {
                            k_memcpy(c->tx_buf + c->tx_len, slot_ptr + off, rem);
                            c->tx_len += rem;
                        } else {
                            conn_close_slot(shm, (uint32_t)cid, 1, -12);
                        }
                    }
                    s_last_io_ms = sys_mono_ms();
                }
            }
            dmb_sy();
            hdr->zc_tx_owner[d.slot_id] = S5_NET_ZC_FREE;
            dmb_sy();
        }
    } else if (fh->type == S5_NET_MSG_SEND_PHYS && fh->len >= sizeof(S5NetSendPhysDesc)) {
        S5NetSendPhysDesc d;
        k_memcpy(&d, payload, sizeof(d));
        s_last_io_ms = sys_mono_ms();
        handle_send_phys(shm, mem_fd, fh->handle, &d);
    } else if (fh->type == S5_NET_MSG_RECV_PHYS && fh->len >= sizeof(S5NetRecvPhysDesc)) {
        S5NetRecvPhysDesc d;
        k_memcpy(&d, payload, sizeof(d));
        s_last_io_ms = sys_mono_ms();
        handle_recv_phys(shm, fh->handle, &d);
    } else if (fh->type == S5_NET_MSG_BUDP_OPEN && fh->len >= sizeof(S5NetBudpOpenReq)) {
        S5NetBudpOpenReq req;
        k_memcpy(&req, payload, sizeof(req));
        handle_budp_open(shm, fh->handle, &req);
    } else if (fh->type == S5_NET_MSG_BUDP_TX && fh->len >= sizeof(S5NetBudpXfer)) {
        S5NetBudpXfer x;
        k_memcpy(&x, payload, sizeof(x));
        handle_budp_xfer(shm, mem_fd, fh->handle, &x, 0);
    } else if (fh->type == S5_NET_MSG_BUDP_RX && fh->len >= sizeof(S5NetBudpXfer)) {
        S5NetBudpXfer x;
        k_memcpy(&x, payload, sizeof(x));
        handle_budp_xfer(shm, mem_fd, fh->handle, &x, 1);
    } else if (fh->type == S5_NET_MSG_BUDP_CLOSE) {
        if (fh->handle >= 0 && (uint32_t)fh->handle < S5_NET_MAX_BUDP)
            budp_close_slot(shm, (uint32_t)fh->handle, 0, -32);
    } else if (fh->type == S5_NET_MSG_C3_EXEC_REQ) {
        c3sh_start(shm, fh->handle, payload, fh->len);
    } else if (fh->type == S5_NET_MSG_C3_EXEC_ABORT) {
        if (s_c3sh.active && (fh->handle == 0 || fh->handle == s_c3sh.req_seq))
            c3sh_kill_and_reset(0, 0, 0);
    } else if (fh->type == S5_NET_MSG_UDP_CLOSE) {
        int32_t uid = fh->handle;
        if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP && s_udps[uid].active) {
            if (s_udps[uid].fd >= 0) (void)sys_close(s_udps[uid].fd);
            s_udps[uid].fd = -1;
            s_udps[uid].active = 0u;
            s_udps[uid].local_port = 0u;
        }
    } else {
        (void)bt_handle_rtos_frame(shm, fh, payload);
    }
}

/* ========================= ACTIVE BRIDGE SESSION ========================= */

/* Only gate TX ring consumption when the *head* frame targets a congested/phys-busy TCP socket.
 * Prevents one stalled peer from blocking unrelated BT, Wi-Fi, UDP, or CLOSE_CONN frames! */
static int tx_head_blocked(volatile uint8_t *shm) {
    S5NetFrameHdr peek;
    if (!shm_peek_tx_hdr(shm, &peek, 0, 0u)) return 0;
    int is_close = 0;
    if (peek.type == S5_NET_MSG_ZC_TX) {
        S5NetZcDesc zc;
        if (!shm_peek_tx_hdr(shm, &peek, &zc, (uint32_t)sizeof(zc))) return 0;
        if (zc.proto != S5_NET_ZC_PROTO_TCP) return 0; /* Never stall UDP ZC behind TCP sockets */
    } else if (peek.type == S5_NET_MSG_CLOSE_CONN) {
        is_close = 1;
    } else if (peek.type != S5_NET_MSG_SEND_DATA) {
        return 0;
    }
    int32_t cid = peek.handle;
    if (cid < 0 || (uint32_t)cid >= S5_NET_MAX_CONNS || !s_conns[cid].active)
        return 0;
    if (is_close) {
        if (s_conns[cid].tx_len == 0u && !s_conns[cid].phys_active && !s_conns[cid].phys_q_valid)
            return 0;
        uint32_t now = sys_mono_ms();
        if (s_conns[cid].tx_stall_ms == 0u) {
            s_conns[cid].tx_stall_ms = now ? now : 1u;
        } else if ((uint32_t)(now - s_conns[cid].tx_stall_ms) >= 10000u) {
            return 0; /* Let CLOSE_CONN proceed and tear down dead peer */
        }
        return 1;
    }
    if (s_conns[cid].phys_active)
        return 1;
    if (s_conns[cid].tx_len + S5_NET_MAX_FRAME_PAYLOAD > CONN_TX_BUF_CAP) {
        /* Guard against a dead/stalled TCP peer wedging the global TX ring for other sockets/BT */
        uint32_t now = sys_mono_ms();
        if (s_conns[cid].tx_stall_ms == 0u) {
            s_conns[cid].tx_stall_ms = now ? now : 1u;
        } else if ((uint32_t)(now - s_conns[cid].tx_stall_ms) >= 10000u) {
            conn_close_slot(shm, (uint32_t)cid, 1, -110);
            return 0;
        }
        return 1;
    }
    s_conns[cid].tx_stall_ms = 0u;
    return 0;
}

static void write_sysctl(const char *path, const char *val) {
    int fd = sys_open(path, O_WRONLY | O_CLOEXEC, 0);
    if (fd < 0) return;
    uint32_t len = 0u;
    while (val[len]) len++;
    (void)sys_write(fd, val, len);
    (void)sys_close(fd);
}

static void tune_tcp_sysctls(int high_speed) {
    /* Stock mode (high_speed=0): conservative 1 MiB cap & tcp_timestamps=1 (100% lumixlab compat).
     * High-Speed mode (high_speed=1): 2 MiB rmem/wmem for BUDP, dev_weight=128, tcp_timestamps=0. */
    write_sysctl("/proc/sys/net/core/wmem_max", high_speed ? "2097152\n" : "1048576\n");
    write_sysctl("/proc/sys/net/core/rmem_max", high_speed ? "2097152\n" : "1048576\n");
    write_sysctl("/proc/sys/net/core/wmem_default", "262144\n");
    write_sysctl("/proc/sys/net/core/rmem_default", "262144\n");
    write_sysctl("/proc/sys/net/core/netdev_max_backlog", "1024\n");
    write_sysctl("/proc/sys/net/core/dev_weight", high_speed ? "128\n" : "64\n");
    write_sysctl("/proc/sys/net/ipv4/tcp_wmem", "4096 262144 1048576\n");
    write_sysctl("/proc/sys/net/ipv4/tcp_rmem", "4096 262144 1048576\n");
    write_sysctl("/proc/sys/net/ipv4/tcp_window_scaling", "1\n");
    write_sysctl("/proc/sys/net/ipv4/tcp_timestamps", high_speed ? "0\n" : "1\n");
    write_sysctl("/proc/sys/net/ipv4/tcp_low_latency", "0\n");
}

static uint32_t s5netd_crc32_ieee_update(uint32_t c, const uint8_t *data, uint32_t len) {
    static const uint32_t LUT[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
    };
    uint32_t i = 0u;
    if (((uintptr_t)data & 3u) == 0u) {
        const uint32_t *w = (const uint32_t *)(const void *)data;
        uint32_t nwords = len >> 2;
        for (uint32_t k = 0u; k < nwords; ++k) {
            uint32_t v = w[k];
            for (int b = 0; b < 4; ++b) {
                c ^= (v & 0xFFu);
                c = (c >> 4) ^ LUT[c & 0xFu];
                c = (c >> 4) ^ LUT[c & 0xFu];
                v >>= 8;
            }
        }
        i = nwords << 2;
    }
    for (; i < len; ++i) {
        c ^= data[i];
        c = (c >> 4) ^ LUT[c & 0xFu];
        c = (c >> 4) ^ LUT[c & 0xFu];
    }
    return c;
}

static void stage_sae_ko_asset(uint32_t phys_addr, uint32_t size, uint32_t expected_crc) {
    if (size < 52u || size > 262144u) return;
    if (!phys_range_allowed(phys_addr, size, 0)) return;

    int ro_fd = sys_open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC, 0);
    if (ro_fd < 0) return;

    uint32_t page_phys = phys_addr & ~4095u;
    uint32_t page_off  = phys_addr - page_phys;
    uint32_t map_len   = (page_off + size + 4095u) & ~4095u;
    void *v = sys_mmap_phys(map_len, PROT_READ, MAP_SHARED, ro_fd, page_phys);
    if (v == MAP_FAILED) {
        (void)sys_close(ro_fd);
        return;
    }

    const uint8_t *ko = (const uint8_t *)v + page_off;
    dmb_sy();

    /* Single-fetch TOCTOU-free streaming via private s_frame_tmp bounce buffer */
    uint32_t first_chunk = size;
    if (first_chunk > (uint32_t)sizeof(s_frame_tmp)) first_chunk = (uint32_t)sizeof(s_frame_tmp);
    k_memcpy(s_frame_tmp, ko, first_chunk);

    if (s_frame_tmp[0] == 0x7Fu && s_frame_tmp[1] == 'E' &&
        s_frame_tmp[2] == 'L'  && s_frame_tmp[3] == 'F') {
        (void)sys_unlink(S5_WIFI_SAE_KO_TMP_PATH);
        int out_fd = sys_open(S5_WIFI_SAE_KO_TMP_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (out_fd >= 0) {
            uint32_t crc = 0xFFFFFFFFu;
            uint32_t pos = 0u;
            int err = 0;
            while (pos < size) {
                if (s_sigterm) { err = -1; break; }
                uint32_t chunk = size - pos;
                if (chunk > (uint32_t)sizeof(s_frame_tmp)) chunk = (uint32_t)sizeof(s_frame_tmp);
                if (pos > 0u) k_memcpy(s_frame_tmp, ko + pos, chunk);
                crc = s5netd_crc32_ieee_update(crc, s_frame_tmp, chunk);
                uint32_t off = 0u;
                while (off < chunk) {
                    int32_t n = sys_write(out_fd, s_frame_tmp + off, chunk - off);
                    if (n > 0) {
                        off += (uint32_t)n;
                    } else if (n == -EINTR) {
                        if (s_sigterm) { err = -1; break; }
                    } else {
                        err = -1;
                        break;
                    }
                }
                if (err < 0) break;
                pos += chunk;
            }
            (void)sys_close(out_fd);
            if (err < 0 || (~crc) != expected_crc) (void)sys_unlink(S5_WIFI_SAE_KO_TMP_PATH);
        }
    }

    (void)sys_munmap(v, map_len);
    (void)sys_close(ro_fd);
}

/* ==================== PURE CPU3 BENCHMARK FAST PATH ====================== */

static void bench_local_send_or_queue(volatile uint8_t *shm, uint32_t cid,
                                      const uint8_t *buf, uint32_t len) {
    ConnSlot *c = &s_conns[cid];
    if (!c->active || c->fd < 0 || len == 0u) return;
    uint32_t off = 0u;
    if (c->tx_len == 0u) {
        while (off < len) {
            int32_t n = sys_send(c->fd, buf + off, len - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += (uint32_t)n;
                s_last_io_ms = sys_mono_ms();
            } else if (n == -EAGAIN || n == -EINTR) {
                break;
            } else {
                conn_close_slot(shm, cid, 1, n);
                return;
            }
        }
    }
    if (off < len && c->active) {
        uint32_t rem = len - off;
        if (c->tx_len + rem <= CONN_TX_BUF_CAP) {
            k_memcpy(c->tx_buf + c->tx_len, buf + off, rem);
            c->tx_len += rem;
        } else {
            conn_close_slot(shm, cid, 1, -12);
        }
    }
}

static void bench_local_pump_tx(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    if (!c->active || c->fd < 0 || c->bench_state != S5_BENCH_MODE_CPU3_TX) return;
    if (c->tx_len > 0u) {
        conn_flush_tx(shm, cid);
        if (!c->active || c->tx_len > 0u) return;
    }
    for (int burst = 0; burst < 64 && c->active && c->bench_done < c->bench_target; ++burst) {
        uint32_t rem = c->bench_target - c->bench_done;
        uint32_t chunk = (rem > (uint32_t)sizeof(s_bench_buf)) ? (uint32_t)sizeof(s_bench_buf) : rem;
        int sflags = MSG_NOSIGNAL | ((rem > chunk) ? MSG_MORE : 0);
        int32_t n = sys_send(c->fd, s_bench_buf, chunk, sflags);
        if (n > 0) {
            c->bench_done += (uint32_t)n;
            c->bench_pkts++;
            s_last_io_ms = sys_mono_ms();
        } else if (n == -EAGAIN || n == -EINTR) {
            break;
        } else {
            conn_close_slot(shm, cid, 1, n);
            return;
        }
    }
    if (c->active && c->bench_done >= c->bench_target) {
        conn_close_slot(shm, cid, 1, 0);
    }
}

static void bench_local_drain_rx(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    int rx_any = 0;
    for (int burst = 0; burst < 64 && c->active && c->bench_state == S5_BENCH_MODE_CPU3_RX; ++burst) {
        uint32_t rem = (c->bench_target > c->bench_done) ? (c->bench_target - c->bench_done) : 0u;
        uint32_t want = (rem == 0u || rem > (uint32_t)sizeof(s_bench_buf))
                        ? (uint32_t)sizeof(s_bench_buf) : rem;
        int32_t nr = sys_read(c->fd, s_bench_buf, want);
        if (nr > 0) {
            rx_any = 1;
            c->bench_done += (uint32_t)nr;
            c->bench_pkts++;
            if (c->bench_target > 0u && c->bench_done >= c->bench_target) {
                uint32_t dt = (uint32_t)(sys_mono_ms() - c->bench_t0_ms);
                if (dt == 0u) dt = 1u;
                uint32_t rsp[4];
                rsp[0] = S5_BENCH_RSP_MAGIC;
                rsp[1] = c->bench_done;
                rsp[2] = dt;
                rsp[3] = c->bench_pkts;
                bench_local_send_or_queue(shm, cid, (const uint8_t *)rsp, (uint32_t)sizeof(rsp));
                if (c->active) {
                    c->bench_state  = S5_BENCH_ST_PROBE;
                    c->bench_target = 0u;
                    c->bench_done   = 0u;
                    c->bench_pkts   = 0u;
                }
                break;
            }
        } else if (nr == 0) {
            if (c->tx_len > 0u) c->rx_eof = 1u;
            else conn_close_slot(shm, cid, 1, 0);
            break;
        } else {
            if (nr != -EAGAIN && nr != -EINTR)
                conn_close_slot(shm, cid, 1, nr);
            break;
        }
    }
    if (rx_any) {
        s_last_io_ms = sys_mono_ms();
    }
}

static void bench_local_drain_ping(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    int rx_any = 0;
    for (int burst = 0; burst < 16 && c->active && c->bench_state == S5_BENCH_MODE_CPU3_PING; ++burst) {
        int32_t nr = sys_read(c->fd, s_bench_buf, 1024u);
        if (nr > 0) {
            rx_any = 1;
            c->bench_done += (uint32_t)nr;
            c->bench_pkts++;
            bench_local_send_or_queue(shm, cid, s_bench_buf, (uint32_t)nr);
        } else if (nr == 0) {
            if (c->tx_len > 0u) c->rx_eof = 1u;
            else conn_close_slot(shm, cid, 1, 0);
            break;
        } else {
            if (nr != -EAGAIN && nr != -EINTR)
                conn_close_slot(shm, cid, 1, nr);
            break;
        }
    }
    if (rx_any) {
        s_last_io_ms = sys_mono_ms();
        if (c->active) apply_tcp_quickack(c->fd);
    }
}

static void diag_append_hex32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    static const char HEX[16] = "0123456789abcdef";
    wifi_append_str(buf, pos, cap, "0x");
    for (int sh = 28; sh >= 0; sh -= 4) {
        if (*pos + 1u < cap) buf[(*pos)++] = HEX[(v >> sh) & 0xFu];
    }
    if (*pos < cap) buf[*pos] = '\0';
}

static void diag_append_file(char *buf, uint32_t *pos, uint32_t cap,
                             const char *title, const char *path, uint32_t max_bytes) {
    wifi_append_str(buf, pos, cap, "[");
    wifi_append_str(buf, pos, cap, title);
    wifi_append_str(buf, pos, cap, "]\n");
    int fd = sys_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        wifi_append_str(buf, pos, cap, "(unavailable)\n");
        return;
    }
    uint32_t got = 0u;
    while (got < max_bytes && *pos + 2u < cap) {
        uint32_t room = cap - 2u - *pos;
        uint32_t want = max_bytes - got;
        if (want > room) want = room;
        int32_t n = sys_read(fd, buf + *pos, want);
        if (n <= 0) break;
        *pos += (uint32_t)n;
        got += (uint32_t)n;
    }
    (void)sys_close(fd);
    if (*pos > 0u && buf[*pos - 1u] != '\n' && *pos + 1u < cap) buf[(*pos)++] = '\n';
    if (*pos < cap) buf[*pos] = '\0';
}

static int diag_line_match(const char *s, uint32_t len) {
    static const char *const KEYS[] = {
        "pvsdio", "pvc_sdio", "mmc", "sdio", "SDIO", "PIO", "HIF-SDIO",
        "s5_sae", "s5_dma", "wlan", "HAL ERROR", "reports error", "BogoMIPS", "clock", "clk", "49500"
    };
    for (uint32_t k = 0u; k < (uint32_t)(sizeof(KEYS) / sizeof(KEYS[0])); ++k) {
        const char *needle = KEYS[k];
        uint32_t nlen = 0u;
        while (needle[nlen]) nlen++;
        if (nlen == 0u || nlen > len) continue;
        for (uint32_t i = 0u; i + nlen <= len; ++i) {
            uint32_t j = 0u;
            while (j < nlen && s[i + j] == needle[j]) j++;
            if (j == nlen) return 1;
        }
    }
    return 0;
}

static void diag_append_threads(char *out, uint32_t *pos, uint32_t cap) {
    wifi_append_str(out, pos, cap, "[PROC_THREADS]\n");
    int dfd = sys_open("/proc", O_RDONLY | O_CLOEXEC, 0);
    if (dfd < 0) {
        wifi_append_str(out, pos, cap, "(unavailable)\n");
        return;
    }
    uint8_t *dbuf = s_bench_buf + 16384u;
    uint32_t dbuf_cap = 4096u;
    char sbuf[320];
    for (;;) {
        int32_t n = sys_getdents64(dfd, dbuf, dbuf_cap);
        if (n <= 0) break;
        uint32_t off = 0u;
        while (off + 20u <= (uint32_t)n && *pos + 64u < cap) {
            uint16_t reclen = (uint16_t)dbuf[off + 16u] | ((uint16_t)dbuf[off + 17u] << 8);
            if (reclen < 20u || off + reclen > (uint32_t)n) break;
            const char *name = (const char *)(dbuf + off + 19u);
            if (name[0] >= '1' && name[0] <= '9') {
                int all_dig = 1;
                uint32_t plen = 0u;
                while (name[plen] && plen < 10u) {
                    if (name[plen] < '0' || name[plen] > '9') { all_dig = 0; break; }
                    plen++;
                }
                if (all_dig && name[plen] == '\0') {
                    char path[32];
                    uint32_t pp = 0u;
                    wifi_append_str(path, &pp, sizeof(path), "/proc/");
                    wifi_append_str(path, &pp, sizeof(path), name);
                    wifi_append_str(path, &pp, sizeof(path), "/stat");
                    int sfd = sys_open(path, O_RDONLY | O_CLOEXEC, 0);
                    if (sfd >= 0) {
                        int32_t sn = sys_read(sfd, sbuf, (uint32_t)(sizeof(sbuf) - 1u));
                        (void)sys_close(sfd);
                        if (sn > 0) {
                            sbuf[sn] = '\0';
                            /* Format: pid (comm) state ppid ... field14=utime field15=stime */
                            char *lp = 0, *rp = 0;
                            for (int32_t i = 0; i < sn; ++i) {
                                if (sbuf[i] == '(' && !lp) lp = sbuf + i;
                                if (sbuf[i] == ')') rp = sbuf + i;
                            }
                            if (lp && rp && rp > lp + 1) {
                                const char *q = rp + 1;
                                uint32_t field = 2u; /* next token is field 3 (state) */
                                uint32_t ut = 0u, st = 0u;
                                while (*q) {
                                    while (*q == ' ') q++;
                                    if (!*q) break;
                                    field++;
                                    if (field == 14u || field == 15u) {
                                        uint32_t val = 0u;
                                        while (*q >= '0' && *q <= '9') {
                                            val = val * 10u + (uint32_t)(*q - '0');
                                            q++;
                                        }
                                        if (field == 14u) ut = val;
                                        else { st = val; break; }
                                    } else {
                                        while (*q && *q != ' ') q++;
                                    }
                                }
                                if (ut + st > 0u) {
                                    wifi_append_str(out, pos, cap, name);
                                    wifi_append_str(out, pos, cap, " ");
                                    for (char *c = lp + 1; c < rp && *pos + 24u < cap; ++c)
                                        out[(*pos)++] = (*c == ' ') ? '_' : *c;
                                    out[*pos] = '\0';
                                    wifi_append_str(out, pos, cap, " ");
                                    wifi_append_u32(out, pos, cap, ut);
                                    wifi_append_str(out, pos, cap, " ");
                                    wifi_append_u32(out, pos, cap, st);
                                    wifi_append_str(out, pos, cap, "\n");
                                }
                            }
                        }
                    }
                }
            }
            off += reclen;
        }
    }
    (void)sys_close(dfd);
}

static void bench_local_send_diag(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    /* Layout in s_bench_buf[65536]:
     *   [0..7]         : 8-byte header { S5_BENCH_RSP_MAGIC, payload_len }
     *   [8..16383]     : ASCII diagnostic payload (max 16376 B <= CONN_TX_BUF_CAP)
     *   [32768..65535] : 32 KiB scratch for sys_syslog(SYSLOG_ACTION_READ_ALL) */
    char *out = (char *)(s_bench_buf + 8u);
    uint32_t cap = 16370u;
    uint32_t pos = 0u;
    out[0] = '\0';

    wifi_append_str(out, &pos, cap, "[META]\nmono_ms=");
    wifi_append_u32(out, &pos, cap, sys_mono_ms());
    wifi_append_str(out, &pos, cap, " s5_sae=");
    wifi_append_u32(out, &pos, cap, bt_file_exists(S5_WIFI_SAE_SYSFS) ? 1u : 0u);
    wifi_append_str(out, &pos, cap, " proc_s5_dma=");
    wifi_append_u32(out, &pos, cap, bt_file_exists("/proc/s5_dma") ? 1u : 0u);
    wifi_append_str(out, &pos, cap, "\n");

    /* Strictly read-only inspection of non-clear-on-read SDIO0 config registers */
    wifi_append_str(out, &pos, cap, "[SDIO0_REGS]\n");
    int ro_fd = sys_open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC, 0);
    if (ro_fd >= 0) {
        void *v = sys_mmap_phys(4096u, PROT_READ, MAP_SHARED, ro_fd, 0x7C304000u);
        if (v != MAP_FAILED) {
            const volatile uint32_t *r = (const volatile uint32_t *)v;
            uint32_t clk_ctrl = r[0x90u >> 2];
            uint32_t opt_reg  = r[0xA0u >> 2];
            uint32_t dma_en   = r[0x360u >> 2];
            uint32_t dma_mode = r[0x390u >> 2];
            uint32_t phase    = r[0x3C8u >> 2];
            wifi_append_str(out, &pos, cap, "0x7C304090(CLK_CTRL)=");
            diag_append_hex32(out, &pos, cap, clk_ctrl);
            wifi_append_str(out, &pos, cap, " 0x7C3040A0(OPT)=");
            diag_append_hex32(out, &pos, cap, opt_reg);
            wifi_append_str(out, &pos, cap, "\n0x7C304360(DMA_EN)=");
            diag_append_hex32(out, &pos, cap, dma_en);
            wifi_append_str(out, &pos, cap, " 0x7C304390(DMA_MODE)=");
            diag_append_hex32(out, &pos, cap, dma_mode);
            wifi_append_str(out, &pos, cap, " 0x7C3043C8(PHASE)=");
            diag_append_hex32(out, &pos, cap, phase);
            wifi_append_str(out, &pos, cap, "\n");
            (void)sys_munmap(v, 4096u);
        } else {
            wifi_append_str(out, &pos, cap, "(mmap 0x7C304000 failed)\n");
        }
        (void)sys_close(ro_fd);
    } else {
        wifi_append_str(out, &pos, cap, "(open /dev/mem failed)\n");
    }

    diag_append_file(out, &pos, cap, "PROC_STAT", "/proc/stat", 768u);
    diag_append_file(out, &pos, cap, "PROC_INTERRUPTS", "/proc/interrupts", 2048u);
    diag_append_file(out, &pos, cap, "PROC_NET_DEV", "/proc/net/dev", 1024u);
    diag_append_threads(out, &pos, cap);
    diag_append_file(out, &pos, cap, "PROC_NET_SNMP", "/proc/net/snmp", 1536u);
    diag_append_file(out, &pos, cap, "SOFTNET_STAT", "/proc/net/softnet_stat", 256u);
    diag_append_file(out, &pos, cap, "WLAN0_TXQLEN", "/sys/class/net/wlan0/tx_queue_len", 64u);
    diag_append_file(out, &pos, cap, "TCP_CC", "/proc/sys/net/ipv4/tcp_congestion_control", 64u);
    diag_append_file(out, &pos, cap, "PROC_CPUINFO", "/proc/cpuinfo", 512u);
    diag_append_file(out, &pos, cap, "SDIO_MAXFREQ", "/sys/module/pvc_sdio/parameters/maxfreq", 64u);
    diag_append_file(out, &pos, cap, "SDIO_NODMA", "/sys/module/pvc_sdio/parameters/nodma", 64u);
    diag_append_file(out, &pos, cap, "MMC0_IOS", "/sys/kernel/debug/mmc0/ios", 512u);
    diag_append_file(out, &pos, cap, "NF_CONNTRACK", "/proc/sys/net/netfilter/nf_conntrack_count", 64u);
    diag_append_file(out, &pos, cap, "PROC_MODULES", "/proc/modules", 1024u);

    wifi_append_str(out, &pos, cap, "[DMESG_SDIO]\n");
    char *kbuf = (char *)(s_bench_buf + 32768u);
    int32_t klen = sys_syslog(SYSLOG_ACTION_READ_ALL, kbuf, 32767);
    if (klen > 0) {
        kbuf[klen] = '\0';
        uint32_t off = 0u;
        while (off < (uint32_t)klen && pos + 8u < cap) {
            uint32_t eol = off;
            while (eol < (uint32_t)klen && kbuf[eol] != '\n') eol++;
            uint32_t llen = eol - off;
            if (llen > 0u && diag_line_match(kbuf + off, llen)) {
                uint32_t room = cap - 2u - pos;
                uint32_t cp = (llen > room) ? room : llen;
                k_memcpy(out + pos, kbuf + off, cp);
                pos += cp;
                out[pos++] = '\n';
            }
            off = (eol < (uint32_t)klen) ? (eol + 1u) : (uint32_t)klen;
        }
    }

    uint32_t hdr[2];
    hdr[0] = S5_BENCH_RSP_MAGIC;
    hdr[1] = pos;
    k_memcpy(s_bench_buf, hdr, 8u);
    bench_local_send_or_queue(shm, cid, s_bench_buf, 8u + pos);
    if (c->active) {
        if (c->tx_len > 0u) c->rx_eof = 1u;
        else conn_close_slot(shm, cid, 1, 0);
    }
}

static void bench_local_drain_udp_rx(void) {
    if (s_bench_udp_fd < 0 || s_bench_udp_cid < 0) return;
    ConnSlot *c = &s_conns[s_bench_udp_cid];
    if (!c->active || c->bench_state != S5_BENCH_MODE_CPU3_UDP_RX) return;
    int got_any = 0;
    for (int round = 0; round < 4; ++round) {
        for (uint32_t k = 0u; k < S5_UDP_MMSG_BATCH; ++k) {
            s_udp_iov[k].iov_base              = s_bench_buf + k * S5_BENCH_UDP_PKT_SZ;
            s_udp_iov[k].iov_len               = S5_BENCH_UDP_PKT_SZ;
            s_udp_mmsg[k].msg_hdr.msg_name     = 0;
            s_udp_mmsg[k].msg_hdr.msg_namelen  = 0u;
            s_udp_mmsg[k].msg_hdr.msg_iov      = &s_udp_iov[k];
            s_udp_mmsg[k].msg_hdr.msg_iovlen   = 1u;
            s_udp_mmsg[k].msg_hdr.msg_control  = 0;
            s_udp_mmsg[k].msg_hdr.msg_controllen = 0u;
            s_udp_mmsg[k].msg_hdr.msg_flags    = 0u;
            s_udp_mmsg[k].msg_len              = 0u;
        }
        int32_t cnt = sys_recvmmsg(s_bench_udp_fd, s_udp_mmsg, S5_UDP_MMSG_BATCH, MSG_DONTWAIT, 0);
        if (cnt <= 0) break;
        uint32_t now = sys_mono_ms();
        if (c->bench_pkts == 0u) c->bench_t0_ms = now;
        s_bench_udp_last_ms = now;
        for (int32_t k = 0; k < cnt; ++k) {
            c->bench_done += s_udp_mmsg[k].msg_len;
            c->bench_pkts++;
        }
        got_any = 1;
        if ((uint32_t)cnt < S5_UDP_MMSG_BATCH) break;
    }
    if (got_any) s_last_io_ms = s_bench_udp_last_ms;
}

static void bench_local_udp_ctrl_rx(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    uint8_t tmp[16];
    int32_t nr = sys_read(c->fd, tmp, sizeof(tmp));
    if (nr > 0 || nr == 0) {
        bench_local_drain_udp_rx();
        uint32_t end_ms = (s_bench_udp_last_ms >= c->bench_t0_ms && c->bench_pkts > 0u)
                          ? s_bench_udp_last_ms : sys_mono_ms();
        uint32_t dt = (c->bench_pkts > 0u) ? (uint32_t)(end_ms - c->bench_t0_ms) : 1u;
        if (dt == 0u) dt = 1u;
        uint32_t rsp[4];
        rsp[0] = S5_BENCH_RSP_MAGIC;
        rsp[1] = c->bench_done;
        rsp[2] = dt;
        rsp[3] = c->bench_pkts;
        bench_udp_close();
        bench_local_send_or_queue(shm, cid, (const uint8_t *)rsp, (uint32_t)sizeof(rsp));
        if (c->active) {
            if (c->tx_len > 0u) c->rx_eof = 1u;
            else conn_close_slot(shm, cid, 1, 0);
        }
    } else if (nr != -EAGAIN && nr != -EINTR) {
        conn_close_slot(shm, cid, 1, nr);
    }
}

static void bench_local_pump_udp_tx(volatile uint8_t *shm, uint32_t cid) {
    if (s_bench_udp_fd < 0 || s_bench_udp_cid != (int32_t)cid) return;
    ConnSlot *c = &s_conns[cid];
    if (!c->active || c->bench_state != S5_BENCH_MODE_CPU3_UDP_TX) return;

    struct linux_sockaddr_in dst;
    void *name_ptr = 0;
    uint32_t name_len = 0u;
    if (!s_bench_udp_connected) {
        k_memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port   = htons16(s_bench_udp_peer_port);
        dst.sin_addr   = s_bench_udp_peer_ip;
        name_ptr       = &dst;
        name_len       = (uint32_t)sizeof(dst);
    }

    int sent_any = 0;
    for (int round = 0; round < 4 && c->bench_done < c->bench_target; ++round) {
        uint32_t rem = c->bench_target - c->bench_done;
        uint32_t n = 0u;
        uint32_t seq_base = c->bench_pkts;
        while (n < S5_UDP_MMSG_BATCH && rem > 0u) {
            uint32_t psz = (rem > S5_BENCH_UDP_PKT_SZ) ? S5_BENCH_UDP_PKT_SZ : rem;
            if (psz < 4u) psz = 4u;
            uint8_t *pkt = s_bench_buf + n * S5_BENCH_UDP_PKT_SZ;
            uint32_t seq = seq_base + n;
            k_memcpy(pkt, &seq, 4u);
            s_udp_iov[n].iov_base               = pkt;
            s_udp_iov[n].iov_len                = psz;
            s_udp_mmsg[n].msg_hdr.msg_name      = name_ptr;
            s_udp_mmsg[n].msg_hdr.msg_namelen   = name_len;
            s_udp_mmsg[n].msg_hdr.msg_iov       = &s_udp_iov[n];
            s_udp_mmsg[n].msg_hdr.msg_iovlen    = 1u;
            s_udp_mmsg[n].msg_hdr.msg_control   = 0;
            s_udp_mmsg[n].msg_hdr.msg_controllen = 0u;
            s_udp_mmsg[n].msg_hdr.msg_flags     = 0u;
            s_udp_mmsg[n].msg_len               = 0u;
            rem = (rem > psz) ? (rem - psz) : 0u;
            n++;
        }
        if (n == 0u) break;
        int32_t sent = sys_sendmmsg(s_bench_udp_fd, s_udp_mmsg, n, MSG_DONTWAIT);
        if (sent > 0) {
            for (int32_t k = 0; k < sent; ++k) {
                uint32_t mlen = s_udp_mmsg[k].msg_len;
                c->bench_done += (mlen > 0u) ? mlen : s_udp_iov[k].iov_len;
                c->bench_pkts++;
            }
            sent_any = 1;
            if ((uint32_t)sent < n) break;
        } else {
            break;
        }
    }
    if (sent_any) s_last_io_ms = sys_mono_ms();
    if (c->bench_done >= c->bench_target) {
        uint32_t dt = (uint32_t)(sys_mono_ms() - c->bench_t0_ms);
        if (dt == 0u) dt = 1u;
        uint32_t rsp[4];
        rsp[0] = S5_BENCH_RSP_MAGIC;
        rsp[1] = c->bench_done;
        rsp[2] = dt;
        rsp[3] = c->bench_pkts;
        bench_udp_close();
        bench_local_send_or_queue(shm, cid, (const uint8_t *)rsp, (uint32_t)sizeof(rsp));
        if (c->active) {
            if (c->tx_len > 0u) c->rx_eof = 1u;
            else conn_close_slot(shm, cid, 1, 0);
        }
    }
}

/* Reliable Bulk-UDP + 256-pkt Sliding Window Sparse Bitmap SACK (Modes 17/18).
 * Cuts reverse half-duplex Wi-Fi ACK turnarounds by ~24x vs TCP and batches syscalls via sendmmsg/recvmmsg. */
static void budp_send_sack(int count) {
    if (s_bench_udp_fd < 0 || s_bench_udp_peer_port == 0u || s_bench_udp_peer_ip == 0u) return;
    uint32_t sack[10];
    sack[0] = S5_BUDP_SACK_MAGIC;
    sack[1] = s_budp_base;
    for (uint32_t k = 0u; k < 8u; ++k) sack[2u + k] = s_budp_mask[k];
    if (s_bench_udp_connected) {
        for (int i = 0; i < count; ++i)
            (void)sys_send(s_bench_udp_fd, sack, sizeof(sack), MSG_DONTWAIT);
    } else {
        struct linux_sockaddr_in dst;
        k_memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port   = htons16(s_bench_udp_peer_port);
        dst.sin_addr   = s_bench_udp_peer_ip;
        for (int i = 0; i < count; ++i)
            (void)sys_sendto(s_bench_udp_fd, sack, sizeof(sack), MSG_DONTWAIT, &dst, (uint32_t)sizeof(dst));
    }
    s_budp_since_sack   = 0u;
    s_budp_last_sack_ms = sys_mono_ms();
}

static void budp_shift_mask_one(void) {
    for (uint32_t k = 0u; k < 7u; ++k)
        s_budp_mask[k] = (s_budp_mask[k] >> 1) | (s_budp_mask[k + 1u] << 31);
    s_budp_mask[7] >>= 1;
}

static void bench_budp_rx_drain(volatile uint8_t *shm, uint32_t cid) {
    if (s_bench_udp_fd < 0 || s_bench_udp_cid != (int32_t)cid) return;
    ConnSlot *c = &s_conns[cid];
    if (!c->active || c->bench_state != S5_BENCH_MODE_CPU3_BUDP_RX) return;
    int got_any = 0;
    uint32_t last_now = 0u;
    for (int round = 0; round < 4; ++round) {
        int need_peer = (s_bench_udp_peer_port == 0u) ? 1 : 0;
        for (uint32_t k = 0u; k < S5_UDP_MMSG_BATCH; ++k) {
            s_udp_iov[k].iov_base               = s_bench_buf + k * S5_BENCH_UDP_PKT_SZ;
            s_udp_iov[k].iov_len                = S5_BENCH_UDP_PKT_SZ;
            s_udp_mmsg[k].msg_hdr.msg_name      = need_peer ? (void *)&s_udp_mpeer[k] : 0;
            s_udp_mmsg[k].msg_hdr.msg_namelen   = need_peer ? (uint32_t)sizeof(s_udp_mpeer[k]) : 0u;
            s_udp_mmsg[k].msg_hdr.msg_iov       = &s_udp_iov[k];
            s_udp_mmsg[k].msg_hdr.msg_iovlen    = 1u;
            s_udp_mmsg[k].msg_hdr.msg_control   = 0;
            s_udp_mmsg[k].msg_hdr.msg_controllen = 0u;
            s_udp_mmsg[k].msg_hdr.msg_flags     = 0u;
            s_udp_mmsg[k].msg_len               = 0u;
        }
        int32_t cnt = sys_recvmmsg(s_bench_udp_fd, s_udp_mmsg, S5_UDP_MMSG_BATCH, MSG_DONTWAIT, 0);
        if (cnt <= 0) break;
        uint32_t now = sys_mono_ms();
        last_now = now;
        got_any = 1;
        for (int32_t k = 0; k < cnt; ++k) {
            uint32_t nr = s_udp_mmsg[k].msg_len;
            if (nr < 8u) continue;
            if (c->bench_pkts == 0u) c->bench_t0_ms = now;
            if (s_bench_udp_peer_port == 0u && need_peer && s_udp_mpeer[k].sin_port != 0u) {
                s_bench_udp_peer_ip   = s_udp_mpeer[k].sin_addr;
                s_bench_udp_peer_port = htons16(s_udp_mpeer[k].sin_port);
                if (sys_connect(s_bench_udp_fd, &s_udp_mpeer[k], (uint32_t)sizeof(s_udp_mpeer[k])) == 0)
                    s_bench_udp_connected = 1u;
            }
            const uint8_t *pkt = s_bench_buf + (uint32_t)k * S5_BENCH_UDP_PKT_SZ;
            uint32_t seq = 0u, dlen = 0u;
            k_memcpy(&seq, pkt, 4u);
            k_memcpy(&dlen, pkt + 4u, 4u);
            if (dlen > nr - 8u) dlen = nr - 8u;
            if (seq >= s_budp_base && seq < s_budp_base + S5_BUDP_WIN && seq < s_budp_total_pkts) {
                uint32_t d = seq - s_budp_base;
                uint32_t w = d >> 5, b = 1u << (d & 31u);
                if ((s_budp_mask[w] & b) == 0u) {
                    s_budp_mask[w] |= b;
                    c->bench_done += dlen;
                    c->bench_pkts++;
                }
                while (s_budp_base < s_budp_total_pkts && (s_budp_mask[0] & 1u) != 0u) {
                    budp_shift_mask_one();
                    s_budp_base++;
                }
            }
            s_budp_since_sack++;
            if (s_budp_base >= s_budp_total_pkts) {
                budp_send_sack(3);
                uint32_t dt = (uint32_t)(now - c->bench_t0_ms);
                if (dt == 0u) dt = 1u;
                uint32_t rsp[4] = { S5_BENCH_RSP_MAGIC, c->bench_done, dt, c->bench_pkts };
                bench_udp_close();
                bench_local_send_or_queue(shm, cid, (const uint8_t *)rsp, (uint32_t)sizeof(rsp));
                if (c->active) {
                    if (c->tx_len > 0u) c->rx_eof = 1u;
                    else conn_close_slot(shm, cid, 1, 0);
                }
                return;
            }
        }
        if (s_budp_since_sack >= 64u || (uint32_t)(now - s_budp_last_sack_ms) >= 6u)
            budp_send_sack(1);
        if ((uint32_t)cnt < S5_UDP_MMSG_BATCH) break;
    }
    if (got_any) {
        s_last_io_ms        = last_now;
        s_bench_udp_last_ms = last_now;
    }
}

static uint32_t budp_prep_pkt(uint32_t slot, uint32_t seq, uint32_t total_bytes,
                              void *name_ptr, uint32_t name_len) {
    uint32_t off = seq * S5_BUDP_PAY_SZ;
    if (off >= total_bytes) return 0u;
    uint32_t rem = total_bytes - off;
    uint32_t dlen = (rem > S5_BUDP_PAY_SZ) ? S5_BUDP_PAY_SZ : rem;
    uint8_t *pkt = s_bench_buf + slot * S5_BENCH_UDP_PKT_SZ;
    k_memcpy(pkt, &seq, 4u);
    k_memcpy(pkt + 4u, &dlen, 4u);
    s_udp_iov[slot].iov_base                = pkt;
    s_udp_iov[slot].iov_len                 = 8u + dlen;
    s_udp_mmsg[slot].msg_hdr.msg_name       = name_ptr;
    s_udp_mmsg[slot].msg_hdr.msg_namelen    = name_len;
    s_udp_mmsg[slot].msg_hdr.msg_iov        = &s_udp_iov[slot];
    s_udp_mmsg[slot].msg_hdr.msg_iovlen     = 1u;
    s_udp_mmsg[slot].msg_hdr.msg_control    = 0;
    s_udp_mmsg[slot].msg_hdr.msg_controllen = 0u;
    s_udp_mmsg[slot].msg_hdr.msg_flags      = 0u;
    s_udp_mmsg[slot].msg_len                = 0u;
    return 1u;
}

static void bench_budp_tx_step(volatile uint8_t *shm, uint32_t cid) {
    if (s_bench_udp_fd < 0 || s_bench_udp_cid != (int32_t)cid) return;
    ConnSlot *c = &s_conns[cid];
    if (!c->active || c->bench_state != S5_BENCH_MODE_CPU3_BUDP_TX) return;

    struct linux_sockaddr_in dst;
    void *name_ptr = 0;
    uint32_t name_len = 0u;
    if (!s_bench_udp_connected) {
        k_memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port   = htons16(s_bench_udp_peer_port);
        dst.sin_addr   = s_bench_udp_peer_ip;
        name_ptr       = &dst;
        name_len       = (uint32_t)sizeof(dst);
    }

    uint32_t now = sys_mono_ms();
    int got_sack = 0;
    for (int sb = 0; sb < 16; ++sb) {
        uint32_t sack[10];
        int32_t nr = sys_recvfrom(s_bench_udp_fd, sack, sizeof(sack), MSG_DONTWAIT, 0, 0);
        if (nr < (int32_t)sizeof(sack)) break;
        if (sack[0] != S5_BUDP_SACK_MAGIC) continue;
        if (sack[1] >= s_budp_base) {
            s_budp_base = sack[1];
            for (uint32_t k = 0u; k < 8u; ++k) s_budp_mask[k] = sack[2u + k];
            if (s_budp_next < s_budp_base) s_budp_next = s_budp_base;
            got_sack = 1;
            s_budp_last_sack_ms = now;
            s_bench_udp_last_ms = now;
        }
    }
    if (s_budp_base >= s_budp_total_pkts) {
        uint32_t dt = (uint32_t)(now - c->bench_t0_ms);
        if (dt == 0u) dt = 1u;
        uint32_t rsp[4] = { S5_BENCH_RSP_MAGIC, c->bench_target, dt, s_budp_rtx_cnt };
        bench_udp_close();
        bench_local_send_or_queue(shm, cid, (const uint8_t *)rsp, (uint32_t)sizeof(rsp));
        if (c->active) {
            if (c->tx_len > 0u) c->rx_eof = 1u;
            else conn_close_slot(shm, cid, 1, 0);
        }
        return;
    }

    int rto_due = ((uint32_t)(now - s_budp_last_sack_ms) >= 40u) ? 1 : 0;
    if (got_sack || rto_due) {
        uint32_t hi = s_budp_next;
        if (hi > s_budp_base + S5_BUDP_WIN) hi = s_budp_base + S5_BUDP_WIN;
        uint32_t lim = hi;
        uint32_t min_age = 40u;
        if (!rto_due) {
            uint32_t max_seen = s_budp_base;
            for (uint32_t d = 0u; d < (hi - s_budp_base); ++d)
                if (s_budp_mask[d >> 5] & (1u << (d & 31u))) max_seen = s_budp_base + d;
            lim = (max_seen > s_budp_base + 16u) ? (max_seen - 16u) : s_budp_base;
            min_age = 25u;
        } else {
            s_budp_last_sack_ms = now;
        }
        uint32_t rtx_seqs[24];
        uint32_t rn = 0u;
        for (uint32_t seq = s_budp_base; seq < lim && rn < 24u; ++seq) {
            uint32_t d = seq - s_budp_base;
            if ((s_budp_mask[d >> 5] & (1u << (d & 31u))) == 0u) {
                uint32_t age = (uint32_t)(uint16_t)((uint16_t)now - s_budp_tx_ms[seq & (S5_BUDP_WIN - 1u)]);
                if (age < min_age) continue;
                if (budp_prep_pkt(rn, seq, c->bench_target, name_ptr, name_len))
                    rtx_seqs[rn++] = seq;
            }
        }
        if (rn > 0u) {
            int32_t sent = sys_sendmmsg(s_bench_udp_fd, s_udp_mmsg, rn, MSG_DONTWAIT);
            if (sent > 0) {
                for (int32_t k = 0; k < sent; ++k)
                    s_budp_tx_ms[rtx_seqs[k] & (S5_BUDP_WIN - 1u)] = (uint16_t)now;
                s_budp_rtx_cnt += (uint32_t)sent;
                s_last_io_ms = now;
            }
        }
    }
    for (int round = 0; round < 2 && s_budp_next < s_budp_total_pkts &&
         s_budp_next < s_budp_base + S5_BUDP_WIN; ++round) {
        uint32_t n = 0u;
        while (n < S5_UDP_MMSG_BATCH && s_budp_next + n < s_budp_total_pkts &&
               s_budp_next + n < s_budp_base + S5_BUDP_WIN) {
            if (!budp_prep_pkt(n, s_budp_next + n, c->bench_target, name_ptr, name_len)) break;
            n++;
        }
        if (n == 0u) break;
        int32_t sent = sys_sendmmsg(s_bench_udp_fd, s_udp_mmsg, n, MSG_DONTWAIT);
        if (sent > 0) {
            for (int32_t k = 0; k < sent; ++k) {
                s_budp_tx_ms[s_budp_next & (S5_BUDP_WIN - 1u)] = (uint16_t)now;
                s_budp_next++;
                c->bench_pkts++;
            }
            s_last_io_ms = now;
            if ((uint32_t)sent < n) break;
        } else {
            break;
        }
    }
}

/* Returns 1 if handled locally (or waiting/closed), 0 to fall through to normal RTOS RX. */
static int bench_local_probe(volatile uint8_t *shm, uint32_t cid) {
    ConnSlot *c = &s_conns[cid];
    uint8_t pk[12];
    int32_t n = sys_recvfrom(c->fd, pk, 12u, MSG_PEEK | MSG_DONTWAIT, 0, 0);
    if (n < 0) {
        if (n == -EAGAIN || n == -EINTR) return 1;
        conn_close_slot(shm, cid, 1, n);
        return 1;
    }
    if (n == 0) {
        if (c->tx_len > 0u) c->rx_eof = 1u;
        else conn_close_slot(shm, cid, 1, 0);
        return 1;
    }
    static const uint8_t k_magic[4] = { 0x53u, 0x35u, 0x42u, 0x4Du }; /* "S5BM" */
    uint32_t chk = (n < 4) ? (uint32_t)n : 4u;
    for (uint32_t k = 0u; k < chk; ++k) {
        if (pk[k] != k_magic[k]) {
            c->bench_state = 0u;
            return 0;
        }
    }
    if (n < 12) {
        if (++c->bench_pkts > 8u) {
            c->bench_state = 0u;
            return 0;
        }
        return 1;
    }
    uint8_t mode = pk[4];
    if (mode != S5_BENCH_MODE_CPU3_RX &&
        mode != S5_BENCH_MODE_CPU3_TX &&
        mode != S5_BENCH_MODE_CPU3_PING &&
        mode != S5_BENCH_MODE_CPU3_DIAG &&
        mode != S5_BENCH_MODE_CPU3_UDP_RX &&
        mode != S5_BENCH_MODE_CPU3_UDP_TX &&
        mode != S5_BENCH_MODE_CPU3_BUDP_RX &&
        mode != S5_BENCH_MODE_CPU3_BUDP_TX) {
        c->bench_state = 0u;
        return 0;
    }
    uint16_t udp_port = (uint16_t)pk[6] | ((uint16_t)pk[7] << 8);
    uint32_t total = (uint32_t)pk[8] | ((uint32_t)pk[9] << 8) |
                     ((uint32_t)pk[10] << 16) | ((uint32_t)pk[11] << 24);
    if (total > S5_BENCH_MAX_BYTES) total = S5_BENCH_MAX_BYTES;
    int32_t cr = sys_read(c->fd, pk, 12u);
    if (cr != 12) {
        conn_close_slot(shm, cid, 1, (cr < 0) ? cr : -5);
        return 1;
    }
    if (mode == S5_BENCH_MODE_CPU3_DIAG) {
        c->bench_state = S5_BENCH_MODE_CPU3_DIAG;
        bench_local_send_diag(shm, cid);
        return 1;
    }
    c->bench_state  = mode;
    c->bench_target = total;
    c->bench_done   = 0u;
    c->bench_t0_ms  = sys_mono_ms();
    c->bench_pkts   = 0u;
    s_last_io_ms    = c->bench_t0_ms;
    if (mode == S5_BENCH_MODE_CPU3_UDP_RX) {
        if (s_bench_udp_cid >= 0 && s_bench_udp_cid != (int32_t)cid)
            conn_close_slot(shm, (uint32_t)s_bench_udp_cid, 1, -16);
        bench_udp_close();
        if (udp_port == 0u) udp_port = 2225u;
        if (udp_port < 1024u) { conn_close_slot(shm, cid, 1, -13); return 1; }
        int ufd = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (ufd < 0) { conn_close_slot(shm, cid, 1, ufd); return 1; }
        int one = 1, rcvbuf = 1048576;
        (void)sys_setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        (void)sys_setsockopt(ufd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        set_nonblock(ufd);
        struct linux_sockaddr_in sa;
        k_memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port   = htons16(udp_port);
        if (sys_bind(ufd, &sa, sizeof(sa)) < 0) {
            (void)sys_close(ufd);
            conn_close_slot(shm, cid, 1, -98);
            return 1;
        }
        s_bench_udp_fd        = ufd;
        s_bench_udp_cid       = (int32_t)cid;
        s_bench_udp_peer_ip   = c->peer_ipv4_be;
        s_bench_udp_peer_port = udp_port;
        s_bench_udp_last_ms   = c->bench_t0_ms;
        uint32_t ack[2] = { S5_BENCH_RSP_MAGIC, (uint32_t)udp_port };
        bench_local_send_or_queue(shm, cid, (const uint8_t *)ack, (uint32_t)sizeof(ack));
        return 1;
    }
    if (mode == S5_BENCH_MODE_CPU3_UDP_TX) {
        if (s_bench_udp_cid >= 0 && s_bench_udp_cid != (int32_t)cid)
            conn_close_slot(shm, (uint32_t)s_bench_udp_cid, 1, -16);
        bench_udp_close();
        if (udp_port == 0u || c->peer_ipv4_be == 0u) {
            conn_close_slot(shm, cid, 1, -22);
            return 1;
        }
        int ufd = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (ufd < 0) { conn_close_slot(shm, cid, 1, ufd); return 1; }
        int sndbuf = 2097152;
        (void)sys_setsockopt(ufd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        apply_wmm_ac_vi(ufd);
        set_nonblock(ufd);
        struct linux_sockaddr_in dst;
        k_memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port   = htons16(udp_port);
        dst.sin_addr   = c->peer_ipv4_be;
        if (sys_connect(ufd, &dst, (uint32_t)sizeof(dst)) == 0)
            s_bench_udp_connected = 1u;
        s_bench_udp_fd        = ufd;
        s_bench_udp_cid       = (int32_t)cid;
        s_bench_udp_peer_ip   = c->peer_ipv4_be;
        s_bench_udp_peer_port = udp_port;
        s_bench_udp_last_ms   = c->bench_t0_ms;
        k_memset(s_bench_buf, 0x55, S5_UDP_MMSG_BATCH * S5_BENCH_UDP_PKT_SZ);
        bench_local_pump_udp_tx(shm, cid);
        return 1;
    }
    if (mode == S5_BENCH_MODE_CPU3_BUDP_RX) {
        if (s_bench_udp_cid >= 0 && s_bench_udp_cid != (int32_t)cid)
            conn_close_slot(shm, (uint32_t)s_bench_udp_cid, 1, -16);
        bench_udp_close();
        if (udp_port == 0u) udp_port = 2225u;
        if (udp_port < 1024u) { conn_close_slot(shm, cid, 1, -13); return 1; }
        int ufd = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (ufd < 0) { conn_close_slot(shm, cid, 1, ufd); return 1; }
        int one = 1, rcvbuf = 2097152;
        (void)sys_setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        (void)sys_setsockopt(ufd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        apply_wmm_ac_vi(ufd);
        set_nonblock(ufd);
        struct linux_sockaddr_in sa;
        k_memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port   = htons16(udp_port);
        if (sys_bind(ufd, &sa, sizeof(sa)) < 0) {
            (void)sys_close(ufd);
            conn_close_slot(shm, cid, 1, -98);
            return 1;
        }
        s_bench_udp_fd        = ufd;
        s_bench_udp_cid       = (int32_t)cid;
        s_bench_udp_peer_ip   = c->peer_ipv4_be;
        s_bench_udp_peer_port = 0u; /* learned from first PC UDP datagram */
        s_bench_udp_last_ms   = c->bench_t0_ms;
        s_budp_total_pkts     = (total + S5_BUDP_PAY_SZ - 1u) / S5_BUDP_PAY_SZ;
        s_budp_last_sack_ms   = c->bench_t0_ms;
        uint32_t ack[2] = { S5_BENCH_RSP_MAGIC, (uint32_t)udp_port };
        bench_local_send_or_queue(shm, cid, (const uint8_t *)ack, (uint32_t)sizeof(ack));
        return 1;
    }
    if (mode == S5_BENCH_MODE_CPU3_BUDP_TX) {
        if (s_bench_udp_cid >= 0 && s_bench_udp_cid != (int32_t)cid)
            conn_close_slot(shm, (uint32_t)s_bench_udp_cid, 1, -16);
        bench_udp_close();
        if (udp_port == 0u || c->peer_ipv4_be == 0u) {
            conn_close_slot(shm, cid, 1, -22);
            return 1;
        }
        int ufd = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (ufd < 0) { conn_close_slot(shm, cid, 1, ufd); return 1; }
        int sndbuf = 2097152, rcvbuf = 262144;
        (void)sys_setsockopt(ufd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        (void)sys_setsockopt(ufd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        apply_wmm_ac_vi(ufd);
        set_nonblock(ufd);
        struct linux_sockaddr_in dst;
        k_memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port   = htons16(udp_port);
        dst.sin_addr   = c->peer_ipv4_be;
        if (sys_connect(ufd, &dst, (uint32_t)sizeof(dst)) == 0)
            s_bench_udp_connected = 1u;
        s_bench_udp_fd        = ufd;
        s_bench_udp_cid       = (int32_t)cid;
        s_bench_udp_peer_ip   = c->peer_ipv4_be;
        s_bench_udp_peer_port = udp_port;
        s_bench_udp_last_ms   = c->bench_t0_ms;
        s_budp_total_pkts     = (total + S5_BUDP_PAY_SZ - 1u) / S5_BUDP_PAY_SZ;
        s_budp_last_sack_ms   = c->bench_t0_ms;
        k_memset(s_bench_buf, 0x55, S5_UDP_MMSG_BATCH * S5_BENCH_UDP_PKT_SZ);
        bench_budp_tx_step(shm, cid);
        return 1;
    }
    if (mode == S5_BENCH_MODE_CPU3_TX) {
        apply_wmm_ac_vi(c->fd);
        s_bench_buf[0] = 0x53u;
        s_bench_buf[sizeof(s_bench_buf) - 1u] = 0x35u;
        bench_local_pump_tx(shm, cid);
    } else if (mode == S5_BENCH_MODE_CPU3_RX) {
        bench_local_drain_rx(shm, cid);
    } else if (mode == S5_BENCH_MODE_CPU3_PING) {
        bench_local_drain_ping(shm, cid);
    }
    return 1;
}

static int run_active_session(int icc_fd, uint32_t shm_phys, uint32_t shm_size,
                              uint32_t *out_reopen_phys, uint32_t *out_reopen_size) {
    if (out_reopen_phys) *out_reopen_phys = 0u;
    if (out_reopen_size) *out_reopen_size = 0u;
    if (shm_phys != S5_NET_SHM_PHYS_ADDR || shm_size != S5_NET_SHM_SIZE) return 0;
    s_wifi_high_speed = 0u;
    s_sta_ps_enable   = 1u;
    s_sta_sdio_hs     = 0u;
    tune_tcp_sysctls(0);

    int mem_fd = sys_open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC, 0);
    if (mem_fd < 0) return 0;

    void *map = sys_mmap_phys(shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, shm_phys);
    if (map == MAP_FAILED) {
        (void)sys_close(mem_fd);
        return 0;
    }

    volatile uint8_t *shm = (volatile uint8_t *)map;
    S5NetShmHdr *hdr = (S5NetShmHdr *)map;
    if (hdr->magic != S5_NET_SHM_MAGIC || hdr->version != S5_NET_SHM_VERSION || hdr->rtos_enabled == 0u) {
        (void)sys_munmap(map, shm_size);
        (void)sys_close(mem_fd);
        return 0;
    }

    /* Switch icc_fd read timeout to 0 (non-blocking) while active so draining doorbells never stalls poll() */
    int32_t zero_timeout = 0;
    (void)sys_ioctl(icc_fd, S5_NET_ICC_IOCTL_TIMEOUT, &zero_timeout);

    close_all_sockets();
    c3sh_kill_and_reset(0, 0, 0);
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        s_conns[i].phys_done_cnt     = 0u;
        s_conns[i].phys_q_valid      = 0u;
        s_conns[i].rx_phys_active    = 0u;
        s_conns[i].rx_phys_done_cnt  = 0u;
        s_conns[i].rx_phys_stage_len = 0u;
        s_conns[i].close_pending     = 0u;
        s_conns[i].rx_eof            = 0u;
        s_conns[i].tx_stall_ms       = 0u;
    }
    s_mem_fd = mem_fd;
    bt_close_dev(0, 0);
    s_zc_rx_cursor = 0u;
    s_inbound_cursor = 0u;
    s_last_io_ms = 0u;
    s_teardown_hdr = 0;
    s_active_hdr = hdr;
    refresh_entropy(shm);
    dmb_sy();
    (void)sys_unlink(S5_WIFI_SAE_KO_TMP_PATH);
    {
        uint32_t sae_pa  = hdr->asset_sae_phys;
        uint32_t sae_sz  = hdr->asset_sae_size;
        uint32_t sae_crc = hdr->asset_sae_crc32;
        if (sae_pa != 0u && sae_sz >= 52u && sae_sz <= 262144u) {
            stage_sae_ko_asset(sae_pa, sae_sz, sae_crc);
        }
    }
    hdr->linux_ready = 1u;
    dmb_sy();
    probe_wifi_status(shm, 1);

    uint32_t tick_cnt = 0u;
    uint32_t last_probe_ms = sys_mono_ms();
    int running = 1;

    while (running && !s_sigterm) {
        if (hdr->rtos_enabled == 0u || hdr->magic != S5_NET_SHM_MAGIC)
            break;

        /* 0. Retry any deferred SEND_PHYS_DONE, RECV_PHYS_DONE, or CONN_CLOSED completions (zero-loss!) */
        int any_ctrl_pending = 0;
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
            if (s_conns[i].phys_done_cnt > 0u) {
                conn_try_flush_phys_done(shm, i);
                if (s_conns[i].phys_done_cnt > 0u) any_ctrl_pending = 1;
            }
            if (s_conns[i].rx_phys_done_cnt > 0u) {
                conn_try_flush_rx_phys_done(shm, i);
                if (s_conns[i].rx_phys_done_cnt > 0u) any_ctrl_pending = 1;
            }
            if (s_conns[i].close_pending) {
                conn_try_flush_closed(shm, i);
                if (s_conns[i].close_pending) any_ctrl_pending = 1;
            }
        }
        if (s_c3sh.done_pending) {
            c3sh_try_flush_done(shm);
            if (s_c3sh.done_pending) any_ctrl_pending = 1;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
            if (s_budps[i].done_pending) {
                budp_try_flush_done(shm, i);
                if (s_budps[i].done_pending) any_ctrl_pending = 1;
            }
        }
        c3sh_tick_timeout(shm);

        /* 1. Drain pending RTOS -> Linux TX ring frames unless head targets a congested/phys socket */
        S5NetFrameHdr fh;
        while (!tx_head_blocked(shm) && shm_pop_tx(shm, &fh, s_frame_tmp)) {
            handle_rtos_frame(shm, mem_fd, &fh, s_frame_tmp);
        }

        if (hdr->rtos_enabled == 0u || hdr->magic != S5_NET_SHM_MAGIC || s_sigterm)
            break;

        /* Reserve 4 KiB RX ring headroom for critical control events (CONN_CLOSED/PHYS_DONE/ACK/BT) */
        uint32_t rx_cap = hdr->rx_cap;
        uint32_t rx_free = (rx_cap > 0u && rx_cap <= S5_NET_RX_RING_CAP)
            ? ring_free(hdr->rx_head, hdr->rx_tail, rx_cap) : 0u;
        int rx_has_room = (rx_free >= 4096u + (uint32_t)sizeof(S5NetFrameHdr) + S5_NET_MAX_FRAME_PAYLOAD);
        int zc_rx_ready = (rx_free >= 4096u + (uint32_t)sizeof(S5NetFrameHdr) + (uint32_t)sizeof(S5NetZcDesc)) &&
                          zc_rx_has_free(shm);
        int data_rx_ok  = zc_rx_ready || rx_has_room;

        /* 2. Build pollfd set: [0]=icc_fd, listeners..., conns..., udps..., [bt_fd], [c3sh_fd], [bench_udp_fd], budps... */
        struct linux_pollfd pfds[4u + S5_NET_MAX_LISTENERS + S5_NET_MAX_CONNS + S5_NET_MAX_UDP + S5_NET_MAX_BUDP];
        uint8_t pkind[4u + S5_NET_MAX_LISTENERS + S5_NET_MAX_CONNS + S5_NET_MAX_UDP + S5_NET_MAX_BUDP];
        uint8_t pslot[4u + S5_NET_MAX_LISTENERS + S5_NET_MAX_CONNS + S5_NET_MAX_UDP + S5_NET_MAX_BUDP];
        uint32_t nfds = 0u;

        pfds[nfds].fd = icc_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        pkind[nfds] = 0u;
        pslot[nfds] = 0u;
        nfds++;

        for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
            if (!s_listeners[i].active) continue;
            pfds[nfds].fd = s_listeners[i].fd;
            pfds[nfds].events = rx_has_room ? POLLIN : 0;
            pfds[nfds].revents = 0;
            pkind[nfds] = 1u;
            pslot[nfds] = (uint8_t)i;
            nfds++;
        }
        int any_phys = 0;
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
            if (!s_conns[i].active) continue;
            pfds[nfds].fd = s_conns[i].fd;
            int is_local_bench = (s_conns[i].bench_state >= S5_BENCH_MODE_CPU3_RX) ? 1 : 0;
            if (is_local_bench) {
                pfds[nfds].events = (s_conns[i].bench_state == S5_BENCH_MODE_CPU3_TX)
                    ? POLLOUT : (!s_conns[i].rx_eof ? POLLIN : 0);
                if (s_conns[i].tx_len > 0u) pfds[nfds].events |= POLLOUT;
                any_phys = 1;
            } else {
                pfds[nfds].events = ((data_rx_ok || s_conns[i].bench_state == S5_BENCH_ST_PROBE ||
                                      s_conns[i].rx_phys_active) &&
                                     !s_conns[i].rx_eof) ? POLLIN : 0;
                if (s_conns[i].connecting || s_conns[i].tx_len > 0u || s_conns[i].phys_active)
                    pfds[nfds].events |= POLLOUT;
                if (s_conns[i].phys_active || s_conns[i].rx_phys_active) any_phys = 1;
            }
            pfds[nfds].revents = 0;
            pkind[nfds] = 2u;
            pslot[nfds] = (uint8_t)i;
            nfds++;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
            if (!s_udps[i].active) continue;
            pfds[nfds].fd = s_udps[i].fd;
            pfds[nfds].events = data_rx_ok ? POLLIN : 0;
            pfds[nfds].revents = 0;
            pkind[nfds] = 3u;
            pslot[nfds] = (uint8_t)i;
            nfds++;
        }
        if (s_bt.fd >= 0) {
            pfds[nfds].fd = s_bt.fd;
            pfds[nfds].events = rx_has_room ? POLLIN : 0;
            pfds[nfds].revents = 0;
            pkind[nfds] = 4u;
            pslot[nfds] = 0u;
            nfds++;
        }
        if (s_c3sh.active && s_c3sh.pipe_fd >= 0) {
            pfds[nfds].fd = s_c3sh.pipe_fd;
            pfds[nfds].events = rx_has_room ? POLLIN : 0;
            pfds[nfds].revents = 0;
            pkind[nfds] = 5u;
            pslot[nfds] = 0u;
            nfds++;
        }
        if (s_bench_udp_fd >= 0 && s_bench_udp_cid >= 0 && s_conns[s_bench_udp_cid].active) {
            uint8_t bst = s_conns[s_bench_udp_cid].bench_state;
            pfds[nfds].fd = s_bench_udp_fd;
            if (bst == S5_BENCH_MODE_CPU3_UDP_TX)       pfds[nfds].events = POLLOUT;
            else if (bst == S5_BENCH_MODE_CPU3_BUDP_TX) pfds[nfds].events = POLLIN | ((s_budp_next < s_budp_total_pkts && s_budp_next < s_budp_base + S5_BUDP_WIN) ? POLLOUT : 0);
            else                                        pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            pkind[nfds] = 6u;
            pslot[nfds] = (uint8_t)s_bench_udp_cid;
            nfds++;
            any_phys = 1;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
            if (!s_budps[i].active || s_budps[i].fd < 0 || s_budps[i].mode == 0u) continue;
            pfds[nfds].fd = s_budps[i].fd;
            if (s_budps[i].mode == 1u) {
                pfds[nfds].events = POLLIN | ((s_budps[i].next < s_budps[i].total_pkts &&
                                               s_budps[i].next < s_budps[i].base + S5_NET_BUDP_WIN) ? POLLOUT : 0);
            } else {
                pfds[nfds].events = POLLIN;
            }
            pfds[nfds].revents = 0;
            pkind[nfds] = 7u;
            pslot[nfds] = (uint8_t)i;
            nfds++;
            any_phys = 1;
        }

        uint32_t loop_ms = sys_mono_ms();
        int io_active = (s_last_io_ms != 0u && (uint32_t)(loop_ms - s_last_io_ms) < 300u) ? 1 : 0;
        int poll_ms = (any_phys || any_ctrl_pending || !data_rx_ok || io_active || s_c3sh.active)
            ? 2 : (wifi_sta_is_busy() ? 150 : 500);
        int32_t pr = sys_poll(pfds, nfds, poll_ms);
        hdr->linux_ticks = ++tick_cnt;
        budp_tick(shm, sys_mono_ms());
        if (s_bench_udp_fd >= 0 && s_bench_udp_cid >= 0 && s_conns[s_bench_udp_cid].active) {
            uint8_t bst = s_conns[s_bench_udp_cid].bench_state;
            uint32_t now_b = sys_mono_ms();
            if ((bst == S5_BENCH_MODE_CPU3_BUDP_TX || bst == S5_BENCH_MODE_CPU3_BUDP_RX) &&
                s_bench_udp_last_ms != 0u && (uint32_t)(now_b - s_bench_udp_last_ms) >= 5000u) {
                conn_close_slot(shm, (uint32_t)s_bench_udp_cid, 1, -110); /* -ETIMEDOUT */
            } else if (bst == S5_BENCH_MODE_CPU3_BUDP_TX && (uint32_t)(now_b - s_budp_last_sack_ms) >= 40u) {
                bench_budp_tx_step(shm, (uint32_t)s_bench_udp_cid);
            } else if (bst == S5_BENCH_MODE_CPU3_BUDP_RX && s_bench_udp_peer_port != 0u &&
                       (uint32_t)(now_b - s_budp_last_sack_ms) >= 10u) {
                budp_send_sack(1);
            }
        }
        if (!any_phys) {
            uint32_t now_ms = sys_mono_ms();
            int io_busy = (s_last_io_ms != 0u && (uint32_t)(now_ms - s_last_io_ms) < 500u) ? 1 : 0;
            wifi_sta_tick(shm, io_busy);
            if ((!io_busy || wifi_sta_is_busy()) && (uint32_t)(now_ms - last_probe_ms) >= 4000u) {
                last_probe_ms = now_ms;
                probe_wifi_status(shm, 0);
            }
        }

        if (pr <= 0) continue;

        for (uint32_t i = 0u; i < nfds; ++i) {
            short re = pfds[i].revents;
            if (!re) continue;

            if (pkind[i] == 0u) {
                /* Drain all queued ICC doorbells non-blockingly */
                for (int d = 0; d < 16; ++d) {
                    S5NetIccDoorbell db;
                    int32_t n = sys_read(icc_fd, &db, sizeof(db));
                    if (n < (int32_t)sizeof(db)) break;
                    if (db.magic == S5_NET_SHM_MAGIC && db.op == S5_NET_ICC_DISABLE) {
                        running = 0;
                        break;
                    }
                }
                if (!running) break;
            } else if (pkind[i] == 1u) {
                /* Listener accept: drain up to 8 queued peers per poll (iOS gallery bursts!) */
                uint32_t lid = pslot[i];
                for (int ab = 0; ab < 8; ++ab) {
                    struct linux_sockaddr_in peer;
                    uint32_t plen = sizeof(peer);
                    int cfd = sys_accept(s_listeners[lid].fd, &peer, &plen);
                    if (cfd < 0) break;
                    (void)sys_fcntl(cfd, F_SETFD, FD_CLOEXEC);
                    /* Fair inbound quota when multiple listeners are active (reserve >=1 slot for sibling) */
                    uint32_t n_listen = 0u, my_conns = 0u;
                    for (uint32_t j = 0u; j < S5_NET_MAX_LISTENERS; ++j)
                        if (s_listeners[j].active) n_listen++;
                    for (uint32_t k = 0u; k < S5_NET_INBOUND_MAX; ++k)
                        if (s_conns[k].active && s_conns[k].owner_lid == (uint8_t)lid) my_conns++;
                    int free_cid = -1;
                    if (n_listen <= 1u || my_conns + 1u < S5_NET_INBOUND_MAX) {
                        /* Round-robin selection + skip slots with pending PHYS_DONE / CONN_CLOSED (anti-ABA) */
                        for (uint32_t n = 0u; n < S5_NET_INBOUND_MAX; ++n) {
                            uint32_t k = ((uint32_t)s_inbound_cursor + n) % S5_NET_INBOUND_MAX;
                            if (!s_conns[k].active && s_conns[k].phys_done_cnt == 0u &&
                                s_conns[k].rx_phys_done_cnt == 0u && !s_conns[k].close_pending) {
                                free_cid = (int)k;
                                s_inbound_cursor = (uint8_t)((k + 1u) % S5_NET_INBOUND_MAX);
                                break;
                            }
                        }
                    }
                    if (free_cid < 0) {
                        (void)sys_close(cfd);
                    } else {
                        int sndbuf = 524288; /* 512 KiB (capped by wmem_max=1M) for fast Wi-Fi A-MPDU */
                        int rcvbuf = 524288;
                        set_tcp_keepalive(cfd);
                        (void)sys_setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
                        (void)sys_setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
                        set_nonblock(cfd);
                        s_conns[free_cid].fd = cfd;
                        s_conns[free_cid].active = 1u;
                        s_conns[free_cid].connecting = 0u;
                        s_conns[free_cid].phys_active = 0u;
                        s_conns[free_cid].phys_q_valid = 0u;
                        s_conns[free_cid].phys_mmap = 0;
                        s_conns[free_cid].rx_eof = 0u;
                        s_conns[free_cid].owner_lid = (uint8_t)lid;
                        s_conns[free_cid].bench_state = (s_listeners[lid].port == S5_BENCH_PORT)
                                                        ? S5_BENCH_ST_PROBE : 0u;
                        s_conns[free_cid].bench_target = 0u;
                        s_conns[free_cid].bench_done = 0u;
                        s_conns[free_cid].bench_t0_ms = 0u;
                        s_conns[free_cid].bench_pkts = 0u;
                        s_conns[free_cid].peer_ipv4_be = peer.sin_addr;
                        s_conns[free_cid].tx_stall_ms = 0u;
                        s_conns[free_cid].tx_off = 0u;
                        s_conns[free_cid].tx_len = 0u;
                        S5NetAcceptEv ev;
                        ev.listener_id = (int32_t)lid;
                        ev.peer_ipv4_be = peer.sin_addr;
                        ev.peer_port = htons16(peer.sin_port);
                        ev.reserved = 0u;
                        if (shm_push_rx(shm, S5_NET_MSG_ACCEPT_EV, free_cid, &ev, (uint16_t)sizeof(ev)) != 0) {
                            /* Never leave RTOS/Linux desynced if RX ring unexpectedly full */
                            conn_close_slot(shm, (uint32_t)free_cid, 0, 0);
                            break;
                        }
                    }
                }
            } else if (pkind[i] == 2u) {
                uint32_t cid = pslot[i];
                if (!s_conns[cid].active) continue;
                /* 1. Drain POLLOUT (connect completion + queued TX) */
                if (re & POLLOUT) {
                    if (s_conns[cid].connecting) {
                        s_conns[cid].connecting = 0u;
                        int32_t so_err = 0;
                        uint32_t slen = sizeof(so_err);
                        if (sys_getsockopt(s_conns[cid].fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0)
                            so_err = -1;
                        if (so_err != 0) {
                            int32_t rc = (so_err > 0) ? -so_err : so_err;
                            (void)shm_push_rx(shm, S5_NET_MSG_CONNECT_ACK, (int32_t)cid, &rc, (uint16_t)sizeof(rc));
                            conn_close_slot(shm, cid, 0, rc);
                            continue;
                        }
                        int32_t rc = 0;
                        (void)shm_push_rx(shm, S5_NET_MSG_CONNECT_ACK, (int32_t)cid, &rc, (uint16_t)sizeof(rc));
                    }
                    if (s_conns[cid].bench_state == S5_BENCH_MODE_CPU3_TX) {
                        bench_local_pump_tx(shm, cid);
                    } else {
                        conn_flush_tx(shm, cid);
                        s_last_io_ms = sys_mono_ms();
                    }
                }
                /* 2. Always drain POLLIN BEFORE handling POLLHUP (up to 32 reads/poll for fast uploads) */
                if ((re & POLLIN) && s_conns[cid].active) {
                    if (s_conns[cid].bench_state == S5_BENCH_MODE_CPU3_RX) {
                        bench_local_drain_rx(shm, cid);
                        if (!s_conns[cid].active) continue;
                    } else if (s_conns[cid].bench_state == S5_BENCH_MODE_CPU3_PING) {
                        bench_local_drain_ping(shm, cid);
                        if (!s_conns[cid].active) continue;
                    } else if (s_conns[cid].bench_state == S5_BENCH_MODE_CPU3_UDP_RX) {
                        bench_local_udp_ctrl_rx(shm, cid);
                        if (!s_conns[cid].active) continue;
                    } else if (s_conns[cid].bench_state >= S5_BENCH_MODE_CPU3_RX) {
                        /* Drain/close peer FIN/control bytes on UDP_TX / BUDP_RX / BUDP_TX without forwarding to RTOS */
                        uint8_t sink[64];
                        int32_t dr = sys_read(s_conns[cid].fd, sink, sizeof(sink));
                        if (dr == 0) {
                            if (s_conns[cid].tx_len > 0u) s_conns[cid].rx_eof = 1u;
                            else conn_close_slot(shm, cid, 1, 0);
                        } else if (dr < 0 && dr != -EAGAIN && dr != -EINTR) {
                            conn_close_slot(shm, cid, 1, dr);
                        }
                        if (!s_conns[cid].active) continue;
                    } else if (s_conns[cid].bench_state == S5_BENCH_ST_PROBE &&
                               bench_local_probe(shm, cid)) {
                        if (!s_conns[cid].active) continue;
                    } else if (s_conns[cid].rx_phys_active) {
                        conn_drain_rx_phys(shm, mem_fd, cid);
                        if (!s_conns[cid].active) continue;
                    } else if (data_rx_ok) {
                    int rx_any = 0;
                    for (int rburst = 0; rburst < 32 && s_conns[cid].active; ++rburst) {
                        uint32_t cur_free = (rx_cap > 0u && rx_cap <= S5_NET_RX_RING_CAP)
                            ? ring_free(hdr->rx_head, hdr->rx_tail, rx_cap) : 0u;
                        int zslot = (cur_free >= 4096u + (uint32_t)sizeof(S5NetFrameHdr) + (uint32_t)sizeof(S5NetZcDesc))
                                    ? zc_rx_alloc(shm) : -1;
                        if (zslot >= 0) {
                            uint8_t *dst = (uint8_t *)(void *)(shm + S5_NET_ZC_RX_POOL_OFF +
                                                               (uint32_t)zslot * S5_NET_ZC_SLOT_SIZE);
                            int32_t nr = sys_read(s_conns[cid].fd, dst, S5_NET_ZC_SLOT_SIZE);
                            if (nr > 0) {
                                rx_any = 1;
                                S5NetZcDesc desc;
                                desc.slot_id      = (uint16_t)zslot;
                                desc.len          = (uint16_t)nr;
                                desc.proto        = S5_NET_ZC_PROTO_TCP;
                                desc.flags        = 0u;
                                desc.peer_port    = 0u;
                                desc.peer_ipv4_be = 0u;
                                desc.reserved     = 0u;
                                dmb_sy();
                                hdr->zc_rx_owner[zslot] = S5_NET_ZC_INFLIGHT;
                                hdr->zc_rx_pkts++;
                                dmb_sy();
                                if (shm_push_rx(shm, S5_NET_MSG_ZC_RX, (int32_t)cid, &desc, (uint16_t)sizeof(desc)) != 0) {
                                    hdr->zc_rx_owner[zslot] = S5_NET_ZC_FREE;
                                    dmb_sy();
                                    break;
                                }
                                if ((uint32_t)nr < S5_NET_ZC_SLOT_SIZE) break;
                            } else {
                                hdr->zc_rx_owner[zslot] = S5_NET_ZC_FREE;
                                dmb_sy();
                                if (nr == 0) {
                                    if (s_conns[cid].tx_len > 0u || s_conns[cid].phys_active)
                                        s_conns[cid].rx_eof = 1u;
                                    else
                                        conn_close_slot(shm, cid, 1, 0);
                                } else if (nr != -EAGAIN && nr != -EINTR) {
                                    conn_close_slot(shm, cid, 1, nr);
                                }
                                break;
                            }
                        } else if (cur_free >= 4096u + (uint32_t)sizeof(S5NetFrameHdr) + S5_NET_MAX_FRAME_PAYLOAD) {
                            int32_t nr = sys_read(s_conns[cid].fd, s_frame_tmp, S5_NET_MAX_FRAME_PAYLOAD);
                            if (nr > 0) {
                                rx_any = 1;
                                (void)shm_push_rx(shm, S5_NET_MSG_RECV_DATA, (int32_t)cid, s_frame_tmp, (uint16_t)nr);
                                if ((uint32_t)nr < S5_NET_MAX_FRAME_PAYLOAD) break;
                            } else {
                                if (nr == 0) {
                                    if (s_conns[cid].tx_len > 0u || s_conns[cid].phys_active)
                                        s_conns[cid].rx_eof = 1u;
                                    else
                                        conn_close_slot(shm, cid, 1, 0);
                                } else if (nr != -EAGAIN && nr != -EINTR) {
                                    conn_close_slot(shm, cid, 1, nr);
                                }
                                break;
                            }
                        } else {
                            break;
                        }
                    }
                    if (rx_any) {
                        s_last_io_ms = sys_mono_ms();
                    }
                    } /* end normal RTOS RX */
                    if (!s_conns[cid].active) continue;
                }
                /* 3. Now handle POLLERR / POLLHUP after reading any buffered bytes */
                if ((re & (POLLERR | POLLHUP)) && s_conns[cid].active) {
                    if ((re & POLLERR) || (s_conns[cid].tx_len == 0u && !s_conns[cid].phys_active)) {
                        conn_close_slot(shm, cid, 1, (re & POLLERR) ? -104 : 0);
                    } else {
                        if (s_conns[cid].rx_phys_active) {
                            int wrc = conn_flush_rx_phys_stage(mem_fd, &s_conns[cid]);
                            uint32_t rtok = s_conns[cid].rx_phys_tok;
                            int32_t rrc = (wrc < 0) ? wrc : (int32_t)s_conns[cid].rx_phys_off;
                            s_conns[cid].rx_phys_active = 0u;
                            s_conns[cid].rx_phys_stage_len = 0u;
                            conn_queue_rx_phys_done(shm, cid, rtok, rrc);
                        }
                        s_conns[cid].rx_eof = 1u;
                    }
                }
            } else if (pkind[i] == 3u) {
                /* UDP datagram receive (Plan A Zero-Copy direct into shared 2KB slot; reserve 4 KiB ctrl headroom!) */
                uint32_t uid = pslot[i];
                if (!s_udps[uid].active || !(re & POLLIN)) continue;
                for (int burst = 0; burst < 4; ++burst) {
                    uint32_t cur_free = (rx_cap > 0u && rx_cap <= S5_NET_RX_RING_CAP)
                        ? ring_free(hdr->rx_head, hdr->rx_tail, rx_cap) : 0u;
                    int zslot = (cur_free >= 4096u + (uint32_t)sizeof(S5NetFrameHdr) + (uint32_t)sizeof(S5NetZcDesc))
                                ? zc_rx_alloc(shm) : -1;
                    if (zslot >= 0) {
                        uint8_t *dst = (uint8_t *)(void *)(shm + S5_NET_ZC_RX_POOL_OFF +
                                                           (uint32_t)zslot * S5_NET_ZC_SLOT_SIZE);
                        struct linux_sockaddr_in peer;
                        uint32_t plen = sizeof(peer);
                        int32_t nr = sys_recvfrom(s_udps[uid].fd, dst, S5_NET_ZC_SLOT_SIZE,
                                                  MSG_DONTWAIT, &peer, &plen);
                        if (nr < 0) {
                            hdr->zc_rx_owner[zslot] = S5_NET_ZC_FREE;
                            break;
                        }
                        S5NetZcDesc desc;
                        desc.slot_id      = (uint16_t)zslot;
                        desc.len          = (uint16_t)nr;
                        desc.proto        = S5_NET_ZC_PROTO_UDP;
                        desc.flags        = 0u;
                        desc.peer_port    = htons16(peer.sin_port);
                        desc.peer_ipv4_be = peer.sin_addr;
                        desc.reserved     = 0u;
                        dmb_sy();
                        hdr->zc_rx_owner[zslot] = S5_NET_ZC_INFLIGHT;
                        hdr->zc_rx_pkts++;
                        dmb_sy();
                        if (shm_push_rx(shm, S5_NET_MSG_ZC_RX, (int32_t)uid, &desc, (uint16_t)sizeof(desc)) != 0) {
                            hdr->zc_rx_owner[zslot] = S5_NET_ZC_FREE;
                            dmb_sy();
                        }
                    } else if (cur_free >= 4096u + (uint32_t)sizeof(S5NetFrameHdr) + S5_NET_MAX_FRAME_PAYLOAD) {
                        struct linux_sockaddr_in peer;
                        uint32_t plen = sizeof(peer);
                        int32_t nr = sys_recvfrom(s_udps[uid].fd, s_frame_tmp + sizeof(S5NetUdpDgramHdr),
                                                  S5_NET_MAX_UDP_PAYLOAD, MSG_DONTWAIT, &peer, &plen);
                        if (nr < 0) break;
                        S5NetUdpDgramHdr dh;
                        dh.peer_ipv4_be = peer.sin_addr;
                        dh.peer_port    = htons16(peer.sin_port);
                        dh.flags        = 0u;
                        k_memcpy(s_frame_tmp, &dh, sizeof(dh));
                        (void)shm_push_rx(shm, S5_NET_MSG_UDP_RECV, (int32_t)uid,
                                          s_frame_tmp, (uint16_t)(sizeof(dh) + (uint32_t)nr));
                    } else {
                        break;
                    }
                }
            } else if (pkind[i] == 4u) {
                /* Bluetooth /dev/stpbt HCI event receive */
                if (re & (POLLERR | POLLHUP)) {
                    s_bt.st.last_err = S5_BT_ERR_OPEN_STPBT;
                    bt_close_dev(shm, 1);
                } else if (re & POLLIN) {
                    bt_poll_read(shm);
                }
            } else if (pkind[i] == 5u) {
                if (re & (POLLIN | POLLHUP))
                    c3sh_drain_pipe(shm);
                else if ((re & POLLERR) && s_c3sh.active)
                    c3sh_kill_and_reset(shm, 1, -9999);
            } else if (pkind[i] == 6u) {
                uint32_t bcid = pslot[i];
                uint8_t bst = s_conns[bcid].bench_state;
                if (bst == S5_BENCH_MODE_CPU3_BUDP_RX) {
                    if (re & POLLIN) bench_budp_rx_drain(shm, bcid);
                } else if (bst == S5_BENCH_MODE_CPU3_BUDP_TX) {
                    bench_budp_tx_step(shm, bcid);
                } else {
                    if (re & POLLIN) bench_local_drain_udp_rx();
                    if (re & POLLOUT) bench_local_pump_udp_tx(shm, bcid);
                }
            } else if (pkind[i] == 7u) {
                uint32_t bid = pslot[i];
                if (s_budps[bid].mode == 1u) {
                    budp_tx_step(shm, bid);
                } else if (s_budps[bid].mode == 2u) {
                    if (re & POLLIN) budp_rx_drain(shm, mem_fd, bid);
                }
            }
        }
    }

    /* Clean teardown back to strict 0-overhead blocking kernel sleep & stock kernel state.
     * Keep bumping hdr->linux_ticks during helper waits so RTOS never misclassifies an
     * active >2s teardown as a frozen dram_sleep stale linux_ready! */
    s_active_hdr   = 0;
    s_teardown_hdr = hdr;
    s5netd_bump_teardown_ticks();
    c3sh_kill_and_reset(0, 0, 0);
    wifi_ctrl_teardown();
    hdr->wifi_up = 0u; hdr->ipv4_be = 0u; hdr->if_name[0] = '\0';
    hdr->ap_band = 0u; hdr->ap_channel = 0u; hdr->ap_bw_mhz = 0u; hdr->ap_sec = 0u;
    hdr->ap_state = 0u; hdr->ap_err = 0;
    wifi_sta_publish_shm(hdr);
    bt_close_dev(shm, 0);
    close_all_sockets();
    c3sh_kill_and_reset(0, 0, 0);
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        s_conns[i].phys_done_cnt        = 0u;
        s_conns[i].phys_q_valid         = 0u;
        s_conns[i].rx_phys_active       = 0u;
        s_conns[i].rx_phys_done_cnt     = 0u;
        s_conns[i].rx_phys_stage_len    = 0u;
        s_conns[i].close_pending        = 0u;
    }
    s_mem_fd = -1;
    if (s_proc_dma_fd >= 0) { (void)sys_close(s_proc_dma_fd); s_proc_dma_fd = -1; }
    if (s_dma_cache_buf)    { (void)sys_munmap(s_dma_cache_buf, S5_DMA_CACHE_BUF_CAP); s_dma_cache_buf = 0; }
    s_dma_buf_busy = 0u;
    if (wifi_unload_sae_module() != 0) {
        s5netd_bump_teardown_ticks();
        sys_sleep_ms(60u);
        (void)wifi_unload_sae_module();
    }
    (void)sys_unlink(S5_WIFI_SAE_KO_TMP_PATH);
    wifi_wmt_full_teardown();
    s_teardown_hdr = 0;
    hdr->linux_ready = 0u;
    dmb_sy();
    (void)sys_munmap(map, shm_size);
    (void)sys_close(mem_fd);
    /* Drain queued ICC doorbells non-blockingly, but NEVER discard a fresh ICC_ENABLE
     * that arrived during teardown (fixes fast toggle permanent-sleep race). */
    int reopen = 0;
    for (int d = 0; d < 16; ++d) {
        S5NetIccDoorbell stale;
        if (sys_read(icc_fd, &stale, sizeof(stale)) < (int32_t)sizeof(stale)) break;
        if (stale.magic == S5_NET_SHM_MAGIC) {
            if (stale.op == S5_NET_ICC_ENABLE) {
                reopen = 1;
                if (out_reopen_phys) *out_reopen_phys = stale.shm_phys;
                if (out_reopen_size) *out_reopen_size = stale.shm_size;
            } else if (stale.op == S5_NET_ICC_DISABLE) {
                reopen = 0;
            }
        }
    }
    int32_t inf_timeout = -1;
    (void)sys_ioctl(icc_fd, S5_NET_ICC_IOCTL_TIMEOUT, &inf_timeout);
    return reopen;
}

/* ========================= ENTRY POINT =================================== */

static int check_shm_rtos_enabled(void) {
    int auto_start = 0;
    int fd = sys_open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    void *pg = sys_mmap_phys(4096u, PROT_READ | PROT_WRITE, MAP_SHARED,
                             fd, S5_NET_SHM_PHYS_ADDR);
    if (pg != MAP_FAILED) {
        volatile S5NetShmHdr *bh = (volatile S5NetShmHdr *)pg;
        /* Clear stale linux_ready retained in DRAM across dram_sleep when RTOS is idle */
        dmb_sy();
        if (bh->magic == S5_NET_SHM_MAGIC && bh->rtos_enabled == 0u && bh->linux_ready != 0u)
            bh->linux_ready = 0u;
        if (bh->magic == S5_NET_SHM_MAGIC && bh->version == S5_NET_SHM_VERSION && bh->rtos_enabled == 1u)
            auto_start = 1;
        /* v4 s5netd relies on s5ldr's "C3LD" @ 0x879FFFFC; clear legacy "LXNT" @ 0x87A00FFC
         * so a warm reboot never triggers false legacy DEVKIT_NET detection. */
        *(volatile uint32_t *)((volatile uint8_t *)pg + S5_NET_BOOT_MARKER_OFF) = 0u;
        dmb_sy();
        (void)sys_munmap(pg, 4096u);
    }
    (void)sys_close(fd);
    return auto_start;
}

static void __attribute__((noreturn, used)) s5netd_main(const uint32_t *sp_args) {
    /* Fast-exit helper mode for stop polling when /usr/pvc/bin/myMsleep is absent:
     * `s5netd --msleep <ms>` sleeps via ARM EABI sys_nanosleep (bounded 1..5000 ms) and exits. */
    uint32_t argc = sp_args ? sp_args[0] : 0u;
    if (argc >= 3u) {
        const char *arg1 = (const char *)(uintptr_t)sp_args[2];
        const char *arg2 = (const char *)(uintptr_t)sp_args[3];
        if (k_streq(arg1, "--msleep") && arg2) {
            uint32_t ms = 0u;
            for (const char *p = arg2; *p >= '0' && *p <= '9'; ++p) {
                ms = ms * 10u + (uint32_t)(*p - '0');
                if (ms >= 5000u) { ms = 5000u; break; }
            }
            if (ms > 0u) sys_sleep_ms(ms);
            sys_exit(0);
        }
    }

    struct linux_sigaction sa;
    k_memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigterm;
    (void)sys_rt_sigaction(SIGTERM, &sa);

    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) s_listeners[i].fd = LISTEN_INVALID_FD;
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i)     s_conns[i].fd = CONN_INVALID_FD;
    bt_init_state();
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i)       s_udps[i].fd = -1;
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i)      s_budps[i].fd = -1;

    int icc_fd = -1;
    while (icc_fd < 0 && !s_sigterm) {
        icc_fd = sys_open(S5_NET_ICC_DEV_PATH, O_RDWR | O_CLOEXEC, 0);
        if (icc_fd < 0) sys_sleep_ms(500u);
    }

    int pending_reopen = 0;
    uint32_t reopen_phys = 0u, reopen_size = 0u;
    if (icc_fd >= 0 && !s_sigterm) {
        if (check_shm_rtos_enabled()) {
            /* RTOS already enabled SHM before s5ldr launched us: start immediately (zero startup race) */
            pending_reopen = 1;
            reopen_phys = S5_NET_SHM_PHYS_ADDR;
            reopen_size = S5_NET_SHM_SIZE;
        } else {
            /* Wait up to 5 s for S5_NET_ICC_ENABLE on /dev/icc3; exit cleanly if none arrives */
            int32_t zero_timeout = 0;
            (void)sys_ioctl(icc_fd, S5_NET_ICC_IOCTL_TIMEOUT, &zero_timeout);
            uint32_t t0 = sys_mono_ms();
            while (!s_sigterm && !pending_reopen) {
                uint32_t elapsed = (uint32_t)(sys_mono_ms() - t0);
                if (elapsed >= 5000u) break;
                int rem_ms = (int)(5000u - elapsed);
                if (rem_ms > 500) rem_ms = 500;
                struct linux_pollfd pfd;
                pfd.fd = icc_fd;
                pfd.events = POLLIN;
                pfd.revents = 0;
                int32_t pr = sys_poll(&pfd, 1u, rem_ms);
                if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    break;
                }
                if (pr > 0 && (pfd.revents & POLLIN)) {
                    S5NetIccDoorbell db;
                    int32_t n = sys_read(icc_fd, &db, (uint32_t)sizeof(db));
                    if (n >= (int32_t)sizeof(db) && db.magic == S5_NET_SHM_MAGIC) {
                        if (db.op == S5_NET_ICC_ENABLE) {
                            pending_reopen = 1;
                            reopen_phys = db.shm_phys;
                            reopen_size = db.shm_size;
                        } else if (db.op == S5_NET_ICC_DISABLE) {
                            break;
                        }
                    }
                } else if (pr < 0 && pr != -EINTR) {
                    break;
                }
            }
        }
        while (!s_sigterm && pending_reopen) {
            pending_reopen = run_active_session(icc_fd, reopen_phys, reopen_size,
                                                &reopen_phys, &reopen_size);
        }
    }
    if (icc_fd >= 0) (void)sys_close(icc_fd);
    sys_exit(0);
}

void __attribute__((naked, noreturn)) _start(void) {
    __asm__ volatile(
        "mov r0, sp\n\t"
        "bic sp, sp, #7\n\t"
        "bl  s5netd_main\n\t"
    );
}
